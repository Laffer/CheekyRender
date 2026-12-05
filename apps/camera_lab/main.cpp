#include "xrfb/matrix_telemetry.hpp"
#include "xrfb/packed_camera.hpp"
#include "xrfb/shared_control_region.hpp"

#include <Windows.h>
#include <CommCtrl.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t window_class_name[] = L"CheekyRenderCameraLabWindow";
constexpr UINT refresh_timer_id = 1U;
constexpr int scan_button_id = 1001;
constexpr int write_checkbox_id = 1002;
constexpr int cleanup_button_id = 1003;
constexpr int reset_button_id = 1004;
constexpr int candidate_list_id = 1005;
constexpr int details_label_id = 1006;
constexpr int status_label_id = 1007;
constexpr int auto_test_button_id = 1008;
constexpr int mark_button_id = 1009;
constexpr int yaw_slider_id = 1010;
constexpr int x_slider_id = 1011;
constexpr int y_slider_id = 1012;
constexpr int z_slider_id = 1013;
constexpr int hotkey_previous_candidate = 2001;
constexpr int hotkey_next_candidate = 2002;
constexpr int hotkey_toggle_writes = 2003;
constexpr int hotkey_cleanup = 2004;
constexpr int hotkey_yaw_left = 2005;
constexpr int hotkey_yaw_right = 2006;
constexpr int hotkey_x_down = 2007;
constexpr int hotkey_x_up = 2008;
constexpr int hotkey_y_up = 2009;
constexpr int hotkey_y_down = 2010;
constexpr int hotkey_z_down = 2011;
constexpr int hotkey_z_up = 2012;
constexpr int hotkey_mark_candidate = 2013;

struct CameraCandidate {
    std::uintptr_t address{};
    xrfb::PackedCameraRecord last{};
    std::array<float, 12> last_pose{};
    std::uint64_t changes{};
    bool has_last{};
    bool strong{};
};

struct ActiveWrite {
    std::uintptr_t address{};
    xrfb::PackedCameraRecord baseline{};
    std::array<float, 12> original{};
};

[[nodiscard]] bool readable_writable_page(const DWORD protection) noexcept {
    if ((protection & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
        return false;
    }
    switch (protection & 0xFFU) {
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] std::uint32_t find_fh6_process() noexcept {
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0U);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0U;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::uint32_t process_id{};
    if (Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (_wcsicmp(entry.szExeFile, L"forzahorizon6.exe") == 0) {
                process_id = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry) != FALSE);
    }
    CloseHandle(snapshot);
    return process_id;
}

template <typename Value>
[[nodiscard]] bool read_process_value(
    HANDLE const process,
    const std::uintptr_t address,
    Value& value
) noexcept {
    SIZE_T received{};
    return ReadProcessMemory(
        process,
        reinterpret_cast<const void*>(address),
        &value,
        sizeof(value),
        &received
    ) != FALSE && received == sizeof(value);
}

[[nodiscard]] bool inverse_pair(
    const std::array<float, 16>& left,
    const std::array<float, 16>& right
) noexcept {
    for (std::size_t row{}; row < 4U; ++row) {
        for (std::size_t column{}; column < 4U; ++column) {
            float value{};
            for (std::size_t inner{}; inner < 4U; ++inner) {
                value += left[row * 4U + inner] *
                    right[inner * 4U + column];
            }
            const auto expected = row == column ? 1.0F : 0.0F;
            if (!std::isfinite(value) || std::abs(value - expected) > 0.02F) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool has_projection_companion(
    HANDLE const process,
    const std::uintptr_t camera_address,
    const xrfb::PackedCameraRecord& camera
) noexcept {
    constexpr std::uintptr_t projection_delta = 0x158U;
    if (camera_address < projection_delta) {
        return false;
    }
    std::array<float, 16> projection{};
    std::array<float, 16> inverse{};
    const auto projection_address = camera_address - projection_delta;
    if (!read_process_value(process, projection_address, projection) ||
        !read_process_value(process, projection_address + 0x40U, inverse)) {
        return false;
    }
    const auto match = xrfb::detect_perspective_matrix(projection);
    return match.has_value() &&
        match->convention == xrfb::MatrixConvention::row_vector &&
        std::abs(match->aspect_ratio - camera.aspect_ratio) <= 0.01F &&
        inverse_pair(projection, inverse);
}

[[nodiscard]] std::array<float, 12> pose_values(
    const xrfb::PackedCameraRecord& camera
) noexcept {
    std::array<float, 12> values{};
    std::copy(camera.position.begin(), camera.position.end(), values.begin());
    std::copy(camera.basis.begin(), camera.basis.end(), values.begin() + 3U);
    return values;
}

[[nodiscard]] bool pose_changed(
    const std::array<float, 12>& left,
    const std::array<float, 12>& right
) noexcept {
    for (std::size_t index{}; index < left.size(); ++index) {
        if (std::abs(left[index] - right[index]) > 0.0001F) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::vector<CameraCandidate> scan_candidates(
    HANDLE const process
) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    auto address = reinterpret_cast<std::uintptr_t>(
        system.lpMinimumApplicationAddress
    );
    const auto maximum = reinterpret_cast<std::uintptr_t>(
        system.lpMaximumApplicationAddress
    );
    constexpr std::uint64_t byte_budget = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr SIZE_T chunk_bytes = 4U * 1024U * 1024U;
    std::vector<std::byte> bytes(chunk_bytes);
    std::vector<CameraCandidate> strong;
    std::vector<CameraCandidate> loose;
    std::uint64_t scanned{};

    while (address < maximum && scanned < byte_budget &&
           strong.size() + loose.size() < 512U) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQueryEx(
                process,
                reinterpret_cast<const void*>(address),
                &region,
                sizeof(region)
            ) != sizeof(region)) {
            break;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
        const auto size = static_cast<std::uint64_t>(region.RegionSize);
        const auto end = base > maximum - size ? maximum : base + size;
        if (region.State == MEM_COMMIT &&
            readable_writable_page(region.Protect)) {
            for (auto chunk = base;
                 chunk < end && scanned < byte_budget;
                 chunk += chunk_bytes) {
                const auto wanted = static_cast<SIZE_T>(std::min<
                    std::uint64_t>(chunk_bytes, end - chunk));
                SIZE_T received{};
                if (ReadProcessMemory(
                        process,
                        reinterpret_cast<const void*>(chunk),
                        bytes.data(),
                        wanted,
                        &received
                    ) == FALSE || received < sizeof(float) * 16U) {
                    continue;
                }
                scanned += received;
                const auto aligned = (chunk + 3U) & ~std::uintptr_t{3U};
                for (auto offset = static_cast<std::size_t>(aligned - chunk);
                     offset + sizeof(float) * 16U <= received;
                     offset += sizeof(float)) {
                    std::array<float, 16> values{};
                    std::memcpy(
                        values.data(),
                        bytes.data() + offset,
                        sizeof(values)
                    );
                    const auto camera =
                        xrfb::detect_packed_camera_record(values);
                    if (!camera.has_value()) {
                        continue;
                    }
                    const auto candidate_address = chunk + offset;
                    const auto strong_match = has_projection_companion(
                        process,
                        candidate_address,
                        *camera
                    );
                    if (!strong_match &&
                        (camera->far_z < 1000.0F ||
                         camera->vertical_fov < 0.5F ||
                         camera->vertical_fov > 2.0F)) {
                        continue;
                    }
                    CameraCandidate candidate{};
                    candidate.address = candidate_address;
                    candidate.last = *camera;
                    candidate.last_pose = pose_values(*camera);
                    candidate.has_last = true;
                    candidate.strong = strong_match;
                    (strong_match ? strong : loose).push_back(candidate);
                    if (strong.size() >= 128U || loose.size() >= 384U) {
                        break;
                    }
                }
            }
        }
        address = end > address ? end : address + 4096U;
    }
    strong.insert(strong.end(), loose.begin(), loose.end());
    return strong;
}

void set_default_font(const HWND control) {
    SendMessageW(
        control,
        WM_SETFONT,
        reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
        TRUE
    );
}

struct CameraLabState {
    HWND window{};
    HWND scan_button{};
    HWND write_checkbox{};
    HWND cleanup_button{};
    HWND reset_button{};
    HWND auto_test_button{};
    HWND mark_button{};
    HWND candidate_list{};
    HWND details_label{};
    HWND status_label{};
    HWND hotkey_label{};
    HWND yaw_slider{};
    HWND x_slider{};
    HWND y_slider{};
    HWND z_slider{};
    HWND yaw_value{};
    HWND x_value{};
    HWND y_value{};
    HWND z_value{};
    HANDLE process{};
    std::uint32_t process_id{};
    std::vector<CameraCandidate> candidates;
    int selected{-1};
    std::mutex write_lock;
    std::optional<ActiveWrite> active_write;
    std::atomic<int> yaw_tenths{};
    std::atomic<int> x_hundredths{};
    std::atomic<int> y_hundredths{};
    std::atomic<int> z_hundredths{};
    std::atomic<bool> stop_worker{};
    std::atomic<bool> write_failed{};
    std::thread worker;
    bool write_warning_confirmed{};
    bool auto_test{};
    bool programmatic_selection{};
    std::vector<std::size_t> auto_candidates;
    std::size_t auto_candidate_index{};
    std::chrono::steady_clock::time_point auto_candidate_started{};
    std::optional<xrfb::SharedControlRegion> control_region;

    CameraLabState() : worker([this] { writer_loop(); }) {}

    ~CameraLabState() {
        stop_camera_test_signal();
        stop_worker.store(true, std::memory_order_release);
        if (worker.joinable()) {
            worker.join();
        }
        restore_active();
        if (process != nullptr) {
            CloseHandle(process);
        }
    }

    void writer_loop() noexcept {
        constexpr float pi = 3.14159265358979323846F;
        while (!stop_worker.load(std::memory_order_acquire)) {
            {
                std::lock_guard lock{write_lock};
                if (active_write.has_value() && process != nullptr) {
                    const std::array<float, 3> offset{
                        static_cast<float>(x_hundredths.load()) / 100.0F,
                        static_cast<float>(y_hundredths.load()) / 100.0F,
                        static_cast<float>(z_hundredths.load()) / 100.0F,
                    };
                    const auto yaw =
                        static_cast<float>(yaw_tenths.load()) / 10.0F *
                        pi / 180.0F;
                    const auto adjusted = xrfb::apply_packed_camera_adjustment(
                        active_write->baseline,
                        offset,
                        yaw
                    );
                    SIZE_T written{};
                    if (WriteProcessMemory(
                            process,
                            reinterpret_cast<void*>(active_write->address),
                            adjusted.data(),
                            sizeof(adjusted),
                            &written
                        ) == FALSE || written != sizeof(adjusted)) {
                        write_failed.store(true, std::memory_order_release);
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    void restore_active() noexcept {
        std::lock_guard lock{write_lock};
        if (!active_write.has_value() || process == nullptr) {
            active_write.reset();
            return;
        }
        SIZE_T written{};
        (void)WriteProcessMemory(
            process,
            reinterpret_cast<void*>(active_write->address),
            active_write->original.data(),
            sizeof(active_write->original),
            &written
        );
        active_write.reset();
    }

    [[nodiscard]] bool ensure_control_region() noexcept {
        if (control_region.has_value()) {
            return true;
        }
        try {
            control_region.emplace(
                xrfb::default_control_mapping_name,
                xrfb::SharedControlRegion::OpenMode::create
            );
            return true;
        } catch (...) {
            return false;
        }
    }

    void publish_camera_test_signal(
        const std::uint64_t candidate_address,
        const float yaw_radians,
        const float x_offset
    ) noexcept {
        if (!ensure_control_region()) {
            return;
        }
        auto& control = control_region->control();
        xrfb::ControlWriteGuard update{control};
        ++control.host_heartbeat;
        control.runtime_state = static_cast<std::uint32_t>(
            xrfb::RuntimeState::rendering
        );
        control.pose_orientation_xyzw[0U] = 0.0F;
        control.pose_orientation_xyzw[1U] = std::sin(yaw_radians * 0.5F);
        control.pose_orientation_xyzw[2U] = 0.0F;
        control.pose_orientation_xyzw[3U] = std::cos(yaw_radians * 0.5F);
        control.pose_position_xyz[0U] = x_offset;
        control.pose_position_xyz[1U] = 0.0F;
        control.pose_position_xyz[2U] = 0.0F;
        control.world_scale = 1.0F;
        xrfb::set_camera_test_candidate(control, candidate_address);
    }

    void stop_camera_test_signal() noexcept {
        if (!control_region.has_value()) {
            return;
        }
        auto& control = control_region->control();
        xrfb::ControlWriteGuard update{control};
        ++control.host_heartbeat;
        control.runtime_state = static_cast<std::uint32_t>(
            xrfb::RuntimeState::stopped
        );
        control.pose_orientation_xyzw[0U] = 0.0F;
        control.pose_orientation_xyzw[1U] = 0.0F;
        control.pose_orientation_xyzw[2U] = 0.0F;
        control.pose_orientation_xyzw[3U] = 1.0F;
        std::fill_n(control.pose_position_xyz, 3U, 0.0F);
        xrfb::set_camera_test_candidate(control, 0U);
    }
};

void set_status(CameraLabState& state, const std::wstring& message) {
    SetWindowTextW(state.status_label, message.c_str());
}

void insert_column(
    const HWND list,
    const int index,
    const wchar_t* const text,
    const int width
) {
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    column.pszText = const_cast<wchar_t*>(text);
    column.cx = width;
    column.iSubItem = index;
    ListView_InsertColumn(list, index, &column);
}

void populate_candidates(CameraLabState& state) {
    ListView_DeleteAllItems(state.candidate_list);
    for (std::size_t index{}; index < state.candidates.size(); ++index) {
        wchar_t number[24]{};
        swprintf_s(number, L"%zu", index + 1U);
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(index);
        item.pszText = number;
        ListView_InsertItem(state.candidate_list, &item);
    }
    if (!state.candidates.empty()) {
        state.selected = 0;
        ListView_SetItemState(
            state.candidate_list,
            0,
            LVIS_SELECTED | LVIS_FOCUSED,
            LVIS_SELECTED | LVIS_FOCUSED
        );
    } else {
        state.selected = -1;
    }
}

void connect_and_scan(CameraLabState& state) {
    SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
    state.restore_active();
    if (state.process != nullptr) {
        CloseHandle(state.process);
        state.process = nullptr;
    }
    state.candidates.clear();
    state.selected = -1;
    const auto process_id = find_fh6_process();
    if (process_id == 0U) {
        set_status(state, L"FH6 is not running.");
        populate_candidates(state);
        return;
    }
    const auto process = OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ |
            PROCESS_VM_OPERATION | PROCESS_VM_WRITE,
        FALSE,
        process_id
    );
    if (process == nullptr) {
        set_status(
            state,
            L"Could not open FH6. Run Camera Lab at the same privilege level as the game."
        );
        return;
    }
    state.process = process;
    state.process_id = process_id;
    set_status(state, L"Scanning writable FH6 memory for semantic camera records...");
    UpdateWindow(state.window);
    state.candidates = scan_candidates(process);
    populate_candidates(state);
    wchar_t status[256]{};
    const auto strong = std::count_if(
        state.candidates.begin(),
        state.candidates.end(),
        [](const auto& candidate) { return candidate.strong; }
    );
    swprintf_s(
        status,
        L"Connected to FH6 PID %u. Found %zu candidates (%zu strong). Select one, move the in-game camera, and watch Changes.",
        process_id,
        state.candidates.size(),
        static_cast<std::size_t>(strong)
    );
    set_status(state, status);
}

void set_subitem(
    const HWND list,
    const int row,
    const int column,
    wchar_t* const text
) {
    ListView_SetItemText(list, row, column, text);
}

void refresh_candidate_rows(CameraLabState& state) {
    if (state.process == nullptr) {
        return;
    }
    for (std::size_t index{}; index < state.candidates.size(); ++index) {
        auto& candidate = state.candidates[index];
        std::array<float, 16> values{};
        const auto readable = read_process_value(
            state.process,
            candidate.address,
            values
        );
        const auto camera = readable
            ? xrfb::detect_packed_camera_record(values)
            : std::nullopt;
        if (camera.has_value()) {
            const auto pose = pose_values(*camera);
            if (candidate.has_last && pose_changed(candidate.last_pose, pose)) {
                ++candidate.changes;
            }
            candidate.last = *camera;
            candidate.last_pose = pose;
            candidate.has_last = true;
        }
        wchar_t quality[24]{};
        wcscpy_s(quality, candidate.strong ? L"Strong" : L"Loose");
        wchar_t address[32]{};
        swprintf_s(address, L"0x%llX",
            static_cast<unsigned long long>(candidate.address));
        wchar_t x[32]{};
        wchar_t y[32]{};
        wchar_t z[32]{};
        wchar_t changes[32]{};
        if (camera.has_value()) {
            swprintf_s(x, L"%.3f", camera->position[0]);
            swprintf_s(y, L"%.3f", camera->position[1]);
            swprintf_s(z, L"%.3f", camera->position[2]);
        } else {
            wcscpy_s(x, L"invalid");
        }
        swprintf_s(changes, L"%llu",
            static_cast<unsigned long long>(candidate.changes));
        set_subitem(state.candidate_list, static_cast<int>(index), 1, quality);
        set_subitem(state.candidate_list, static_cast<int>(index), 2, address);
        set_subitem(state.candidate_list, static_cast<int>(index), 3, x);
        set_subitem(state.candidate_list, static_cast<int>(index), 4, y);
        set_subitem(state.candidate_list, static_cast<int>(index), 5, z);
        set_subitem(state.candidate_list, static_cast<int>(index), 6, changes);
    }
}

void update_details(CameraLabState& state) {
    if (state.selected < 0 ||
        static_cast<std::size_t>(state.selected) >= state.candidates.size()) {
        SetWindowTextW(state.details_label, L"Select a camera candidate.");
        return;
    }
    const auto& candidate = state.candidates[static_cast<std::size_t>(
        state.selected
    )];
    const auto& camera = candidate.last;
    wchar_t details[1024]{};
    swprintf_s(
        details,
        L"Candidate %d (%s)\r\n"
        L"Address: 0x%llX\r\n"
        L"Position: %.6f, %.6f, %.6f\r\n"
        L"Basis row 0: %.6f, %.6f, %.6f\r\n"
        L"Basis row 1: %.6f, %.6f, %.6f\r\n"
        L"Basis row 2: %.6f, %.6f, %.6f\r\n"
        L"Near/Far: %.4f / %.1f\r\n"
        L"FOV/Aspect: %.6f / %.6f\r\n"
        L"Observed changes: %llu\r\n\r\n"
        L"Enable writes only after selecting a candidate. Changes are continuously enforced until Cleanup or exit.",
        state.selected + 1,
        candidate.strong ? L"strong projection companion" : L"loose packed record",
        static_cast<unsigned long long>(candidate.address),
        camera.position[0], camera.position[1], camera.position[2],
        camera.basis[0], camera.basis[1], camera.basis[2],
        camera.basis[3], camera.basis[4], camera.basis[5],
        camera.basis[6], camera.basis[7], camera.basis[8],
        camera.near_z, camera.far_z,
        camera.vertical_fov, camera.aspect_ratio,
        static_cast<unsigned long long>(candidate.changes)
    );
    SetWindowTextW(state.details_label, details);
}

void update_slider_values(CameraLabState& state) {
    const auto yaw = static_cast<int>(SendMessageW(
        state.yaw_slider, TBM_GETPOS, 0, 0));
    const auto x = static_cast<int>(SendMessageW(
        state.x_slider, TBM_GETPOS, 0, 0));
    const auto y = static_cast<int>(SendMessageW(
        state.y_slider, TBM_GETPOS, 0, 0));
    const auto z = static_cast<int>(SendMessageW(
        state.z_slider, TBM_GETPOS, 0, 0));
    state.yaw_tenths.store(yaw);
    state.x_hundredths.store(x);
    state.y_hundredths.store(y);
    state.z_hundredths.store(z);
    wchar_t text[64]{};
    swprintf_s(text, L"Yaw: %+.1f deg", static_cast<double>(yaw) / 10.0);
    SetWindowTextW(state.yaw_value, text);
    swprintf_s(text, L"X: %+.2f", static_cast<double>(x) / 100.0);
    SetWindowTextW(state.x_value, text);
    swprintf_s(text, L"Y: %+.2f", static_cast<double>(y) / 100.0);
    SetWindowTextW(state.y_value, text);
    swprintf_s(text, L"Z: %+.2f", static_cast<double>(z) / 100.0);
    SetWindowTextW(state.z_value, text);
}

void reset_sliders(CameraLabState& state) {
    for (const auto slider : {
             state.yaw_slider, state.x_slider, state.y_slider, state.z_slider,
         }) {
        SendMessageW(slider, TBM_SETPOS, TRUE, 0);
    }
    update_slider_values(state);
}

void cleanup_writes(CameraLabState& state, const wchar_t* const message) {
    state.stop_camera_test_signal();
    state.auto_test = false;
    state.auto_candidates.clear();
    if (state.auto_test_button != nullptr) {
        SetWindowTextW(state.auto_test_button, L"Auto-test strong (3s each)");
    }
    SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
    state.restore_active();
    reset_sliders(state);
    set_status(state, message);
}

void enable_selected_write(CameraLabState& state) {
    if (state.process == nullptr || state.selected < 0 ||
        static_cast<std::size_t>(state.selected) >= state.candidates.size()) {
        SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
        set_status(state, L"Select a valid candidate first.");
        return;
    }
    if (!state.write_warning_confirmed) {
        const auto answer = MessageBoxW(
            state.window,
            L"Camera Lab will continuously modify only this candidate's packed position and basis in FH6 process memory. The original 48 bytes are backed up first and restored on disable, Cleanup, candidate change, or exit.\r\n\r\nThis warning appears once per Camera Lab session. Continue?",
            L"Enable guarded candidate writes?",
            MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING
        );
        if (answer != IDYES) {
            SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
            return;
        }
        state.write_warning_confirmed = true;
    }
    auto& candidate = state.candidates[static_cast<std::size_t>(state.selected)];
    std::array<float, 16> values{};
    if (!read_process_value(state.process, candidate.address, values)) {
        SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
        set_status(state, L"Candidate became unreadable; nothing was written.");
        return;
    }
    const auto camera = xrfb::detect_packed_camera_record(values);
    if (!camera.has_value()) {
        SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
        set_status(state, L"Candidate failed semantic revalidation; nothing was written.");
        return;
    }
    ActiveWrite active{};
    active.address = candidate.address;
    active.baseline = *camera;
    active.original = pose_values(*camera);
    {
        std::lock_guard lock{state.write_lock};
        state.active_write = active;
    }
    state.write_failed.store(false);
    set_status(
        state,
        L"Guarded writes enabled. Move a slider; use Cleanup immediately when a candidate affects the real camera."
    );
}

void select_candidate_index(CameraLabState& state, const int selected) {
    if (selected < 0 ||
        static_cast<std::size_t>(selected) >= state.candidates.size()) {
        return;
    }
    state.restore_active();
    SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
    state.selected = selected;
    state.programmatic_selection = true;
    ListView_SetItemState(
        state.candidate_list,
        -1,
        0,
        LVIS_SELECTED | LVIS_FOCUSED
    );
    ListView_SetItemState(
        state.candidate_list,
        selected,
        LVIS_SELECTED | LVIS_FOCUSED,
        LVIS_SELECTED | LVIS_FOCUSED
    );
    ListView_EnsureVisible(state.candidate_list, selected, FALSE);
    state.programmatic_selection = false;
    reset_sliders(state);
    update_details(state);
    wchar_t status[160]{};
    swprintf_s(
        status,
        L"Candidate %d selected. Press Ctrl+Alt+F9 to enable its guarded writes.",
        selected + 1
    );
    set_status(state, status);
}

void select_candidate(CameraLabState& state, const int direction) {
    if (state.candidates.empty()) {
        return;
    }
    const auto count = static_cast<int>(state.candidates.size());
    auto selected = state.selected < 0 ? 0 : state.selected + direction;
    if (selected < 0) {
        selected = count - 1;
    } else if (selected >= count) {
        selected = 0;
    }
    select_candidate_index(state, selected);
}

void start_auto_candidate(CameraLabState& state) {
    if (!state.auto_test ||
        state.auto_candidate_index >= state.auto_candidates.size()) {
        cleanup_writes(
            state,
            L"Automatic strong-candidate test complete; final backup restored."
        );
        MessageBeep(MB_OK);
        return;
    }
    const auto candidate_index =
        state.auto_candidates[state.auto_candidate_index];
    select_candidate_index(state, static_cast<int>(candidate_index));
    if (!state.auto_test) {
        return;
    }
    state.publish_camera_test_signal(
        state.candidates[candidate_index].address,
        0.0F,
        0.0F
    );
    state.auto_candidate_started = std::chrono::steady_clock::now();
    wchar_t status[256]{};
    swprintf_s(
        status,
        L"IN-PROCESS AUTO TEST %zu/%zu: candidate %zu at 0x%llX. Press Ctrl+Alt+M immediately if the real camera moves.",
        state.auto_candidate_index + 1U,
        state.auto_candidates.size(),
        candidate_index + 1U,
        static_cast<unsigned long long>(
            state.candidates[candidate_index].address
        )
    );
    set_status(state, status);
    MessageBeep(MB_OK);
}

void toggle_auto_test(CameraLabState& state) {
    if (state.auto_test) {
        cleanup_writes(
            state,
            L"Automatic candidate test stopped; active backup restored."
        );
        return;
    }
    state.auto_candidates.clear();
    for (std::size_t index{}; index < state.candidates.size(); ++index) {
        if (state.candidates[index].strong) {
            state.auto_candidates.push_back(index);
        }
    }
    if (state.auto_candidates.empty()) {
        set_status(state, L"No strong candidates are available. Scan FH6 first.");
        return;
    }
    if (!state.ensure_control_region()) {
        set_status(
            state,
            L"Could not create the camera-test control mapping. Stop any old CheekyRender host and retry."
        );
        return;
    }
    state.auto_test = true;
    state.auto_candidate_index = 0U;
    SetWindowTextW(state.auto_test_button, L"Stop auto-test");
    start_auto_candidate(state);
}

void mark_selected_candidate(CameraLabState& state) {
    if (state.selected < 0 ||
        static_cast<std::size_t>(state.selected) >= state.candidates.size()) {
        return;
    }
    const auto candidate = static_cast<std::size_t>(state.selected);
    const auto address = state.candidates[candidate].address;
    cleanup_writes(state, L"");
    wchar_t status[256]{};
    swprintf_s(
        status,
        L"MARKED candidate %zu at 0x%llX. Its backup was restored; report this candidate number/address.",
        candidate + 1U,
        static_cast<unsigned long long>(address)
    );
    set_status(state, status);
    MessageBeep(MB_ICONASTERISK);
}

void adjust_slider(
    CameraLabState& state,
    const HWND slider,
    const int delta
) {
    const auto minimum = static_cast<int>(SendMessageW(
        slider, TBM_GETRANGEMIN, 0, 0));
    const auto maximum = static_cast<int>(SendMessageW(
        slider, TBM_GETRANGEMAX, 0, 0));
    const auto current = static_cast<int>(SendMessageW(
        slider, TBM_GETPOS, 0, 0));
    SendMessageW(
        slider,
        TBM_SETPOS,
        TRUE,
        std::clamp(current + delta, minimum, maximum)
    );
    update_slider_values(state);
}

void update_auto_test(CameraLabState& state) {
    if (!state.auto_test) {
        return;
    }
    const auto elapsed = std::chrono::duration<float>(
        std::chrono::steady_clock::now() - state.auto_candidate_started
    ).count();
    if (elapsed < 0.0F) {
        return;
    }
    if (elapsed >= 3.0F) {
        state.restore_active();
        SendMessageW(state.write_checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
        reset_sliders(state);
        ++state.auto_candidate_index;
        start_auto_candidate(state);
        return;
    }
    constexpr float two_pi = 6.28318530717958647692F;
    const auto wave = std::sin(elapsed / 3.0F * two_pi);
    constexpr float pi = 3.14159265358979323846F;
    const auto yaw_radians = wave * 30.0F * pi / 180.0F;
    const auto x_offset = wave * 1.0F;
    SendMessageW(
        state.yaw_slider,
        TBM_SETPOS,
        TRUE,
        static_cast<LPARAM>(std::lround(wave * 300.0F))
    );
    SendMessageW(
        state.x_slider,
        TBM_SETPOS,
        TRUE,
        static_cast<LPARAM>(std::lround(wave * 100.0F))
    );
    update_slider_values(state);
    const auto candidate = state.auto_candidates[state.auto_candidate_index];
    state.publish_camera_test_signal(
        state.candidates[candidate].address,
        yaw_radians,
        x_offset
    );
}

void register_hotkeys(const HWND window) {
    constexpr UINT modifiers = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT;
    (void)RegisterHotKey(window, hotkey_previous_candidate, modifiers, VK_F7);
    (void)RegisterHotKey(window, hotkey_next_candidate, modifiers, VK_F8);
    (void)RegisterHotKey(window, hotkey_toggle_writes, modifiers, VK_F9);
    (void)RegisterHotKey(window, hotkey_cleanup, modifiers, VK_F10);
    (void)RegisterHotKey(window, hotkey_yaw_left, modifiers, VK_LEFT);
    (void)RegisterHotKey(window, hotkey_yaw_right, modifiers, VK_RIGHT);
    (void)RegisterHotKey(window, hotkey_x_down, modifiers, 'A');
    (void)RegisterHotKey(window, hotkey_x_up, modifiers, 'D');
    (void)RegisterHotKey(window, hotkey_y_up, modifiers, 'W');
    (void)RegisterHotKey(window, hotkey_y_down, modifiers, 'S');
    (void)RegisterHotKey(window, hotkey_z_down, modifiers, 'Q');
    (void)RegisterHotKey(window, hotkey_z_up, modifiers, 'E');
    (void)RegisterHotKey(window, hotkey_mark_candidate, modifiers, 'M');
}

void unregister_hotkeys(const HWND window) noexcept {
    for (auto id = hotkey_previous_candidate;
         id <= hotkey_mark_candidate;
         ++id) {
        (void)UnregisterHotKey(window, id);
    }
}

LRESULT CALLBACK window_procedure(
    const HWND window,
    const UINT message,
    const WPARAM word_parameter,
    const LPARAM long_parameter
) {
    auto* state = reinterpret_cast<CameraLabState*>(
        GetWindowLongPtrW(window, GWLP_USERDATA)
    );
    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_CREATE: {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(long_parameter);
        state = static_cast<CameraLabState*>(create->lpCreateParams);
        state->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(state));

        state->scan_button = CreateWindowExW(0, L"BUTTON", L"Connect + Scan FH6",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 16, 14, 150, 30, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(scan_button_id)),
            nullptr, nullptr);
        state->write_checkbox = CreateWindowExW(0, L"BUTTON", L"Enable guarded writes",
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 176, 17, 170, 24, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(write_checkbox_id)),
            nullptr, nullptr);
        state->cleanup_button = CreateWindowExW(0, L"BUTTON", L"Cleanup / Restore",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 356, 14, 140, 30, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(cleanup_button_id)),
            nullptr, nullptr);
        state->reset_button = CreateWindowExW(0, L"BUTTON", L"Reset sliders",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 506, 14, 110, 30, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(reset_button_id)),
            nullptr, nullptr);
        state->auto_test_button = CreateWindowExW(
            0, L"BUTTON", L"Auto-test strong (3s each)",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            626, 14, 210, 30, window,
            reinterpret_cast<HMENU>(
                static_cast<INT_PTR>(auto_test_button_id)),
            nullptr, nullptr);
        state->mark_button = CreateWindowExW(
            0, L"BUTTON", L"Mark current + stop",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            846, 14, 226, 30, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(mark_button_id)),
            nullptr, nullptr);

        state->candidate_list = CreateWindowExW(
            WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
            WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL |
                LVS_SHOWSELALWAYS,
            16, 58, 648, 330, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(candidate_list_id)),
            nullptr, nullptr);
        ListView_SetExtendedListViewStyle(
            state->candidate_list,
            LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER
        );
        insert_column(state->candidate_list, 0, L"#", 38);
        insert_column(state->candidate_list, 1, L"Quality", 64);
        insert_column(state->candidate_list, 2, L"Address", 126);
        insert_column(state->candidate_list, 3, L"X", 105);
        insert_column(state->candidate_list, 4, L"Y", 90);
        insert_column(state->candidate_list, 5, L"Z", 105);
        insert_column(state->candidate_list, 6, L"Changes", 70);

        state->details_label = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"STATIC", L"Click Connect + Scan FH6.",
            WS_CHILD | WS_VISIBLE | SS_LEFT, 682, 58, 390, 330, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(details_label_id)),
            nullptr, nullptr);

        const auto create_slider = [&](const int id, const int y) {
            const auto slider = CreateWindowExW(
                0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                120, y, 760, 34, window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                nullptr, nullptr);
            set_default_font(slider);
            return slider;
        };
        state->yaw_slider = create_slider(yaw_slider_id, 408);
        state->x_slider = create_slider(x_slider_id, 450);
        state->y_slider = create_slider(y_slider_id, 492);
        state->z_slider = create_slider(z_slider_id, 534);
        SendMessageW(state->yaw_slider, TBM_SETRANGE, TRUE, MAKELONG(-900, 900));
        for (const auto slider : {state->x_slider, state->y_slider, state->z_slider}) {
            SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELONG(-1000, 1000));
        }
        const auto create_value = [&](const int y) {
            return CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
                16, y + 7, 104, 24, window, nullptr, nullptr, nullptr);
        };
        state->yaw_value = create_value(408);
        state->x_value = create_value(450);
        state->y_value = create_value(492);
        state->z_value = create_value(534);
        state->status_label = CreateWindowExW(
            0, L"STATIC",
            L"No game files are modified. Writes remain off until explicitly enabled.",
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            16, 584, 1056, 34, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(status_label_id)),
            nullptr, nullptr);
        state->hotkey_label = CreateWindowExW(
            0, L"STATIC",
            L"FH6-focus hotkeys: Ctrl+Alt+F7/F8 candidate | F9 writes | F10 cleanup | M mark/stop | Left/Right yaw | A/D X | W/S Y | Q/E Z",
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            16, 622, 1056, 26, window, nullptr, nullptr, nullptr);

        for (const auto control : {
                 state->scan_button, state->write_checkbox,
                 state->cleanup_button, state->reset_button,
                 state->auto_test_button, state->mark_button,
                 state->candidate_list, state->details_label,
                 state->yaw_value, state->x_value, state->y_value,
                 state->z_value, state->status_label,
                 state->hotkey_label,
             }) {
            set_default_font(control);
        }
        update_slider_values(*state);
        SetTimer(window, refresh_timer_id, 100U, nullptr);
        register_hotkeys(window);
        return 0;
    }

    case WM_COMMAND:
        if (state != nullptr) {
            switch (LOWORD(word_parameter)) {
            case scan_button_id:
                connect_and_scan(*state);
                return 0;
            case write_checkbox_id:
                if (SendMessageW(state->write_checkbox, BM_GETCHECK, 0, 0) ==
                    BST_CHECKED) {
                    enable_selected_write(*state);
                } else {
                    state->restore_active();
                    set_status(*state, L"Writes disabled; candidate backup restored.");
                }
                return 0;
            case cleanup_button_id:
                cleanup_writes(*state, L"Cleanup complete; backup restored and sliders reset.");
                return 0;
            case reset_button_id:
                reset_sliders(*state);
                return 0;
            case auto_test_button_id:
                toggle_auto_test(*state);
                if (state->auto_test && state->auto_candidate_index == 0U) {
                    state->auto_candidate_started += std::chrono::seconds{5};
                    set_status(
                        *state,
                        L"Auto-test starts in 5 seconds. Refocus FH6 now; press Ctrl+Alt+M when the real camera moves."
                    );
                }
                return 0;
            case mark_button_id:
                mark_selected_candidate(*state);
                return 0;
            default:
                break;
            }
        }
        break;

    case WM_NOTIFY:
        if (state != nullptr) {
            const auto* notification = reinterpret_cast<NMHDR*>(long_parameter);
            if (notification->idFrom == candidate_list_id &&
                notification->code == LVN_ITEMCHANGED &&
                !state->programmatic_selection) {
                const auto selected = ListView_GetNextItem(
                    state->candidate_list, -1, LVNI_SELECTED);
                if (selected != state->selected) {
                    if (state->auto_test) {
                        cleanup_writes(
                            *state,
                            L"Automatic test stopped by manual selection; active backup restored."
                        );
                    } else {
                        state->restore_active();
                        SendMessageW(state->write_checkbox, BM_SETCHECK,
                            BST_UNCHECKED, 0);
                    }
                    state->selected = selected;
                    reset_sliders(*state);
                    update_details(*state);
                }
            }
        }
        break;

    case WM_HSCROLL:
        if (state != nullptr) {
            update_slider_values(*state);
        }
        return 0;

    case WM_HOTKEY:
        if (state != nullptr) {
            switch (static_cast<int>(word_parameter)) {
            case hotkey_previous_candidate:
                select_candidate(*state, -1);
                break;
            case hotkey_next_candidate:
                select_candidate(*state, 1);
                break;
            case hotkey_toggle_writes:
                if (state->active_write.has_value()) {
                    cleanup_writes(*state,
                        L"Writes disabled from hotkey; candidate backup restored.");
                } else {
                    SendMessageW(state->write_checkbox, BM_SETCHECK,
                        BST_CHECKED, 0);
                    enable_selected_write(*state);
                }
                break;
            case hotkey_cleanup:
                cleanup_writes(*state,
                    L"Hotkey cleanup complete; backup restored and sliders reset.");
                break;
            case hotkey_yaw_left:
                adjust_slider(*state, state->yaw_slider, -50);
                break;
            case hotkey_yaw_right:
                adjust_slider(*state, state->yaw_slider, 50);
                break;
            case hotkey_x_down:
                adjust_slider(*state, state->x_slider, -25);
                break;
            case hotkey_x_up:
                adjust_slider(*state, state->x_slider, 25);
                break;
            case hotkey_y_up:
                adjust_slider(*state, state->y_slider, 25);
                break;
            case hotkey_y_down:
                adjust_slider(*state, state->y_slider, -25);
                break;
            case hotkey_z_down:
                adjust_slider(*state, state->z_slider, -25);
                break;
            case hotkey_z_up:
                adjust_slider(*state, state->z_slider, 25);
                break;
            case hotkey_mark_candidate:
                mark_selected_candidate(*state);
                break;
            default:
                break;
            }
        }
        return 0;

    case WM_TIMER:
        if (state != nullptr && word_parameter == refresh_timer_id) {
            if (state->write_failed.exchange(false)) {
                cleanup_writes(*state,
                    L"A candidate write failed. Writes were disabled and restoration was attempted.");
            } else {
                update_auto_test(*state);
            }
            refresh_candidate_rows(*state);
            update_details(*state);
        }
        return 0;

    case WM_CLOSE:
        if (state != nullptr) {
            cleanup_writes(*state, L"Closing; backup restored.");
        }
        DestroyWindow(window);
        return 0;

    case WM_DESTROY:
        KillTimer(window, refresh_timer_id);
        unregister_hotkeys(window);
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(window, message, word_parameter, long_parameter);
}

}  // namespace

int WINAPI wWinMain(const HINSTANCE instance, HINSTANCE, PWSTR, int) {
    try {
        INITCOMMONCONTROLSEX controls{};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES;
        if (InitCommonControlsEx(&controls) == FALSE) {
            throw std::runtime_error("InitCommonControlsEx failed");
        }
        CameraLabState state;
        WNDCLASSW window_class{};
        window_class.lpfnWndProc = window_procedure;
        window_class.hInstance = instance;
        window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        window_class.hbrBackground =
            reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        window_class.lpszClassName = window_class_name;
        if (RegisterClassW(&window_class) == 0U) {
            throw std::runtime_error("RegisterClassW failed");
        }
        const auto window = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            window_class_name, L"CheekyRender FH6 Camera Lab",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
            CW_USEDEFAULT, CW_USEDEFAULT, 1105, 720,
            nullptr, nullptr, instance, &state);
        if (window == nullptr) {
            throw std::runtime_error("CreateWindowExW failed");
        }
        ShowWindow(window, SW_SHOWNOACTIVATE);
        UpdateWindow(window);
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return static_cast<int>(message.wParam);
    } catch (const std::exception& error) {
        MessageBoxA(nullptr, error.what(), "CheekyRender Camera Lab error",
            MB_OK | MB_ICONERROR);
        return 1;
    }
}
