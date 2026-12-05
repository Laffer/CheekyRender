#pragma once

// Opt-in evidence capture. This observes the submitted pixels, not the runtime's
// final reprojection or headset scanout. All classifications are candidates.
#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <openxr/openxr.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace xrfb::openxr_host {

class FlashCapture final {
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
public:
    static constexpr UINT width = 128, height = 72, pixels = width * height;
    static constexpr UINT planes = 4, bytes = pixels * planes * sizeof(float);
    static constexpr UINT slots_count = 8;
    struct Metadata {
        std::uint64_t sample{}, generation{}, pair{}, revision{};
        std::array<std::uint64_t, 2> frame{}, render{}, capture_qpc{};
        std::array<UINT, 2> camera_eye{}, camera_transformed{};
        std::array<std::uint64_t, 2> camera_sequence{};
        std::array<std::array<float, 4>, 2> source_pose{};
        std::array<float, 4> warp_target{};
        std::array<std::array<std::uint32_t, 40>, 2> constants{};
        std::array<XrView, 2> submitted_views{};
        XrTime display_time{};
        std::int64_t qpc{};
        UINT source_width{}, source_height{}, source_format{}, target_format{};
        UINT cadence{};
        bool stereo{}, driving{};
        double probe_gpu_us{}, probe_cpu_us{};
    };

    static std::filesystem::path requested_directory() {
        std::array<wchar_t, 32768> value{};
        const auto size = GetEnvironmentVariableW(L"XRFB_FLASH_CAPTURE", value.data(),
            static_cast<DWORD>(value.size()));
        return size > 0 && size < value.size()
            ? std::filesystem::path{value.data()} : std::filesystem::path{};
    }

    FlashCapture(ID3D12Device* device, ID3D12Fence* fence, ID3D12CommandQueue* queue)
        : device_(device), fence_(fence) {
        static std::atomic_uint session{};
        directory_ = requested_directory() / ("host-" + std::to_string(GetCurrentProcessId())
            + "-" + std::to_string(++session));
        std::filesystem::create_directories(directory_);
        std::array<wchar_t, 8> stereo_setting{};
        continuous_stereo_ = GetEnvironmentVariableW(L"XRFB_STEREO_CAPTURE",
            stereo_setting.data(), static_cast<DWORD>(stereo_setting.size())) == 1U
            && stereo_setting[0] == L'1';
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        frequency_ = static_cast<double>(frequency.QuadPart);
        check(queue->GetTimestampFrequency(&gpu_frequency_));
        create_resources();
        worker_ = std::thread([this] { worker_main(); });
        std::cout << "Flash capture enabled: " << directory_.string()
            << (continuous_stereo_
                ? " (continuous stereo images at up to 10 Hz, 128x72 per plane, 180 seconds)\n"
                : " (128x72 luminance, 180 seconds from first driving frame, at most 8 event windows)\n")
            << std::flush;
    }

    ~FlashCapture() {
        stop_correlation();
        // Owner drains completed GPU work before destroying us.
        { std::lock_guard lock{mutex_}; stopping_ = true; }
        wake_.notify_one();
        if (worker_.joinable()) worker_.join();
    }

    void drain() {
        const auto completed = fence_->GetCompletedValue();
        // Keep submission order, even when several fences complete together.
        while (!pending_.empty()) {
            auto& slot = slots_[pending_.front()];
            if (completed < slot.fence) break;
            auto sample = std::make_shared<Sample>();
            sample->meta = slot.meta;
            void* mapped{};
            const D3D12_RANGE range{0, bytes + 16};
            if (SUCCEEDED(slot.readback->Map(0, &range, &mapped))) {
                std::memcpy(sample->luma.data(), mapped, bytes);
                std::array<std::uint64_t, 2> ticks{};
                std::memcpy(ticks.data(), static_cast<const char*>(mapped) + bytes, 16);
                sample->meta.probe_gpu_us = static_cast<double>(ticks[1]-ticks[0])*1e6
                    / static_cast<double>(gpu_frequency_);
                const D3D12_RANGE written{0, 0};
                slot.readback->Unmap(0, &written);
                // Never wait for analysis/disk I/O on the render thread.
                std::unique_lock lock{mutex_, std::try_to_lock};
                if (lock.owns_lock() && queue_.size() < 128) {
                    queue_.push_back(std::move(sample));
                    wake_.notify_one();
                } else { ++cpu_drops_; }
            } else { ++cpu_drops_; }
            slot.fence = 0;
            pending_.pop_front();
        }
    }

    // Called after the actual projection draw. Restores all resource states;
    // changes only compute bindings. No displayed frame waits on CPU readback.
    void record(ID3D12GraphicsCommandList* commands,
        const std::array<ID3D12Resource*, 2>& sources, DXGI_FORMAT source_format,
        ID3D12Resource* output, DXGI_FORMAT target_format, Metadata meta,
        std::uint64_t completion_value) {
        const auto cpu_start = std::chrono::steady_clock::now();
        drain();
        if (failed_.load()) { stop_correlation(); return; }
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (start_qpc_ == 0) {
            if (!meta.driving) return;
            start_qpc_ = now.QuadPart;
            std::array<wchar_t, 8> timeline_setting{};
            const auto timeline_size = GetEnvironmentVariableW(
                L"XRFB_FLASH_CAPTURE_TIMELINE", timeline_setting.data(),
                static_cast<DWORD>(timeline_setting.size()));
            const auto timeline_requested = timeline_size == 1U &&
                timeline_setting[0] == L'1';
            if (timeline_requested) {
                correlation_event_ = CreateEventW(nullptr, TRUE, TRUE,
                    L"Local\\CheekyRender.FlashCapture.Correlation");
                if (correlation_event_ != nullptr) {
                    SetEvent(correlation_event_);
                    std::cout << "Flash capture: producer camera/Present correlation requested\n" << std::flush;
                } else {
                    std::cout << "Flash capture: producer correlation event unavailable error="
                        << GetLastError() << '\n' << std::flush;
                }
            }
        }
        if (static_cast<double>(now.QuadPart - start_qpc_) / frequency_ >= 180.0) {
            if (!limit_logged_) {
                limit_logged_ = true;
                stop_correlation();
                std::cout << "Flash capture: 180-second capture complete; rendering continues normally\n" << std::flush;
            }
            return;
        }
        // Stereo inspection must save stable scenes too. Limit GPU sampling
        // and disk use by time, independently of anomaly detection or FPS.
        if (continuous_stereo_ && last_sample_qpc_ != 0 &&
            static_cast<double>(now.QuadPart - last_sample_qpc_) / frequency_ < 0.1) return;
        last_sample_qpc_ = now.QuadPart;
        meta.qpc = now.QuadPart;
        meta.sample = ++attempts_;
        UINT index{};
        for (; index < slots_count && slots_[index].fence != 0; ++index) {}
        if (index == slots_count) { ++gpu_drops_; return; }
        auto& slot = slots_[index];
        const auto base = index * 5;
        for (UINT plane = 0; plane < planes; ++plane) {
            auto* texture = plane < 2 ? sources[plane] : output;
            if (!texture || (texture->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
                failed_ = true;
                std::cout << "Flash capture disabled: texture cannot be sampled\n" << std::flush;
                return;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = plane < 2 ? source_format : target_format;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2DArray.MipLevels = 1;
            view.Texture2DArray.ArraySize = 1;
            view.Texture2DArray.FirstArraySlice = plane < 2 ? 0
                : std::min<UINT>(plane - 2, output->GetDesc().DepthOrArraySize - 1);
            device_->CreateShaderResourceView(texture, &view, cpu_handle(base + plane));
        }
        commands->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index*2);
        barrier(commands, sources[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (sources[1] != sources[0]) barrier(commands, sources[1],
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(commands, output, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(commands, slot.gpu.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* heaps[]{heap_.Get()};
        commands->SetDescriptorHeaps(1, heaps);
        commands->SetComputeRootSignature(root_.Get());
        commands->SetPipelineState(pipeline_.Get());
        auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += static_cast<UINT64>(base) * increment_;
        commands->SetComputeRootDescriptorTable(0, gpu);
        commands->Dispatch(width / 8, (height + 7) / 8, 1);
        barrier(commands, slot.gpu.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        commands->CopyBufferRegion(slot.readback.Get(), 0, slot.gpu.Get(), 0, bytes);
        barrier(commands, output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        barrier(commands, sources[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (sources[1] != sources[0]) barrier(commands, sources[1],
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        commands->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index*2+1);
        commands->ResolveQueryData(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
            index*2, 2, slot.readback.Get(), bytes);
        meta.probe_cpu_us = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now()-cpu_start).count();
        slot.meta = meta;
        slot.fence = completion_value;
        pending_.push_back(index);
    }

private:
    void stop_correlation() noexcept {
        if (correlation_event_ != nullptr) {
            ResetEvent(correlation_event_);
            CloseHandle(correlation_event_);
            correlation_event_ = nullptr;
        }
    }
    struct Sample {
        Metadata meta;
        std::array<float, pixels * planes> luma{};
    };
    struct Slot {
        ComPtr<ID3D12Resource> gpu, readback;
        Metadata meta;
        std::uint64_t fence{};
    };
    static void check(HRESULT result) {
        if (FAILED(result)) throw std::runtime_error("flash capture D3D12 setup failed: "
            + std::to_string(static_cast<unsigned long>(result)));
    }
    static void barrier(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER value{};
        value.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        value.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        commands->ResourceBarrier(1, &value);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(UINT index) const {
        auto handle = heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * increment_;
        return handle;
    }
    void create_resources() {
        constexpr char shader[] = R"(
Texture2DArray<float4> beforeLeft : register(t0);
Texture2DArray<float4> beforeRight : register(t1);
Texture2DArray<float4> afterLeft : register(t2);
Texture2DArray<float4> afterRight : register(t3);
RWStructuredBuffer<float> result : register(u0);
float sampleLuma(Texture2DArray<float4> image, uint2 grid) {
    uint w, h, layers; image.GetDimensions(w, h, layers);
    float3 rgb = 0;
    // Four distributed taps per grid cell; preserve raw luminance without
    // auto-exposure or per-frame normalization that could hide a flash.
    [unroll] for (uint y = 0; y < 2; ++y)
    [unroll] for (uint x = 0; x < 2; ++x) {
        float2 uv = (float2(grid) + (float2(x,y) + 0.5) / 2) / float2(128,72);
        uint2 pos = min(uint2(uv * float2(w,h)), uint2(w-1,h-1));
        rgb += image.Load(int4(pos,0,0)).rgb * 0.25;
    }
    return dot(rgb, float3(0.2126, 0.7152, 0.0722));
}
[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= 128 || id.y >= 72) return;
    uint p = id.y * 128 + id.x;
    result[p] = sampleLuma(beforeLeft,id.xy);
    result[p+9216] = sampleLuma(beforeRight,id.xy);
    result[p+18432] = sampleLuma(afterLeft,id.xy);
    result[p+27648] = sampleLuma(afterRight,id.xy);
})";
        ComPtr<ID3DBlob> code, errors, signature;
        const auto compiled = D3DCompile(shader, sizeof(shader), "flash-capture", nullptr, nullptr,
            "main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0, &code, &errors);
        if (FAILED(compiled) && errors) throw std::runtime_error(std::string{
            static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()});
        check(compiled);
        const D3D12_DESCRIPTOR_RANGE ranges[]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 4}};
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC root_desc{};
        root_desc.NumParameters = 1;
        root_desc.pParameters = &parameter;
        check(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1,
            &signature, &errors));
        check(device_->CreateRootSignature(0, signature->GetBufferPointer(),
            signature->GetBufferSize(), IID_PPV_ARGS(&root_)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = root_.Get();
        pipeline.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&pipeline_)));
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = slots_count * 5;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&heap_)));
        increment_ = device_->GetDescriptorHandleIncrementSize(heap.Type);
        D3D12_QUERY_HEAP_DESC queries{};
        queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        queries.Count = slots_count*2;
        check(device_->CreateQueryHeap(&queries, IID_PPV_ARGS(&timestamps_)));
        for (UINT i = 0; i < slots_count; ++i) {
            auto& slot = slots_[i];
            D3D12_HEAP_PROPERTIES properties{};
            properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            properties.CreationNodeMask = properties.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = bytes;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            check(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE,
                &desc, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&slot.gpu)));
            properties.Type = D3D12_HEAP_TYPE_READBACK;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            desc.Width = bytes+16;
            check(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE,
                &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.readback)));
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = pixels * planes;
            uav.Buffer.StructureByteStride = sizeof(float);
            device_->CreateUnorderedAccessView(slot.gpu.Get(), nullptr, &uav, cpu_handle(i*5+4));
        }
    }

    static double distance(const Sample& a, UINT plane, const Sample& b, UINT other) {
        double total{};
        for (UINT p = 0; p < pixels; ++p) {
            total += std::abs(a.luma[plane*pixels+p] - b.luma[other*pixels+p]);
        }
        return total / pixels;
    }
    static double average(const Sample& a, UINT plane) {
        double total{};
        for (UINT p = 0; p < pixels; ++p) total += a.luma[plane*pixels+p];
        return total / pixels;
    }
    static double angle(const std::array<float,4>& a, const std::array<float,4>& b) {
        double dot{}, aa{}, bb{};
        for (UINT i=0;i<4;++i) { dot+=a[i]*b[i]; aa+=a[i]*a[i]; bb+=b[i]*b[i]; }
        if (aa < 0.01 || bb < 0.01) return 180;
        return 2 * std::acos(std::clamp(std::abs(dot)/std::sqrt(aa*bb),0.0,1.0)) * 180 / 3.141592653589793;
    }
    static bool valid_pose(const std::array<float,4>& pose) {
        double norm{};
        for(float v:pose) { if(!std::isfinite(v)) return false; norm+=v*v; }
        return norm>0.9 && norm<1.1;
    }
    static std::array<float,4> orientation(const XrView& view) {
        const auto& q=view.pose.orientation;
        return {q.x,q.y,q.z,q.w};
    }
    static bool same_configuration(const Metadata& a, const Metadata& b) {
        if (a.generation!=b.generation || a.stereo!=b.stereo || a.driving!=b.driving
            || a.cadence!=b.cadence || a.source_format!=b.source_format
            || a.target_format!=b.target_format) return false;
        // Ignore changing rotation, but reset comparisons for mapping, color,
        // source/target FOV and grading changes.
        for (UINT e=0;e<2;++e) {
            for (UINT i=0;i<40;++i) {
                if (i>=4 && i<16) continue;
                if (a.constants[e][i]!=b.constants[e][i]) return false;
            }
        }
        return true;
    }
    static void write_header(std::ostream& out) {
        out << "sample,qpc,display_time,generation,pair,revision,stereo,driving,cadence,source_width,source_height,source_format,target_format";
        for (UINT e=0;e<2;++e) {
            out << ",frame"<<e<<",render"<<e<<",capture_qpc"<<e;
            out << ",camera_eye"<<e<<",camera_sequence"<<e<<",camera_transformed"<<e;
            for (UINT i=0;i<4;++i) out<<",source_pose"<<e<<'_'<<i;
            for (UINT i=0;i<7;++i) out<<",submitted_pose"<<e<<'_'<<i;
            for (UINT i=0;i<4;++i) out<<",submitted_fov"<<e<<'_'<<i;
            for (UINT i=0;i<40;++i) out<<",warp_constant_bits"<<e<<'_'<<i;
        }
        for (UINT i=0;i<4;++i) out<<",warp_target"<<i;
        for (UINT i=0;i<4;++i) out<<",mean"<<i<<",delta"<<i;
        out<<",probe_gpu_us,probe_cpu_us,gpu_drops,cpu_drops,flags\n";
    }
    void write_row(std::ostream& out, const Sample& s, const Sample* previous,
        const std::string& flags) {
        const auto& m=s.meta;
        out<<m.sample<<','<<m.qpc<<','<<m.display_time<<','<<m.generation<<','<<m.pair<<','<<m.revision
            <<','<<m.stereo<<','<<m.driving<<','<<m.cadence<<','<<m.source_width<<','<<m.source_height
            <<','<<m.source_format<<','<<m.target_format;
        for (UINT e=0;e<2;++e) {
            out<<','<<m.frame[e]<<','<<m.render[e]<<','<<m.capture_qpc[e];
            out<<','<<m.camera_eye[e]<<','<<m.camera_sequence[e]<<','<<m.camera_transformed[e];
            for (auto v:m.source_pose[e]) out<<','<<v;
            const auto& p=m.submitted_views[e].pose;
            out<<','<<p.orientation.x<<','<<p.orientation.y<<','<<p.orientation.z<<','<<p.orientation.w
                <<','<<p.position.x<<','<<p.position.y<<','<<p.position.z;
            const auto& f=m.submitted_views[e].fov;
            out<<','<<f.angleLeft<<','<<f.angleRight<<','<<f.angleUp<<','<<f.angleDown;
            for (auto v:m.constants[e]) out<<','<<v;
        }
        for (auto v:m.warp_target) out<<','<<v;
        for (UINT p=0;p<4;++p) out<<','<<average(s,p)<<','<<(previous?distance(s,p,*previous,p):0);
        out<<','<<m.probe_gpu_us<<','<<m.probe_cpu_us<<','<<gpu_drops_.load()<<','<<cpu_drops_.load()<<','<<flags<<'\n';
    }
    void save_sample(const Sample& sample) {
        write_row(event_csv_,sample,nullptr,"");
        event_raw_.write(reinterpret_cast<const char*>(sample.luma.data()),bytes);
        // Portable grayscale contact sheet: before L/R on top, after L/R below.
        std::ofstream image{event_directory_/(std::to_string(sample.meta.sample)+".bmp"),std::ios::binary};
        BITMAPFILEHEADER file{};
        file.bfType=0x4d42; file.bfOffBits=sizeof(file)+sizeof(BITMAPINFOHEADER);
        file.bfSize=file.bfOffBits+width*height*4*3;
        BITMAPINFOHEADER info{};
        info.biSize=sizeof(info); info.biWidth=width*2; info.biHeight=height*2;
        info.biPlanes=1; info.biBitCount=24; info.biCompression=BI_RGB;
        image.write(reinterpret_cast<const char*>(&file),sizeof(file));
        image.write(reinterpret_cast<const char*>(&info),sizeof(info));
        for (UINT reverse_row=0;reverse_row<height*2;++reverse_row) for (UINT col=0;col<width*2;++col) {
            const UINT row=height*2-1-reverse_row;
            const auto plane=(row/height)*2+col/width;
            const float l=sample.luma[plane*pixels+(row%height)*width+col%width];
            const auto gray=static_cast<unsigned char>(255*std::sqrt(std::clamp(std::isfinite(l)?l:0.0F,0.0F,1.0F)));
            const std::array<unsigned char,3> rgb{gray,gray,gray};
            image.write(reinterpret_cast<const char*>(rgb.data()),3);
        }
        if (!event_csv_ || !event_raw_ || !image) throw std::runtime_error("event write failed");
    }

    void worker_main() noexcept {
        try { analyze(); }
        catch (const std::exception& error) {
            failed_=true;
            std::cout<<"Flash capture stopped: "<<error.what()<<'\n'<<std::flush;
        }
    }
    void analyze() {
        std::ofstream csv{directory_/"metrics.csv"};
        std::ofstream events{directory_/"events.csv"};
        if (!csv || !events) throw std::runtime_error("cannot open diagnostic output");
        csv.precision(9);
        write_header(csv);
        events<<"detection_sample,flags,event_window\n";
        if (continuous_stereo_) {
            event_directory_ = directory_ / "continuous";
            std::filesystem::create_directories(event_directory_);
            event_csv_.open(event_directory_ / "frames.csv");
            event_csv_.precision(9);
            event_raw_.open(event_directory_ / "luminance.f32", std::ios::binary);
            write_header(event_csv_);
        }
        std::deque<std::shared_ptr<Sample>> history;
        std::array<std::deque<std::shared_ptr<Sample>>,4> unique;
        std::array<double,2> last_fresh{}, fresh_interval{};
        std::array<bool,2> freeze_reported{};
        double interval{};
        UINT event_count{}, post_remaining{}, cooldown{}, processed{};
        std::uint64_t flags_count{};
        std::map<std::string,std::uint64_t> reasons;
        double gpu_total{}, cpu_total{}, gpu_max{}, cpu_max{};
        const auto summary = [&] {
            std::ofstream output{directory_/"summary.txt"};
            output<<"Processed frames: "<<processed<<"\nFlagged frames: "<<flags_count
                <<"\nImage mode: "<<(continuous_stereo_ ? "continuous, up to 10 Hz" : "event windows")
                <<"\nSaved windows: "<<event_count<<" / 8\nGPU slots unavailable: "<<gpu_drops_
                <<"\nCPU samples dropped: "<<cpu_drops_<<"\nQPC frequency: "<<frequency_
                <<"\nProbe GPU us (average / max): "<<gpu_total/std::max(1U,processed)<<" / "<<gpu_max
                <<"\nProbe CPU us (average / max): "<<cpu_total/std::max(1U,processed)<<" / "<<cpu_max
                <<"\nCandidate flags are not proof of eye swapping or reprojection failure.\n"
                <<"Capture observes host input/output, not runtime reprojection or headset scanout.\n";
            for(const auto& [reason,count]:reasons) output<<reason<<": "<<count<<'\n';
            if(!output) throw std::runtime_error("summary write failed");
        };
        summary();
        for (;;) {
            std::shared_ptr<Sample> s;
            {
                std::unique_lock lock{mutex_};
                wake_.wait(lock,[&]{return stopping_ || !queue_.empty();});
                if (queue_.empty()) break;
                s=std::move(queue_.front()); queue_.pop_front();
            }
            const auto* previous=history.empty()?nullptr:history.back().get();
            std::string flags;
            const auto flag=[&](const std::string& label) {
                if (!flags.empty()) flags+=';';
                flags+=label;
                ++reasons[label.substr(0,label.find("_suspect_sample_"))];
            };
            const bool reset=previous && (!same_configuration(s->meta,previous->meta)
                || s->meta.sample!=previous->meta.sample+1
                || static_cast<double>(s->meta.qpc-previous->meta.qpc)/frequency_>0.5);
            if (reset) {
                for (auto& list:unique) list.clear();
                fresh_interval={}; last_fresh={}; freeze_reported={}; interval=0;
                flag("baseline_reset");
            }
            bool finite=true;
            for (float v:s->luma) finite=finite && std::isfinite(v);
            if (!finite) { flag("nonfinite_pixels"); }
            const double time=static_cast<double>(s->meta.qpc)/frequency_;
            if (previous && !reset) {
                const double dt=static_cast<double>(s->meta.qpc-previous->meta.qpc)/frequency_;
                if (interval>0 && dt>std::max(0.025,interval*1.8)) flag("host_render_gap");
                interval=interval==0?dt:interval*0.95+std::min(dt,interval*2)*0.05;
            }
            for (UINT eye=0;eye<2;++eye) {
                const auto suffix="_eye"+std::to_string(eye);
                if (s->meta.stereo && s->meta.camera_eye[eye]!=eye+1)
                    flag("camera_eye_identity_mismatch"+suffix);
                if (!valid_pose(s->meta.source_pose[eye]) || !valid_pose(s->meta.warp_target)
                    || !valid_pose(orientation(s->meta.submitted_views[eye])))
                    flag("invalid_pose"+suffix);
                if (previous && !reset && s->meta.driving) {
                    if (s->meta.render[eye]<previous->meta.render[eye]) flag("render_id_regressed"+suffix);
                    const auto source_motion=angle(s->meta.source_pose[eye],previous->meta.source_pose[eye]);
                    const auto target_motion=angle(s->meta.warp_target,previous->meta.warp_target);
                    const auto submitted_motion=angle(orientation(s->meta.submitted_views[eye]),
                        orientation(previous->meta.submitted_views[eye]));
                    if (s->meta.frame[eye]==previous->meta.frame[eye] && source_motion>0.05)
                        flag("same_image_pose_changed"+suffix);
                    if (finite && s->meta.frame[eye]==previous->meta.frame[eye]
                        && distance(*s,eye,*previous,eye)>0.000001)
                        flag("same_frame_pixels_changed"+suffix);
                    if (source_motion>2 && target_motion<0.25) flag("source_pose_jump_candidate"+suffix);
                    // These are different coordinate spaces: compare changes,
                    // never demand that absolute quaternions be identical.
                    if (std::abs(target_motion-submitted_motion)>1)
                        flag("warp_submit_motion_disagreement"+suffix);
                }
                const bool fresh=!previous || s->meta.frame[eye]!=previous->meta.frame[eye];
                if (fresh) {
                    if (last_fresh[eye]>0) {
                        const auto dt=time-last_fresh[eye];
                        if (fresh_interval[eye]>0 && dt>std::max(0.045,2*fresh_interval[eye]))
                            flag("fresh_eye_gap_"+std::to_string(eye));
                        fresh_interval[eye]=fresh_interval[eye]==0?dt:
                            fresh_interval[eye]*0.95+std::min(dt,2*fresh_interval[eye])*0.05;
                    }
                    last_fresh[eye]=time;
                    freeze_reported[eye]=false;
                } else if (!freeze_reported[eye] && last_fresh[eye]>0
                    && time-last_fresh[eye]>std::max(0.10,fresh_interval[eye]*3)) {
                    flag("eye_update_stalled"+suffix);
                    freeze_reported[eye]=true;
                }
            }
            if (s->meta.stereo && s->meta.frame[0]==s->meta.frame[1]) flag("same_frame_both_eyes");
            for (UINT plane=0;plane<planes;++plane) {
                auto& list=unique[plane];
                const UINT eye=plane%2;
                // Reusing an eye image is normal in AFR, not a stale-frame fault.
                if (plane<2 && !list.empty() && list.back()->meta.frame[eye]==s->meta.frame[eye]) continue;
                if (finite && !list.empty() && s->meta.driving) {
                    const auto& prev=*list.back();
                    const auto delta=distance(*s,plane,prev,plane);
                    const auto scale=std::max(0.03,average(prev,plane));
                    const auto mean_change=average(*s,plane)-average(prev,plane);
                    UINT changed{};
                    for (UINT p=0;p<pixels;++p) {
                        const auto d=s->luma[plane*pixels+p]-prev.luma[plane*pixels+p];
                        if (d*mean_change>0 && std::abs(d)>0.04) ++changed;
                    }
                    const auto suffix="_p"+std::to_string(plane);
                    if (std::abs(mean_change)>std::max(0.045,scale*0.35) && changed>pixels/2)
                        flag("brightness_step"+suffix);
                    if (list.size()>=2) {
                        const auto& older=*list[list.size()-2];
                        const auto return_delta=distance(*s,plane,older,plane);
                        if (delta>0.055 && return_delta<delta*0.30
                            && distance(prev,plane,older,plane)>0.055)
                            flag("transient_return"+suffix+"_suspect_sample_"+std::to_string(prev.meta.sample));
                    }
                    const UINT opposite=(plane/2)*2+1-eye;
                    const auto pose_motion=plane<2
                        ? angle(s->meta.source_pose[eye],prev.meta.source_pose[eye])
                        : angle(s->meta.warp_target,prev.meta.warp_target);
                    if (s->meta.stereo && delta>0.02 && pose_motion<0.5
                        && distance(*s,plane,prev,opposite)<delta*0.5
                        && distance(prev,plane,prev,opposite)>0.015)
                        flag("opposite_eye_match_candidate"+suffix);
                    if (delta>0.06) {
                        for (std::size_t i=0;i+1<list.size();++i) {
                            if (distance(*s,plane,*list[i],plane)<0.004) {
                                flag("old_image_match"+suffix); break;
                            }
                        }
                        if (plane>=2 && previous && !reset
                            && angle(s->meta.warp_target,previous->meta.warp_target)<0.25
                            && distance(*s,eye,*previous,eye)<0.015)
                            flag("warp_output_jump_candidate"+suffix);
                    }
                }
                if (finite) { list.push_back(s); if(list.size()>8) list.pop_front(); }
                else list.clear();
            }
            write_row(csv,*s,reset?nullptr:previous,flags);
            if (continuous_stereo_) {
                save_sample(*s);
                if (processed % 10U == 0U) {
                    event_csv_.flush(); event_raw_.flush(); csv.flush();
                }
            }
            if (post_remaining>0) {
                save_sample(*s);
                if (--post_remaining==0) { event_csv_.close(); event_raw_.close(); }
            }
            if(cooldown>0) --cooldown;
            if (!flags.empty() && flags!="baseline_reset") {
                ++flags_count;
                if (!continuous_stereo_ && post_remaining==0 && cooldown==0 && event_count<8) {
                    event_directory_=directory_/("event-"+std::to_string(++event_count));
                    std::filesystem::create_directories(event_directory_);
                    event_csv_.open(event_directory_/"frames.csv");
                    event_csv_.precision(9);
                    event_raw_.open(event_directory_/"luminance.f32",std::ios::binary);
                    write_header(event_csv_);
                    for(const auto& old:history) save_sample(*old);
                    save_sample(*s);
                    post_remaining=30; cooldown=180;
                }
                events<<s->meta.sample<<','<<flags<<',';
                if(post_remaining>0) events<<event_directory_.filename().string();
                events<<'\n';
            }
            history.push_back(s); if(history.size()>60) history.pop_front();
            gpu_total+=s->meta.probe_gpu_us; cpu_total+=s->meta.probe_cpu_us;
            gpu_max=std::max(gpu_max,s->meta.probe_gpu_us); cpu_max=std::max(cpu_max,s->meta.probe_cpu_us);
            if (++processed%120==0) {
                csv.flush(); events.flush();
                if(!csv || !events) throw std::runtime_error("metrics write failed");
                summary();
            }
        }
        summary();
    }

    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> pipeline_;
    ComPtr<ID3D12DescriptorHeap> heap_;
    ComPtr<ID3D12QueryHeap> timestamps_;
    UINT64 gpu_frequency_{};
    UINT increment_{};
    std::array<Slot,slots_count> slots_;
    std::deque<UINT> pending_;
    std::filesystem::path directory_, event_directory_;
    std::ofstream event_csv_, event_raw_;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::shared_ptr<Sample>> queue_;
    bool stopping_{};
    bool limit_logged_{};
    bool continuous_stereo_{};
    HANDLE correlation_event_{};
    std::atomic_bool failed_{};
    std::atomic_uint64_t gpu_drops_{}, cpu_drops_{};
    std::uint64_t attempts_{};
    std::int64_t start_qpc_{};
    std::int64_t last_sample_qpc_{};
    double frequency_{};
};

} // namespace xrfb::openxr_host
