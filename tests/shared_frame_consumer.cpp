#include "xrfb/frame_transport_protocol.hpp"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using Microsoft::WRL::ComPtr;

struct Options {
    std::uint32_t producer_pid{};
    std::uint32_t swapchain_id{};
};

[[nodiscard]] std::uint32_t parse_u32(
    const wchar_t* const text,
    const char* const label
) {
    wchar_t* end{};
    const auto value = std::wcstoul(text, &end, 10);
    if (end == text || *end != L'\0' || value > UINT32_MAX) {
        throw std::invalid_argument(std::string{"invalid "} + label);
    }
    return static_cast<std::uint32_t>(value);
}

[[nodiscard]] Options parse_options(
    const int argument_count,
    wchar_t** const arguments
) {
    Options options;
    for (int index = 1; index < argument_count; ++index) {
        const std::wstring argument{arguments[index]};
        if (argument == L"--producer-pid" &&
            index + 1 < argument_count) {
            options.producer_pid = parse_u32(
                arguments[++index],
                "producer PID"
            );
        } else if (argument == L"--swapchain" &&
                   index + 1 < argument_count) {
            options.swapchain_id = parse_u32(
                arguments[++index],
                "swapchain ID"
            );
        } else {
            throw std::invalid_argument("unknown or incomplete option");
        }
    }
    if (options.producer_pid == 0U ||
        options.swapchain_id == 0U) {
        throw std::invalid_argument(
            "--producer-pid and --swapchain are required"
        );
    }
    return options;
}

class SharedMapping {
public:
    explicit SharedMapping(const std::wstring& name) {
        mapping_ = OpenFileMappingW(
            FILE_MAP_ALL_ACCESS,
            FALSE,
            name.c_str()
        );
        if (mapping_ == nullptr) {
            throw std::runtime_error("OpenFileMappingW failed");
        }
        block_ = static_cast<xrfb::FrameTransportBlockV1*>(
            MapViewOfFile(
                mapping_,
                FILE_MAP_ALL_ACCESS,
                0,
                0,
                sizeof(xrfb::FrameTransportBlockV1)
            )
        );
        if (block_ == nullptr) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
            throw std::runtime_error("MapViewOfFile failed");
        }
    }

    ~SharedMapping() {
        if (block_ != nullptr) {
            UnmapViewOfFile(block_);
        }
        if (mapping_ != nullptr) {
            CloseHandle(mapping_);
        }
    }

    [[nodiscard]] xrfb::FrameTransportBlockV1& block() const {
        return *block_;
    }

private:
    HANDLE mapping_{};
    xrfb::FrameTransportBlockV1* block_{};
};

[[nodiscard]] xrfb::FrameTransportBlockV1 wait_for_frame(
    xrfb::FrameTransportBlockV1& shared
) {
    constexpr auto attempts = 500;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        xrfb::FrameTransportBlockV1 snapshot{};
        if (xrfb::try_read_frame_transport_snapshot(
                shared,
                snapshot
            ) &&
            snapshot.state == static_cast<std::uint32_t>(
                xrfb::FrameTransportState::ready
            ) &&
            snapshot.produced_frame_id != 0U &&
            snapshot.fence_value != 0U &&
            snapshot.latest_slot < snapshot.slot_count) {
            return snapshot;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    throw std::runtime_error("timed out waiting for a shared frame");
}

template <typename Interface>
[[nodiscard]] ComPtr<Interface> open_named_object(
    ID3D12Device* const device,
    const std::wstring& name
) {
    HANDLE shared_handle{};
    auto result = device->OpenSharedHandleByName(
        name.c_str(),
        GENERIC_ALL,
        &shared_handle
    );
    if (FAILED(result)) {
        throw std::runtime_error("OpenSharedHandleByName failed");
    }

    ComPtr<Interface> object;
    result = device->OpenSharedHandle(
        shared_handle,
        __uuidof(Interface),
        reinterpret_cast<void**>(object.GetAddressOf())
    );
    CloseHandle(shared_handle);
    if (FAILED(result)) {
        throw std::runtime_error("OpenSharedHandle failed");
    }
    return object;
}

[[nodiscard]] std::uint64_t consume_frame(
    const xrfb::FrameTransportBlockV1& frame
) {
    ComPtr<IDXGIFactory4> factory;
    auto result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(result)) {
        throw std::runtime_error("CreateDXGIFactory1 failed");
    }

    const LUID luid{
        frame.adapter_luid_low,
        frame.adapter_luid_high,
    };
    ComPtr<IDXGIAdapter4> adapter;
    result = factory->EnumAdapterByLuid(
        luid,
        IID_PPV_ARGS(&adapter)
    );
    if (FAILED(result)) {
        throw std::runtime_error("EnumAdapterByLuid failed");
    }

    ComPtr<ID3D12Device> device;
    result = D3D12CreateDevice(
        adapter.Get(),
        D3D_FEATURE_LEVEL_11_0,
        IID_PPV_ARGS(&device)
    );
    if (FAILED(result)) {
        throw std::runtime_error("D3D12CreateDevice failed");
    }

    const auto texture_name = xrfb::frame_transport_texture_name(
        frame.producer_pid,
        frame.swapchain_id,
        frame.resource_generation,
        frame.latest_slot
    );
    const auto fence_name = xrfb::frame_transport_fence_name(
        frame.producer_pid,
        frame.swapchain_id,
        frame.resource_generation
    );
    auto texture = open_named_object<ID3D12Resource>(
        device.Get(),
        texture_name
    );
    auto producer_fence = open_named_object<ID3D12Fence>(
        device.Get(),
        fence_name
    );

    D3D12_COMMAND_QUEUE_DESC queue_description{};
    queue_description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    result = device->CreateCommandQueue(
        &queue_description,
        IID_PPV_ARGS(&queue)
    );
    if (FAILED(result)) {
        throw std::runtime_error("CreateCommandQueue failed");
    }
    result = queue->Wait(producer_fence.Get(), frame.fence_value);
    if (FAILED(result)) {
        throw std::runtime_error("queue Wait failed");
    }

    const auto texture_description = texture->GetDesc();
    constexpr UINT sample_limit = 64U;
    const auto sample_width = static_cast<UINT>(
        std::min<std::uint64_t>(
            texture_description.Width,
            sample_limit
        )
    );
    const auto sample_height = std::min<UINT>(
        texture_description.Height,
        sample_limit
    );
    auto sample_description = texture_description;
    sample_description.Width = sample_width;
    sample_description.Height = sample_height;
    sample_description.DepthOrArraySize = 1;
    sample_description.MipLevels = 1;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT row_count{};
    UINT64 row_size{};
    UINT64 total_size{};
    device->GetCopyableFootprints(
        &sample_description,
        0,
        1,
        0,
        &footprint,
        &row_count,
        &row_size,
        &total_size
    );

    D3D12_HEAP_PROPERTIES readback_heap{};
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC readback_description{};
    readback_description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readback_description.Width = total_size;
    readback_description.Height = 1;
    readback_description.DepthOrArraySize = 1;
    readback_description.MipLevels = 1;
    readback_description.SampleDesc.Count = 1;
    readback_description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> readback;
    result = device->CreateCommittedResource(
        &readback_heap,
        D3D12_HEAP_FLAG_NONE,
        &readback_description,
        D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,
        IID_PPV_ARGS(&readback)
    );
    if (FAILED(result)) {
        throw std::runtime_error("CreateCommittedResource failed");
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    result = device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&allocator)
    );
    if (FAILED(result)) {
        throw std::runtime_error("CreateCommandAllocator failed");
    }
    ComPtr<ID3D12GraphicsCommandList> command_list;
    result = device->CreateCommandList(
        0,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(),
        nullptr,
        IID_PPV_ARGS(&command_list)
    );
    if (FAILED(result)) {
        throw std::runtime_error("CreateCommandList failed");
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture.Get();
    barrier.Transition.Subresource =
        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    command_list->ResourceBarrier(1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = texture.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    const D3D12_BOX box{
        0U,
        0U,
        0U,
        sample_width,
        sample_height,
        1U,
    };
    command_list->CopyTextureRegion(
        &destination,
        0,
        0,
        0,
        &source,
        &box
    );

    std::swap(
        barrier.Transition.StateBefore,
        barrier.Transition.StateAfter
    );
    command_list->ResourceBarrier(1, &barrier);
    result = command_list->Close();
    if (FAILED(result)) {
        throw std::runtime_error("command list Close failed");
    }
    ID3D12CommandList* lists[] = {command_list.Get()};
    queue->ExecuteCommandLists(1, lists);

    ComPtr<ID3D12Fence> completion;
    result = device->CreateFence(
        0,
        D3D12_FENCE_FLAG_NONE,
        IID_PPV_ARGS(&completion)
    );
    if (FAILED(result) ||
        FAILED(queue->Signal(completion.Get(), 1U))) {
        throw std::runtime_error("completion fence failed");
    }
    const auto event_handle = CreateEventW(
        nullptr,
        FALSE,
        FALSE,
        nullptr
    );
    if (event_handle == nullptr) {
        throw std::runtime_error("CreateEventW failed");
    }
    result = completion->SetEventOnCompletion(1U, event_handle);
    const auto wait = SUCCEEDED(result)
        ? WaitForSingleObject(event_handle, 5000U)
        : WAIT_FAILED;
    CloseHandle(event_handle);
    if (wait != WAIT_OBJECT_0) {
        throw std::runtime_error("completion wait failed");
    }

    const D3D12_RANGE read_range{
        0U,
        static_cast<SIZE_T>(total_size),
    };
    const std::uint8_t* mapped{};
    result = readback->Map(
        0,
        &read_range,
        reinterpret_cast<void**>(
            const_cast<std::uint8_t**>(&mapped)
        )
    );
    if (FAILED(result) || mapped == nullptr) {
        throw std::runtime_error("readback Map failed");
    }

    constexpr std::uint64_t fnv_offset = 14695981039346656037ULL;
    constexpr std::uint64_t fnv_prime = 1099511628211ULL;
    auto hash = fnv_offset;
    for (UINT row = 0; row < row_count; ++row) {
        const auto* bytes =
            mapped + footprint.Offset +
            static_cast<std::size_t>(row) *
                footprint.Footprint.RowPitch;
        for (UINT64 column = 0; column < row_size; ++column) {
            hash ^= bytes[column];
            hash *= fnv_prime;
        }
    }
    const D3D12_RANGE written_range{0U, 0U};
    readback->Unmap(0, &written_range);
    return hash;
}

}  // namespace

int wmain(const int argument_count, wchar_t** const arguments) {
    try {
        const auto options = parse_options(argument_count, arguments);
        SharedMapping mapping{xrfb::frame_transport_mapping_name(
            options.producer_pid,
            options.swapchain_id
        )};
        const auto frame = wait_for_frame(mapping.block());
        const auto hash = consume_frame(frame);
        xrfb::acknowledge_consumed_frame(
            mapping.block(),
            frame.produced_frame_id
        );
        std::cout
            << "shared frame consumed: frame="
            << frame.produced_frame_id
            << " slot=" << frame.latest_slot
            << " size=" << frame.width << "x" << frame.height
            << " format=" << frame.format
            << " hash=" << std::hex << hash << "\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "xrfb-shared-frame-consumer: "
                  << error.what() << "\n";
        return 1;
    }
}
