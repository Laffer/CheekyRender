#include "afw_quality_capture.hpp"
#include "xrfb/runtime_settings.hpp"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cmath>
#include <climits>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <atomic>

namespace xrfb::afw::quality_capture {
namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT max_width=1024, max_height=512;
constexpr UINT buffer_bytes=max_width*max_height*8;
constexpr unsigned burst_frames=4, burst_count=4;
struct Identity {
    dlss::FrameTokenIdentity token{};
    std::uint64_t render{}, camera{}, generation{};
    std::uint32_t eye{};
    std::array<float,16> head_view{};
    bool head_valid{}, valid{};
};
struct CopyLayout {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT source_width{}, source_height{}, left{}, top{}, row_bytes{};
    D3D12_BOX region{};
    D3D12_RESOURCE_STATES before{};
};
struct InputSlot {
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12Fence> fence;
    CopyLayout layout{};
    Identity current{};
    std::uint64_t ready{}, qpc{};
    bool busy{}, matched{};
};
struct Slot {
    std::array<ComPtr<ID3D12Resource>,4> readback;
    std::array<CopyLayout,2> guides{};
    InputSlot* input{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    Identity current{}, previous{};
    abi::Camera camera{};
    std::array<float,2> jitter{}, motion_scale{};
    std::uint64_t sequence{}, qpc{}, ready{};
    UINT width{}, height{}, left{}, top{};
    std::uint32_t requested{}, effective{};
    float world_scale{}, ipd{}, convergence{};
    std::array<float,16> clip_to_previous{};
    float invalid_motion{};
    bool motion_jittered{}, motion_dilated{}, same_eye_motion{};
    bool pending{}, busy{};
};
struct State {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    std::array<Slot,4> slots{};
    std::array<InputSlot,8> inputs{};
    Slot* pending{};
    Identity last{};
    HANDLE csv{INVALID_HANDLE_VALUE};
    HANDLE inputs_csv{INVALID_HANDLE_VALUE};
    std::wstring directory;
    std::uint64_t start{}, frequency{}, sequence{}, written{}, session{};
    unsigned burst{}, in_burst{};
    UINT width{}, height{}, left{}, top{}, crop_width{}, crop_height{};
    dlss::LogSink log{};
    bool active{}, key_down{}, failed{}, announced{}, input_warning{};
};
// Keep readbacks/fence alive for the process, including after capture finishes.
// No capture-end teardown, detached hooks, or background thread can race GPU use.
State& state=*new State;
struct WorldPacket {
    fh6::view_history::GuideOwnership owner{};
    std::uint64_t qpc{}, payload{}, caller{};
    std::uint32_t instance{}, count{}, selection{}, thread{};
    bool instanced{}, submitted{}, stable{};
    std::array<std::array<float,16>,3> matrices{};
    std::array<std::array<float,3>,3> origins{};
};
struct PacketCapture {
    SRWLOCK lock=SRWLOCK_INIT;
    std::atomic<std::uint64_t> deadline{}, dropped{};
    HANDLE csv{INVALID_HANDLE_VALUE};
    std::array<WorldPacket,2048> queue{}, flush{};
    std::size_t count{};
    std::uint64_t start{}, frequency{}, written{};
    std::array<std::uint32_t,4> sampled{};
    std::array<float,3> eye_position{};
    bool position_valid{}, failed{};
};
PacketCapture& packets=*new PacketCapture;

std::uint64_t ticks() noexcept {
    LARGE_INTEGER value{}; QueryPerformanceCounter(&value);
    return static_cast<std::uint64_t>(value.QuadPart);
}
void emit(const char* message) noexcept { if(state.log) state.log(message); }
bool write_bytes(HANDLE file,const void* data,DWORD bytes) noexcept {
    DWORD written{};
    return WriteFile(file,data,bytes,&written,nullptr)!=FALSE && written==bytes;
}
void drain_packets(bool finish) {
    if(finish) packets.deadline.store(0,std::memory_order_release);
    AcquireSRWLockExclusive(&packets.lock);
    const auto count=packets.count;
    std::copy_n(packets.queue.begin(),count,packets.flush.begin());
    packets.count=0;
    ReleaseSRWLockExclusive(&packets.lock);
    if(packets.csv==INVALID_HANDLE_VALUE) return;
    for(std::size_t i{};i<count && !packets.failed;++i) {
        const auto& p=packets.flush[i]; const auto& o=p.owner; const auto& c=o.camera;
        char text[512]{};
        std::snprintf(text,sizeof(text),"%llu,%.6f,%llu,%u,%llX,%u,%llu,%llu,%llu,%u,%llX,%llX,%u,%u,%u,%u,%u,%u,%u",
            p.qpc,static_cast<double>(p.qpc-packets.start)/packets.frequency,
            c.render_id,c.eye,c.token.pointer,c.token.index,c.camera_sequence,o.generation,
            static_cast<unsigned long long>(p.thread),o.reset?1U:0U,p.payload,p.caller,
            p.instance,p.count,p.selection,p.instanced?1U:0U,p.submitted?1U:0U,p.stable?1U:0U,
            static_cast<unsigned>(o.interval));
        std::string line{text};
        for(unsigned j{};j<3;++j) {
            for(const auto f:p.matrices[j]) { std::snprintf(text,sizeof(text),",%.9g",f); line+=text; }
            for(const auto f:p.origins[j]) { std::snprintf(text,sizeof(text),",%.9g",f); line+=text; }
        }
        line+='\n';
        if(!write_bytes(packets.csv,line.data(),static_cast<DWORD>(line.size()))) packets.failed=true;
        else ++packets.written;
    }
    if(finish || packets.failed) {
        packets.deadline.store(0,std::memory_order_release);
        const auto end="# finished saved="+std::to_string(packets.written)+
            " dropped="+std::to_string(packets.dropped.load())+"\n";
        write_bytes(packets.csv,end.data(),static_cast<DWORD>(end.size()));
        CloseHandle(packets.csv); packets.csv=INVALID_HANDLE_VALUE;
    }
}
bool begin_packets() {
    if(packets.csv!=INVALID_HANDLE_VALUE) drain_packets(true);
    packets.csv=CreateFileW((state.directory+L"\\world-packets.csv").c_str(),GENERIC_WRITE,
        FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(packets.csv==INVALID_HANDLE_VALUE) return false;
    std::string header="# Native/selected world packets passed to the unchanged native uploader through data-slot interception. CPU source rings and game instructions unchanged.\n"
        "# payload is the native destination buffer identity (not the CPU transform payload); caller_rva is the verified world upload caller. count=1 represents one world packet, not the source object's instance count.\n"
        "# Four 125ms windows at 0/2/4/6 seconds. Nearby (32m) packets plus direct instanced draws. The previous presented eye position only filters distance; it never assigns ownership. Bounded queue, no worker I/O/waits.\n"
        "# SelectionReason: 0=selected 1=invalid_transform 2=key_changed 3=repeated_changed 4=reset 5=previous_not_adjacent 6=frame_gap 7=cache_full. submitted=0 can mean valid unchanged history. owner_stable is checked before upload.\n"
        "qpc,seconds,render,eye,token_pointer,token_index,camera_sequence,generation,thread,reset,payload,caller_rva,instance,count,selection,instanced,submitted,owner_stable,interval";
    for(const char* kind:{"current","native_previous","selected_previous"}) {
        for(unsigned i{};i<16;++i) header+=","+std::string(kind)+"_"+std::to_string(i);
        for(unsigned i{};i<3;++i) header+=","+std::string(kind)+"_origin_"+std::to_string(i);
    }
    header+='\n';
    if(!write_bytes(packets.csv,header.data(),static_cast<DWORD>(header.size()))) {
        CloseHandle(packets.csv); packets.csv=INVALID_HANDLE_VALUE; return false;
    }
    AcquireSRWLockExclusive(&packets.lock);
    packets.count=0; packets.start=state.start; packets.frequency=state.frequency;
    packets.written=0; packets.sampled={}; packets.failed=false;
    packets.dropped.store(0); packets.position_valid=false;
    packets.deadline.store(state.start+state.frequency*8U,std::memory_order_release);
    ReleaseSRWLockExclusive(&packets.lock);
    return true;
}
void fail(const char* message) noexcept {
    packets.deadline.store(0,std::memory_order_release);
    if(packets.csv!=INVALID_HANDLE_VALUE) CloseHandle(packets.csv);
    packets.csv=INVALID_HANDLE_VALUE;
    state.failed=true; state.active=false;
    if(state.csv!=INVALID_HANDLE_VALUE) CloseHandle(state.csv);
    if(state.inputs_csv!=INVALID_HANDLE_VALUE) CloseHandle(state.inputs_csv);
    state.csv=INVALID_HANDLE_VALUE;
    state.inputs_csv=INVALID_HANDLE_VALUE;
    emit(message);
}
bool supported(DXGI_FORMAT format) noexcept {
    return format==DXGI_FORMAT_R8G8B8A8_UNORM || format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        format==DXGI_FORMAT_B8G8R8A8_UNORM || format==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
        format==DXGI_FORMAT_B8G8R8X8_UNORM || format==DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}
bool initialize(ID3D12GraphicsCommandList* commands,ID3D12Fence* fence) {
    if(state.device) return state.fence.Get()==fence;
    if(FAILED(commands->GetDevice(IID_PPV_ARGS(&state.device)))) return false;
    state.fence=fence;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width=buffer_bytes; buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=1;
    buffer.SampleDesc.Count=1; buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_READBACK;
    for(auto& slot:state.slots) for(auto& resource:slot.readback)
        if(FAILED(state.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&resource)))) return false;
    for(auto& slot:state.inputs)
        if(FAILED(state.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&slot.readback)))) return false;
    LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
    state.frequency=static_cast<std::uint64_t>(frequency.QuadPart);
    return state.frequency!=0U;
}
bool begin() {
    const auto length=GetEnvironmentVariableW(L"LOCALAPPDATA",nullptr,0);
    if(length==0) return false;
    std::wstring local(length,L'\0');
    const auto copied=GetEnvironmentVariableW(L"LOCALAPPDATA",local.data(),length);
    if(copied==0 || copied>=length) return false;
    local.resize(copied);
    const auto logs=local+L"\\CheekyRender\\Logs";
    wchar_t name[160]{};
    swprintf_s(name,L"\\fh6-%lu-afw-quality-%llu-%llu",GetCurrentProcessId(),
               ++state.session,ticks());
    state.directory=logs+name;
    if(!CreateDirectoryW(state.directory.c_str(),nullptr)) return false;
    const auto path=state.directory+L"\\frames.csv";
    state.csv=CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,
                         CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(state.csv==INVALID_HANDLE_VALUE) return false;
    state.inputs_csv=CreateFileW((state.directory+L"\\inputs.csv").c_str(),GENERIC_WRITE,
        FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(state.inputs_csv==INVALID_HANDLE_VALUE) return false;
    const std::string inputs_header=
        "# Raw .bin files contain packed little-endian rows, without GPU row-pitch padding. Format is the copy footprint DXGI_FORMAT; depth is plane 0 only.\n"
        "# pre-dlss BMP previews of float color use c/(1+c), then gamma 1/2.2; raw color is preserved without conversion. Crops cover the output crop's normalized viewport region, rounded outwards.\n"
        "capture,kind,eye,token_pointer,token_index,render,camera_sequence,generation,qpc,format,source_width,source_height,region_left,region_top,region_right,region_bottom,crop_left,crop_top,crop_width,crop_height,packed_row_bytes,source_state,input_fence_value\n";
    if(!write_bytes(state.inputs_csv,inputs_header.data(),static_cast<DWORD>(inputs_header.size()))) return false;
    std::string header="# AFW cockpit comparison; Ctrl+Shift+F10; four bursts of four consecutive frames over eight seconds\n";
    header+="# Native and reconstructed images are different eye viewpoints. Compare temporal sequences by eye, not unaligned pixels. Matrices use the runtime column-vector layout (same bytes as Streamline row-vector matrices).\n";
    header+="# qpc_frequency="+std::to_string(state.frequency)+"\n";
    header+="capture,qpc,seconds,token_pointer,token_index,render,camera_sequence,generation,native_eye,reconstructed_eye,history_valid,history_render,history_camera_sequence,history_generation,history_eye,requested_options,effective_options,width,height,format,crop_left,crop_top,crop_width,crop_height,motion_scale_x,motion_scale_y,jitter_x,jitter_y,world_scale,ipd_m,convergence_m,head_valid,history_head_valid,same_eye_motion,motion_jittered,motion_dilated,invalid_motion";
    for(const char* matrix:{"src_view_to_world","src_view_to_clip","dest_view_to_world",
                           "dest_view_to_clip","corrected_history_view_to_world",
                           "head_view","history_head_view","clip_to_previous"})
        for(unsigned i{};i<16U;++i) header+=","+std::string(matrix)+"_"+std::to_string(i);
    header+='\n';
    if(!write_bytes(state.csv,header.data(),static_cast<DWORD>(header.size()))) return false;
    state.start=ticks(); state.sequence=state.written=0;
    state.burst=state.in_burst=0; state.active=true; state.input_warning=false;
    if(!begin_packets()) emit("AFW world packet capture unavailable; image capture remains active");
    emit("AFW cockpit input capture started: 8 seconds; keep head still, stay parked for 3 seconds, then drive. Saving pre-DLSS/native/reconstructed color, raw motion/depth and exact tags in Logs/fh6-PID-afw-quality-SESSION-TICKS");
    return true;
}
bool save_bmp(const std::wstring& path,UINT width,UINT height,
              const std::vector<unsigned char>& pixels) {
    const auto file=CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,
                              CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE) return false;
    BITMAPFILEHEADER header{};
    header.bfType=0x4D42; header.bfOffBits=sizeof(header)+sizeof(BITMAPINFOHEADER);
    header.bfSize=header.bfOffBits+static_cast<DWORD>(pixels.size());
    BITMAPINFOHEADER info{}; info.biSize=sizeof(info);
    info.biWidth=static_cast<LONG>(width); info.biHeight=-static_cast<LONG>(height);
    info.biPlanes=1; info.biBitCount=32; info.biCompression=BI_RGB;
    info.biSizeImage=static_cast<DWORD>(pixels.size());
    const bool ok=write_bytes(file,&header,sizeof(header)) && write_bytes(file,&info,sizeof(info)) &&
        write_bytes(file,pixels.data(),static_cast<DWORD>(pixels.size()));
    CloseHandle(file); return ok;
}
bool save_image(const Slot& slot,unsigned image) {
    const auto width=slot.layout.Footprint.Width, height=slot.layout.Footprint.Height;
    std::vector<unsigned char> pixels(width*height*4U);
    const auto end=slot.layout.Offset+static_cast<std::uint64_t>(slot.layout.Footprint.RowPitch)*(height-1U)+width*4U;
    const D3D12_RANGE range{static_cast<SIZE_T>(slot.layout.Offset),static_cast<SIZE_T>(end)};
    void* mapped{};
    if(FAILED(slot.readback[image]->Map(0,&range,&mapped))) return false;
    const bool rgba=slot.layout.Footprint.Format==DXGI_FORMAT_R8G8B8A8_UNORM ||
                    slot.layout.Footprint.Format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    for(UINT y{};y<height;++y) {
        auto* output=pixels.data()+y*width*4U;
        const auto* input=static_cast<const unsigned char*>(mapped)+slot.layout.Offset+
                          y*slot.layout.Footprint.RowPitch;
        std::memcpy(output,input,width*4U);
        for(UINT x{};x<width;++x) {
            if(rgba) std::swap(output[x*4U],output[x*4U+2U]);
            output[x*4U+3U]=255U;
        }
    }
    const D3D12_RANGE no_write{0,0}; slot.readback[image]->Unmap(0,&no_write);
    const auto eye=image==0U?slot.current.eye:1U-slot.current.eye;
    wchar_t name[160]{};
    swprintf_s(name,L"\\%04llu-render%llu-%s-%s.bmp",slot.sequence,slot.current.render,
               image==0U?L"native":L"reconstructed",eye==0U?L"left":L"right");
    return save_bmp(state.directory+name,width,height,pixels);
}
float unsigned_float(UINT bits,UINT mantissa_bits) noexcept {
    const auto mask=(1U<<mantissa_bits)-1U;
    const auto exponent=bits>>mantissa_bits, mantissa=bits&mask;
    if(exponent==31U) return 0.0F;
    if(exponent==0U) return std::ldexp(static_cast<float>(mantissa),-14-static_cast<int>(mantissa_bits));
    return std::ldexp(1.0F+static_cast<float>(mantissa)/(mask+1U),static_cast<int>(exponent)-15);
}
float half_float(UINT bits) noexcept {
    const float value=unsigned_float(bits&0x7FFFU,10U);
    return (bits&0x8000U)!=0U?-value:value;
}
bool save_preview(const std::wstring& path,const CopyLayout& layout,
                  const std::vector<unsigned char>& raw) {
    const auto format=layout.footprint.Footprint.Format;
    const auto width=layout.footprint.Footprint.Width, height=layout.footprint.Footprint.Height;
    if(!supported(format) && format!=DXGI_FORMAT_R11G11B10_FLOAT &&
        format!=DXGI_FORMAT_R16G16B16A16_FLOAT) return true; // Raw data remains available.
    std::vector<unsigned char> pixels(width*height*4U);
    const auto pixel_bytes=layout.row_bytes/width;
    for(UINT i{};i<width*height;++i) {
        const auto* source=raw.data()+i*pixel_bytes;
        auto* dest=pixels.data()+i*4U;
        if(supported(format)) {
            std::memcpy(dest,source,4U);
            if(format==DXGI_FORMAT_R8G8B8A8_UNORM || format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
                std::swap(dest[0],dest[2]);
        } else {
            std::array<float,3> rgb{};
            if(format==DXGI_FORMAT_R11G11B10_FLOAT) {
                UINT word{}; std::memcpy(&word,source,4U);
                rgb={unsigned_float(word&0x7FFU,6U),unsigned_float((word>>11U)&0x7FFU,6U),
                     unsigned_float(word>>22U,5U)};
            } else {
                std::array<std::uint16_t,4> words{}; std::memcpy(words.data(),source,8U);
                for(unsigned j{};j<3U;++j) rgb[j]=half_float(words[j]);
            }
            for(unsigned j{};j<3U;++j) {
                const float value=std::isfinite(rgb[j])?std::max(0.0F,rgb[j]):0.0F;
                dest[2U-j]=static_cast<unsigned char>(std::clamp(std::pow(value/(1.0F+value),1.0F/2.2F)*255.0F,0.0F,255.0F));
            }
        }
        dest[3]=255U;
    }
    return save_bmp(path,width,height,pixels);
}
bool save_raw(const Slot& slot,const wchar_t* kind,const char* label,ID3D12Resource* readback,
              const CopyLayout& layout,std::uint64_t qpc) {
    const auto& footprint=layout.footprint;
    const auto height=footprint.Footprint.Height;
    const auto end=footprint.Offset+static_cast<std::uint64_t>(footprint.Footprint.RowPitch)*(height-1U)+layout.row_bytes;
    const D3D12_RANGE range{static_cast<SIZE_T>(footprint.Offset),static_cast<SIZE_T>(end)};
    std::vector<unsigned char> raw(layout.row_bytes*height);
    void* mapped{};
    if(FAILED(readback->Map(0U,&range,&mapped))) return false;
    for(UINT y{};y<height;++y)
        std::memcpy(raw.data()+y*layout.row_bytes,static_cast<const unsigned char*>(mapped)+
            footprint.Offset+y*footprint.Footprint.RowPitch,layout.row_bytes);
    const D3D12_RANGE no_write{0,0}; readback->Unmap(0U,&no_write);
    wchar_t name[160]{};
    swprintf_s(name,L"\\%04llu-render%llu-%s-%s",slot.sequence,slot.current.render,kind,
               slot.current.eye==0U?L"left":L"right");
    const auto stem=state.directory+name;
    const auto file=CreateFileW((stem+L".bin").c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,
                              CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE) return false;
    const bool saved=write_bytes(file,raw.data(),static_cast<DWORD>(raw.size()));
    CloseHandle(file);
    if(!saved || (std::wstring_view(kind)==L"pre-dlss" && !save_preview(stem+L".bmp",layout,raw))) return false;
    const auto& c=slot.current;
    char line[768]{};
    std::snprintf(line,sizeof(line),"%llu,%s,%u,%llX,%u,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu\n",
        slot.sequence,label,c.eye,c.token.pointer,c.token.index,c.render,c.camera,c.generation,qpc,
        static_cast<unsigned>(footprint.Footprint.Format),layout.source_width,layout.source_height,
        layout.region.left,layout.region.top,layout.region.right,layout.region.bottom,
        layout.left,layout.top,footprint.Footprint.Width,height,layout.row_bytes,
        static_cast<unsigned>(layout.before),slot.input->ready);
    return write_bytes(state.inputs_csv,line,static_cast<DWORD>(std::strlen(line)));
}
bool save_frame(const Slot& slot) {
    const auto& c=slot.current; const auto& p=slot.previous;
    char text[1024]{};
    std::snprintf(text,sizeof(text),
        "%llu,%llu,%.6f,%llX,%u,%llu,%llu,%llu,%u,%u,%u,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%u,%u",
        slot.sequence,slot.qpc,static_cast<double>(slot.qpc-state.start)/state.frequency,
        c.token.pointer,c.token.index,c.render,c.camera,c.generation,c.eye,1U-c.eye,
        p.valid?1U:0U,p.render,p.camera,p.generation,p.eye,slot.requested,slot.effective,
        slot.width,slot.height,static_cast<unsigned>(slot.layout.Footprint.Format),
        slot.left,slot.top,slot.layout.Footprint.Width,slot.layout.Footprint.Height,
        slot.motion_scale[0],slot.motion_scale[1],slot.jitter[0],slot.jitter[1],
        slot.world_scale,slot.ipd,slot.convergence,c.head_valid?1U:0U,p.head_valid?1U:0U);
    std::string line{text};
    std::snprintf(text,sizeof(text),",%u,%u,%u,%.9g",slot.same_eye_motion?1U:0U,
        slot.motion_jittered?1U:0U,slot.motion_dilated?1U:0U,slot.invalid_motion);
    line+=text;
    for(const float* matrix:{slot.camera.src_view_to_world.values,slot.camera.src_view_to_clip.values,
        slot.camera.dest_view_to_world.values,slot.camera.dest_view_to_clip.values,
        slot.camera.ui_view_to_world.values,c.head_view.data(),p.head_view.data(),slot.clip_to_previous.data()})
        for(unsigned i{};i<16U;++i) {
            std::snprintf(text,sizeof(text),",%.9g",matrix[i]); line+=text;
        }
    line+='\n';
    return write_bytes(state.csv,line.data(),static_cast<DWORD>(line.size()));
}
void drain_impl() {
    drain_packets(!state.active || (state.start && ticks()-state.start>=state.frequency*8U));
    if(!state.fence || state.failed) return;
    const auto completed=state.fence->GetCompletedValue();
    if(completed==UINT64_MAX) { fail("AFW cockpit capture stopped: device removed"); return; }
    bool busy{};
    for(auto& slot:state.slots) {
        if(!slot.busy) continue;
        if(slot.pending || slot.ready==0U || completed<slot.ready) { busy=true; continue; }
        const auto input_completed=slot.input->fence->GetCompletedValue();
        if(input_completed==UINT64_MAX) { fail("AFW cockpit capture stopped: input device removed"); return; }
        if(input_completed<slot.input->ready) { busy=true; continue; }
        if(!save_image(slot,0U) || !save_image(slot,1U) ||
            !save_raw(slot,L"pre-dlss","pre-dlss",slot.input->readback.Get(),slot.input->layout,slot.input->qpc) ||
            !save_raw(slot,L"depth","depth",slot.readback[2].Get(),slot.guides[0],slot.qpc) ||
            !save_raw(slot,L"motion","motion",slot.readback[3].Get(),slot.guides[1],slot.qpc) || !save_frame(slot)) {
            fail("AFW cockpit capture stopped: image/readback write failed; rendering unchanged"); return;
        }
        ++state.written; slot.busy=false; slot.ready=0;
        slot.input->busy=slot.input->matched=false; slot.input=nullptr;
    }
    if(state.active && ticks()-state.start>=state.frequency*8U) state.active=false;
    if(!state.active && !busy && state.csv!=INVALID_HANDLE_VALUE) {
        const auto end="# finished captured="+std::to_string(state.sequence)+
                       " saved="+std::to_string(state.written)+"\n";
        write_bytes(state.csv,end.data(),static_cast<DWORD>(end.size()));
        FlushFileBuffers(state.csv); CloseHandle(state.csv); state.csv=INVALID_HANDLE_VALUE;
        FlushFileBuffers(state.inputs_csv); CloseHandle(state.inputs_csv); state.inputs_csv=INVALID_HANDLE_VALUE;
        emit("AFW cockpit input capture finished; color BMPs, raw inputs, frames.csv, inputs.csv and world-packets.csv saved. Press Ctrl+Shift+F10 to capture again");
    }
}
void transition(ID3D12GraphicsCommandList* commands,ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after) noexcept {
    if(before==after) return;
    D3D12_RESOURCE_BARRIER barrier{}; barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition={resource,0U,before,after}; commands->ResourceBarrier(1U,&barrier);
}
bool raw_format(DXGI_FORMAT format) noexcept {
    return supported(format) || format==DXGI_FORMAT_R11G11B10_FLOAT ||
        format==DXGI_FORMAT_R16G16B16A16_FLOAT || format==DXGI_FORMAT_R16G16_FLOAT ||
        format==DXGI_FORMAT_R32G32_FLOAT || format==DXGI_FORMAT_R32_FLOAT ||
        format==DXGI_FORMAT_R32_TYPELESS || format==DXGI_FORMAT_R32G8X24_TYPELESS ||
        format==DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
}
bool prepare_copy(ID3D12Resource* resource,D3D12_BOX region,D3D12_RESOURCE_STATES before,
                  CopyLayout& layout) noexcept {
    if(!resource || !state.width || !state.height) return false;
    auto desc=resource->GetDesc();
    if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1U ||
        desc.MipLevels!=1U || desc.DepthOrArraySize!=1U || desc.Width>UINT_MAX || !raw_format(desc.Format) ||
        (desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)!=0U ||
        region.right<=region.left || region.bottom<=region.top ||
        region.right>desc.Width || region.bottom>desc.Height) return false;
    layout={}; layout.source_width=static_cast<UINT>(desc.Width); layout.source_height=desc.Height;
    layout.region=region; layout.before=before;
    const auto rw=region.right-region.left, rh=region.bottom-region.top;
    const auto scale=[](UINT pixel,UINT size,UINT full,bool round_up) {
        return static_cast<UINT>((static_cast<std::uint64_t>(pixel)*size+(round_up?full-1U:0U))/full);
    };
    layout.left=region.left+scale(state.left,rw,state.width,false);
    layout.top=region.top+scale(state.top,rh,state.height,false);
    const auto right=region.left+scale(state.left+state.crop_width,rw,state.width,true);
    const auto bottom=region.top+scale(state.top+state.crop_height,rh,state.height,true);
    desc.Width=right-layout.left; desc.Height=bottom-layout.top;
    if(!desc.Width || !desc.Height || desc.Width>max_width || desc.Height>max_height) return false;
    UINT rows{}; UINT64 row_bytes{}, total{};
    state.device->GetCopyableFootprints(&desc,0U,1U,0U,&layout.footprint,&rows,&row_bytes,&total);
    if(total>buffer_bytes || total==UINT64_MAX || rows!=desc.Height || row_bytes>UINT_MAX ||
        row_bytes<desc.Width || row_bytes>desc.Width*8U) return false;
    layout.row_bytes=static_cast<UINT>(row_bytes);
    return true;
}
void copy_readback(ID3D12GraphicsCommandList* commands,ID3D12Resource* resource,
                   ID3D12Resource* readback,const CopyLayout& layout) noexcept {
    D3D12_TEXTURE_COPY_LOCATION source{}; source.pResource=resource;
    source.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION destination{}; destination.pResource=readback;
    destination.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint=layout.footprint;
    const D3D12_BOX crop{layout.left,layout.top,0U,
        layout.left+layout.footprint.Footprint.Width,layout.top+layout.footprint.Footprint.Height,1U};
    transition(commands,resource,layout.before,D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyTextureRegion(&destination,0U,0U,0U,&source,&crop);
    transition(commands,resource,D3D12_RESOURCE_STATE_COPY_SOURCE,layout.before);
}
Identity identity(const Input& input) noexcept {
    return {input.token,input.render_id,input.camera_sequence,input.history_generation,
            input.eye,input.head_view,input.head_view_valid,true};
}
bool same(const Identity& a,const Input& input) noexcept {
    return a.valid && input.token.valid && a.token.valid &&
        a.token.pointer==input.token.pointer && a.token.index==input.token.index &&
        a.render==input.render_id && a.camera==input.camera_sequence &&
        a.generation==input.history_generation && a.eye==input.eye;
}
} // namespace

void record_input(ID3D12GraphicsCommandList* commands,const Input& input,ID3D12Fence* fence,
                  std::uint64_t ready_value) noexcept {
    if (!performance_diagnostics_enabled()) return;
    try {
        if(!state.active || state.failed || !state.device || !commands || !fence ||
            state.burst>=burst_count || ticks()-state.start>=state.frequency*8U ||
            ticks()-state.start<state.frequency*2U*state.burst) return;
        InputSlot* selected{};
        for(auto& slot:state.inputs) {
            if(slot.busy && same(slot.current,input)) return; // Repeated evaluation never overwrites a copy.
            if(slot.busy && !slot.matched && slot.current.render<=state.last.render && slot.fence) {
                const auto completed=slot.fence->GetCompletedValue();
                if(completed!=UINT64_MAX && completed>=slot.ready) slot.busy=false;
            }
            if(!selected && !slot.busy) selected=&slot;
        }
        if(!selected) return; // Skip rather than wait for an in-flight readback.
        CopyLayout layout{};
        if(!prepare_copy(input.color,input.color_region,input.color_state,layout)) {
            if(!state.input_warning) {
                emit("AFW cockpit input capture: pre-DLSS color layout unavailable; unpaired outputs skipped");
                state.input_warning=true;
            }
            return;
        }
        selected->layout=layout; selected->current=identity(input); selected->fence=fence;
        selected->ready=ready_value; selected->qpc=ticks(); selected->matched=false;
        copy_readback(commands,input.color,selected->readback.Get(),layout);
        selected->busy=true;
    } catch(...) { fail("AFW cockpit input capture stopped; GPU buffers retained"); }
}
void record(ID3D12GraphicsCommandList* commands,ID3D12Resource* native,
            const abi::Texture& reconstructed,ID3D12Resource* depth,ID3D12Resource* motion,
            const Input& input,const abi::Camera& camera,
            bool clear,std::uint32_t requested,std::uint32_t effective,
            const ControlBlockV1& settings,ID3D12Fence* fence,dlss::LogSink log) noexcept {
    if (!performance_diagnostics_enabled()) return;
    try {
        state.log=log; drain_impl();
        auto previous=state.last; state.last=identity(input);
        previous.valid=previous.valid && !clear && previous.generation==input.history_generation &&
            previous.render+1U==input.render_id && previous.eye==1U-input.eye;
        if(!state.announced) {
            emit("AFW cockpit comparison capture available: Ctrl+Shift+F10 while the game is focused; no automatic capture");
            state.announced=true;
        }
        const bool down=(GetAsyncKeyState(VK_CONTROL)&0x8000)!=0 &&
            (GetAsyncKeyState(VK_SHIFT)&0x8000)!=0 && (GetAsyncKeyState(VK_F10)&0x8000)!=0;
        const bool pressed=down && !state.key_down; state.key_down=down;
        if(state.failed || !commands || !native || !reconstructed.resource || !fence || input.eye>1U) return;
        const auto desc=native->GetDesc(), other=reconstructed.resource->GetDesc();
        if(pressed && !state.active && state.csv==INVALID_HANDLE_VALUE && !state.pending) {
            DWORD foreground{}; GetWindowThreadProcessId(GetForegroundWindow(),&foreground);
            if(foreground!=GetCurrentProcessId()) return;
            if(!supported(desc.Format) || desc.Format!=other.Format ||
                desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                other.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                desc.SampleDesc.Count!=1U || other.SampleDesc.Count!=1U ||
                desc.Width!=other.Width || desc.Height!=other.Height || desc.Width==0U || desc.Height==0U) {
                emit("AFW cockpit capture skipped: unsupported color format or dimensions"); return;
            }
            if(!initialize(commands,fence) || !begin()) {
                fail("AFW cockpit capture unavailable; rendering unchanged"); return;
            }
            state.width=static_cast<UINT>(desc.Width); state.height=desc.Height;
            state.crop_width=std::min(max_width,state.width); state.crop_height=std::min(max_height,state.height);
            state.left=(state.width-state.crop_width)/2U; state.top=(state.height-state.crop_height)/2U;
        }
        if(!state.active || clear || state.pending || state.burst>=burst_count) return;
        AcquireSRWLockExclusive(&packets.lock);
        for(unsigned i{};i<3;++i) packets.eye_position[i]=camera.src_view_to_world.values[12+i];
        packets.position_valid=true;
        ReleaseSRWLockExclusive(&packets.lock);
        if(ticks()-state.start<state.frequency*2U*state.burst) return;
        if(!supported(desc.Format) || desc.Format!=other.Format ||
            desc.SampleDesc.Count!=1U || other.SampleDesc.Count!=1U ||
            desc.Width!=other.Width || desc.Height!=other.Height || desc.Width==0U || desc.Height==0U) {
            state.active=false; emit("AFW cockpit capture paused after color layout changed"); return;
        }
        Slot* slot{};
        for(auto& candidate:state.slots) if(!candidate.busy) { slot=&candidate; break; }
        if(!slot) return; // Never overwrite an in-flight readback or wait for it.
        InputSlot* paired{};
        for(auto& candidate:state.inputs)
            if(candidate.busy && !candidate.matched && same(candidate.current,input)) { paired=&candidate; break; }
        if(!paired || desc.Width!=state.width || desc.Height!=state.height || !depth || !motion) return;
        const auto depth_desc=depth->GetDesc(), motion_desc=motion->GetDesc();
        std::array<CopyLayout,2> guides{};
        if(!prepare_copy(depth,{0U,0U,0U,static_cast<UINT>(depth_desc.Width),depth_desc.Height,1U},
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,guides[0]) ||
            !prepare_copy(motion,{0U,0U,0U,static_cast<UINT>(motion_desc.Width),motion_desc.Height,1U},
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,guides[1])) {
            fail("AFW cockpit input capture stopped: unsupported private guide footprint"); return;
        }
        const UINT width=std::min(max_width,static_cast<UINT>(desc.Width));
        const UINT height=std::min(max_height,desc.Height);
        slot->width=static_cast<UINT>(desc.Width); slot->height=desc.Height;
        slot->left=(slot->width-width)/2U; slot->top=(slot->height-height)/2U;
        slot->layout={0U,{desc.Format,width,height,1U,(width*4U+255U)&~255U}};
        slot->current=identity(input); slot->previous=previous; slot->camera=camera;
        slot->requested=requested; slot->effective=effective;
        slot->world_scale=settings.world_scale; slot->ipd=settings.effective_ipd_m;
        slot->convergence=settings.convergence_m; slot->jitter=input.jitter;
        slot->motion_scale=input.motion_scale; slot->qpc=ticks();
        slot->clip_to_previous=input.clip_to_previous; slot->invalid_motion=input.invalid_motion;
        slot->motion_jittered=input.motion_jittered; slot->motion_dilated=input.motion_dilated;
        slot->same_eye_motion=input.same_eye_motion; slot->input=paired; slot->guides=guides;
        slot->sequence=++state.sequence;
        const D3D12_BOX crop{slot->left,slot->top,0U,slot->left+width,slot->top+height,1U};
        for(unsigned i{};i<2U;++i) {
            auto* resource=i==0U?native:reconstructed.resource;
            const auto before=i==0U?D3D12_RESOURCE_STATE_PRESENT:reconstructed.state;
            D3D12_TEXTURE_COPY_LOCATION source{}; source.pResource=resource;
            source.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION destination{}; destination.pResource=slot->readback[i].Get();
            destination.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            destination.PlacedFootprint=slot->layout;
            transition(commands,resource,before,D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands->CopyTextureRegion(&destination,0U,0U,0U,&source,&crop);
            transition(commands,resource,D3D12_RESOURCE_STATE_COPY_SOURCE,before);
        }
        copy_readback(commands,depth,slot->readback[2].Get(),slot->guides[0]);
        copy_readback(commands,motion,slot->readback[3].Get(),slot->guides[1]);
        paired->matched=true;
        slot->busy=slot->pending=true; slot->ready=0U; state.pending=slot;
        if(++state.in_burst==burst_frames) { state.in_burst=0U; ++state.burst; }
    } catch(...) { fail("AFW cockpit capture stopped: allocation failure; rendering unchanged"); }
}
void submitted(std::uint64_t fence_value) noexcept {
    if(state.pending) {
        state.pending->ready=fence_value; state.pending->pending=false; state.pending=nullptr;
    }
    drain();
}
void drain() noexcept {
    if (!performance_diagnostics_enabled()) return;
    try { drain_impl(); } catch(...) { fail("AFW cockpit capture stopped while saving; GPU buffers retained"); }
}
void pause() noexcept {
    state.active=false; state.last.valid=false; drain();
}
bool recording_packets() noexcept {
    return packets.deadline.load(std::memory_order_acquire)!=0;
}
void world_packet(std::uintptr_t payload,std::uint32_t instance,std::uint32_t count,
                  std::uintptr_t caller,const fh6::view_history::GuideOwnership& owner,
                  std::uint32_t selection,bool instanced,bool submitted,bool stable,
                  const unsigned char* native,const unsigned char* selected) noexcept {
    const auto deadline=packets.deadline.load(std::memory_order_acquire);
    if(!deadline) return;
    const auto now=ticks();
    if(now>=deadline || !native || !selected) return;
    if(!TryAcquireSRWLockExclusive(&packets.lock)) { packets.dropped.fetch_add(1); return; }
    // Recheck after taking the lock: a capture can end or restart concurrently.
    if(packets.deadline.load()!=deadline || now<packets.start) {
        ReleaseSRWLockExclusive(&packets.lock); return;
    }
    const auto elapsed=now-packets.start;
    const auto burst=elapsed/(packets.frequency*2U);
    if(burst>=4U || elapsed%(packets.frequency*2U)>=packets.frequency/8U) {
        ReleaseSRWLockExclusive(&packets.lock); return;
    }
    WorldPacket p{}; p.owner=owner; p.qpc=now; p.payload=payload; p.caller=caller;
    p.instance=instance; p.count=count; p.selection=selection; p.thread=GetCurrentThreadId();
    p.instanced=instanced; p.submitted=submitted; p.stable=stable;
    for(unsigned j{};j<3;++j) {
        const auto* bytes=j==2?selected:native;
        const auto current=j==0;
        std::memcpy(p.matrices[j].data(),bytes+(current?0xC0:0x120),64);
        std::memcpy(p.origins[j].data(),bytes+(current?0x100:0x160),12);
    }
    double distance{};
    for(unsigned i{};i<3;++i) {
        const double d=static_cast<double>(p.matrices[0][i*4+3])+p.origins[0][i]-packets.eye_position[i];
        distance+=d*d;
    }
    if(instanced || (packets.position_valid && std::isfinite(distance) && distance<32.*32.)) {
        if(packets.count<packets.queue.size() && packets.sampled[burst]<8192U) {
            packets.queue[packets.count++]=p; ++packets.sampled[burst];
        } else packets.dropped.fetch_add(1);
    }
    ReleaseSRWLockExclusive(&packets.lock);
}
} // namespace xrfb::afw::quality_capture
