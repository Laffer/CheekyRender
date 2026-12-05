// Included inside dlss_nr_interop.cpp's private namespace. Main DLSS uses
// separate Streamline viewports (and therefore NGX histories) for each eye.
// See NVIDIA's ProgrammingGuideDLSS.md, sections 7 and 8.
struct StereoDlssMotionSlot {
    Microsoft::WRL::ComPtr<ID3D12Resource> step, motion, depth;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence, last_use_fence, wait_fence;
    std::uint64_t signal{}, ready{}, last_use{}, wait_value{};
    ID3D12CommandList* recorded_on{};
    StereoDlssMotionSlot* dependency{};
    std::uint32_t pending_readers{}, width{}, height{};
};
struct StereoDlssEyeHistory {
    bool valid{};
    std::uint32_t token{};
    std::uint64_t render{}, signature{};
    std::uint64_t native_generation{};
    bool native_same_eye{};
};
struct StereoDlssState {
    std::recursive_mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptors;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    std::array<StereoDlssMotionSlot, 8U> slots{};
    std::array<StereoDlssEyeHistory, 2U> eyes{};
    StereoDlssMotionSlot* previous{};
    SlConstants previous_constants{};
    std::uint32_t previous_token{}, previous_eye{}, source_viewport{}, descriptor_size{};
    std::uint64_t previous_render{}, evaluations{};
    bool previous_valid{}, waiting_logged{}, failure_logged{}, fatal{};
};
// Keep GPU resources alive through game teardown. Slot reuse and descriptor
// writes are gated by the last submission that used them, including readers.
StereoDlssState stereo_dlss;

void invalidate_stereo_dlss_history() noexcept {
    std::lock_guard lock{stereo_dlss.mutex};
    stereo_dlss.previous_valid = false;
    for (auto& eye : stereo_dlss.eyes) eye.valid = false;
    if (stereo_dlss_requested() && !stereo_dlss.waiting_logged) {
        emit("stereo DLSS waiting for exact frame-token camera identity and constants; no eye inferred from parity");
        stereo_dlss.waiting_logged = true;
    }
}

SlFloat4x4 stereo_matrix_product(const SlFloat4x4& left, const SlFloat4x4& right) noexcept {
    SlFloat4x4 result{};
    for (std::size_t row{}; row < 4U; ++row)
        for (std::size_t col{}; col < 4U; ++col)
            for (std::size_t k{}; k < 4U; ++k)
                result.values[4U * row + col] += left.values[4U * row + k] *
                    right.values[4U * k + col];
    return result;
}

bool initialize_stereo_dlss_motion(ID3D12GraphicsCommandList* commands) noexcept {
    auto& gpu = stereo_dlss;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(commands->GetDevice(IID_PPV_ARGS(&device)))) return false;
    if (gpu.pipeline) return gpu.device.Get() == device.Get();
    Microsoft::WRL::ComPtr<ID3DBlob> signature;


    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[0].NumDescriptors = 4U;
    ranges[1].NumDescriptors = 3U;
    D3D12_ROOT_PARAMETER parameters[3]{};
    for (std::size_t i{}; i < 2U; ++i) {
        parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[i].DescriptorTable = {1U, &ranges[i]};
    }
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[2].Constants.Num32BitValues = 40U;
    D3D12_ROOT_SIGNATURE_DESC root{};
    root.NumParameters = 3U;
    root.pParameters = parameters;
    if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1,
            &signature, nullptr))) return false;
    if (FAILED(device->CreateRootSignature(0U, signature->GetBufferPointer(),
            signature->GetBufferSize(), IID_PPV_ARGS(&gpu.root)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = gpu.root.Get();
    pipeline.CS = {xrfb_stereo_dlss_shader, sizeof(xrfb_stereo_dlss_shader)};
    if (FAILED(device->CreateComputePipelineState(&pipeline,
            IID_PPV_ARGS(&gpu.pipeline)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = 7U * static_cast<UINT>(gpu.slots.size());
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&gpu.descriptors)))) {
        gpu.pipeline.Reset();
        return false;
    }
    gpu.descriptor_size = device->GetDescriptorHandleIncrementSize(heap.Type);
    gpu.device = device;
    return true;
}

bool stereo_slot_available(const StereoDlssMotionSlot& slot) noexcept {
    if (slot.recorded_on || slot.pending_readers != 0U) return false;
    if (slot.fence) {
        const auto complete = slot.fence->GetCompletedValue();
        if (complete == UINT64_MAX || complete < slot.ready) return false;
    }
    if (slot.last_use_fence) {
        const auto complete = slot.last_use_fence->GetCompletedValue();
        if (complete == UINT64_MAX || complete < slot.last_use) return false;
    }
    return true;
}

bool initialize_stereo_motion_slot(StereoDlssMotionSlot& slot,
                                   std::uint32_t width, std::uint32_t height) noexcept {
    if (!slot.fence && FAILED(stereo_dlss.device->CreateFence(0U,
            D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slot.fence)))) return false;
    if (slot.step && slot.width == width && slot.height == height) return true;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width; desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1U;
    desc.SampleDesc.Count = 1U;
    desc.Format = DXGI_FORMAT_R32G32_FLOAT;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D12Resource> step, motion, depth;
    if (FAILED(stereo_dlss.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&step))) ||
        FAILED(stereo_dlss.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&motion)))) return false;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(stereo_dlss.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth)))) return false;
    slot.step = std::move(step); slot.motion = std::move(motion); slot.depth = std::move(depth);
    slot.width = width; slot.height = height;
    return true;
}

bool evaluate_stereo_dlss(ID3D12GraphicsCommandList* commands, const void* frame,
                         const AfwFrameContract& contract,
                         SlFoveatedDlssEvaluation& foveated,
                         std::uint32_t& result) noexcept {
    auto& gpu = stereo_dlss;
    std::lock_guard lock{gpu.mutex};
    const auto fail = [&](const char* reason) noexcept {
        gpu.previous_valid = false;
        for (auto& eye : gpu.eyes) eye.valid = false;
        if (!gpu.failure_logged) emit("stereo DLSS fallback: %s", reason);
        gpu.failure_logged = true;
        return false;
    };
    const auto options_function = real_sl_dlss_set_options.load(std::memory_order_acquire);
    const auto constants_function = real_sl_set_constants.load(std::memory_order_acquire);
    const auto tags_function = real_sl_set_tag_for_frame.load(std::memory_order_acquire);
    const auto evaluate = real_sl_evaluate_feature.load(std::memory_order_acquire);
    if (!commands || !frame || !options_function || !constants_function ||
        !tags_function || !evaluate || gpu.fatal) return fail("missing API or command list");
    const auto camera = token_camera_identity(frame);
    const auto token = frame_identity(frame);
    if (!camera.present || !token.valid) return fail("missing exact camera token");
    const auto eye = camera.view == static_cast<std::uint32_t>(FrameEye::right) ? 1U : 0U;
    const auto& original = contract.constants;
    if (original.motion_vectors_3d != 0 || original.camera_motion_included != 1 ||
        !std::isfinite(original.motion_vector_scale.x) ||
        !std::isfinite(original.motion_vector_scale.y))
        return fail("requires finite 2D motion including camera movement");
    SlDlssOptions options{};
    AcquireSRWLockShared(&sl_dlss_options_lock);
    const auto has_options = has_captured_dlss_options;
    if (has_options) options = captured_dlss_options;
    ReleaseSRWLockShared(&sl_dlss_options_lock);
    if (!has_options) return fail("missing captured DLSS options");
    options.next = nullptr;
    const auto settings = foveated_dlss_settings();
    override_dlss_preset(options, settings.enabled ? settings.preset : requested_dlss_sr_preset());
    const auto extent = [](const SlCachedTag& tag) noexcept {
        auto e = tag.tag.extent;
        auto* resource = static_cast<ID3D12Resource*>(tag.resource.native);
        if (resource) {
            const auto desc = resource->GetDesc();
            if (!e.width) e.width = static_cast<std::uint32_t>(desc.Width);
            if (!e.height) e.height = desc.Height;
        }
        return e;
    };
    const auto color_extent = extent(contract.tags[sl_tag_scaling_input]);
    const auto motion_extent = extent(contract.tags[sl_tag_motion_vectors]);
    const auto depth_extent = extent(contract.tags[sl_tag_depth]);
    const auto output_extent = extent(contract.tags[sl_tag_scaling_output]);
    auto* motion = static_cast<ID3D12Resource*>(contract.tags[sl_tag_motion_vectors].resource.native);
    auto* depth = static_cast<ID3D12Resource*>(contract.tags[sl_tag_depth].resource.native);
    if (!depth || !depth_extent.width || !depth_extent.height ||
        contract.tags[sl_tag_depth].resource.state == 0xFFFFFFFFU ||
        !motion || !color_extent.width || !color_extent.height ||
        !motion_extent.width || !motion_extent.height || !output_extent.width ||
        !output_extent.height || contract.tags[sl_tag_motion_vectors].resource.state == 0xFFFFFFFFU)
        return fail("invalid motion resource or extent");
    afw::pipeline_capture::configure(camera.render_id,output_extent.width,output_extent.height);
    afw::pipeline_capture::bytes(camera.render_id,"streamline-native-constants",&original,sizeof(original));
    const auto motion_desc = motion->GetDesc();
    const auto depth_desc = depth->GetDesc();
    if (depth_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        depth_desc.SampleDesc.Count != 1U || depth_desc.DepthOrArraySize != 1U ||
        (depth_desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0U ||
        static_cast<std::uint64_t>(depth_extent.left) + depth_extent.width > depth_desc.Width ||
        static_cast<std::uint64_t>(depth_extent.top) + depth_extent.height > depth_desc.Height)
        return fail("unsupported depth texture");
    if (motion_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        motion_desc.SampleDesc.Count != 1U || motion_desc.DepthOrArraySize != 1U ||
        (motion_desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0U ||
        static_cast<std::uint64_t>(motion_extent.left) + motion_extent.width > motion_desc.Width ||
        static_cast<std::uint64_t>(motion_extent.top) + motion_extent.height > motion_desc.Height)
        return fail("unsupported motion texture");
    if (!initialize_stereo_dlss_motion(commands)) return fail("motion pipeline initialization");
    if (gpu.previous && gpu.previous->recorded_on) return fail("previous temporal evaluation not submitted");
    StereoDlssMotionSlot* slot{};
    std::size_t slot_index{};
    for (std::size_t index{}; index < gpu.slots.size(); ++index) {
        auto& candidate = gpu.slots[index];
        if (&candidate != gpu.previous && stereo_slot_available(candidate)) {
            slot = &candidate; slot_index = index; break;
        }
    }
    if (!slot || !initialize_stereo_motion_slot(*slot, color_extent.width, color_extent.height))
        return fail("motion slots still in use or allocation failed");
    options.output_width = foveated.active ? foveated.gpu.output_rect_width : output_extent.width;
    options.output_height = foveated.active ? foveated.gpu.output_rect_height : output_extent.height;
    const std::array<std::uint32_t, 8U> shape{
        color_extent.width, color_extent.height, options.output_width, options.output_height,
        foveated.active ? foveated.gpu.input_base_x : 0U,
        foveated.active ? foveated.gpu.input_base_y : 0U,
        foveated.active ? foveated.gpu.input_width : color_extent.width,
        foveated.active ? foveated.gpu.input_height : color_extent.height};
    // Only changes to the reconstruction configuration invalidate history.
    // Exposure/sharpness are per-frame inputs; object padding and pointers
    // are not settings and must not participate in the history signature.
    const std::array<std::uint32_t, 11U> history_options{
        options.mode, options.dlaa_preset, options.quality_preset,
        options.balanced_preset, options.performance_preset,
        options.ultra_performance_preset, options.ultra_quality_preset,
        static_cast<std::uint32_t>(options.color_buffers_hdr),
        static_cast<std::uint32_t>(options.use_auto_exposure),
        static_cast<std::uint32_t>(options.alpha_upscaling_enabled),
        static_cast<std::uint32_t>(foveated.active && settings.fix_motion_blur)};
    const auto signature = fnv1a64(shape.data(), sizeof(shape)) ^
        fnv1a64(history_options.data(), sizeof(history_options));
    auto& history = gpu.eyes[eye];
    const auto native_same_eye = contract.ownership.interval == fh6::view_history::MotionInterval::same_eye;
    const auto consecutive = gpu.previous_valid && gpu.previous && gpu.previous->ready != 0U &&
        gpu.previous->recorded_on == nullptr && gpu.previous_eye != eye &&
        token.index == gpu.previous_token + 1U && camera.render_id == gpu.previous_render + 1U &&
        gpu.source_viewport == contract.viewport && gpu.previous->width == color_extent.width &&
        gpu.previous->height == color_extent.height;
    // Continuous FOV/projection changes are already represented by the
    // motion vectors and clip-to-previous transforms composed below. Resetting
    // on any matrix change prevents DLSS from accumulating detail while the
    // game's driving FOV changes. Keep explicit camera cuts and continuity
    // or configuration failures as reset conditions.
    const auto reset_reasons = (original.reset != 0 || contract.ownership.reset ? 1U : 0U) |
        (!native_same_eye && !consecutive ? 2U : 0U) | (!history.valid ? 4U : 0U) |
        (token.index != history.token + 2U || camera.render_id != history.render + 2U ? 8U : 0U) |
        (signature != history.signature ? 16U : 0U) |
        (history.native_generation != contract.ownership.generation ||
         history.native_same_eye != native_same_eye ? 32U : 0U);
    const auto reset = reset_reasons != 0U;
    // Native same-eye guides already span the eye's history. Sampling the
    // opposite eye again would double the interval and cross its occlusions.
    auto* previous = !reset && !native_same_eye ? gpu.previous : nullptr;
    const auto clip_to_same_eye = previous ? stereo_matrix_product(original.clip_to_prev_clip,
        gpu.previous_constants.clip_to_prev_clip) : SlFloat4x4{};
    auto cpu = gpu.descriptors->GetCPUDescriptorHandleForHeapStart();
    const auto offset = slot_index * 7U * gpu.descriptor_size;
    cpu.ptr += offset;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = motion_desc.Format == DXGI_FORMAT_R16G16_TYPELESS ? DXGI_FORMAT_R16G16_FLOAT
        : motion_desc.Format == DXGI_FORMAT_R32G32_TYPELESS ? DXGI_FORMAT_R32G32_FLOAT : motion_desc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1U;
    gpu.device->CreateShaderResourceView(motion, &srv, cpu);
    cpu.ptr += gpu.descriptor_size;
    if (previous) srv.Format = DXGI_FORMAT_R32G32_FLOAT;
    gpu.device->CreateShaderResourceView(previous ? previous->step.Get() : motion, &srv, cpu);
    cpu.ptr += gpu.descriptor_size;
    for (auto* resource : {depth, previous ? previous->depth.Get() : depth}) {
        srv.Format = dlss_depth_srv_format(resource->GetDesc().Format);
        gpu.device->CreateShaderResourceView(resource, &srv, cpu);
        cpu.ptr += gpu.descriptor_size;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (auto* resource : {slot->step.Get(), slot->motion.Get(), slot->depth.Get()}) {
        uav.Format = resource->GetDesc().Format;
        gpu.device->CreateUnorderedAccessView(resource, nullptr, &uav, cpu);
        cpu.ptr += gpu.descriptor_size;
        transition_resource(commands, resource, D3D12_RESOURCE_STATE_COMMON,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    const auto source_state = static_cast<D3D12_RESOURCE_STATES>(
        contract.tags[sl_tag_motion_vectors].resource.state);
    transition_resource(commands, motion, source_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const auto depth_state = static_cast<D3D12_RESOURCE_STATES>(contract.tags[sl_tag_depth].resource.state);
    transition_resource(commands, depth, depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (previous) transition_resource(commands, previous->step.Get(), D3D12_RESOURCE_STATE_COMMON,
                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (previous) transition_resource(commands, previous->depth.Get(), D3D12_RESOURCE_STATE_COMMON,
                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    struct MotionConstants {
        std::uint32_t size[2], base[2], motion_size[2];
        float scale[2], jitter[2];
        std::uint32_t compose, padding;
        float invalid;
        std::uint32_t raw_jittered, depth_base[2], depth_size[2];
        float current_jitter[2];
        SlFloat4x4 clip_to_previous;
        float previous_projection[4];
    } constants{{color_extent.width, color_extent.height},
        {motion_extent.left, motion_extent.top}, {motion_extent.width, motion_extent.height},
        {original.motion_vector_scale.x, original.motion_vector_scale.y},
        {consecutive
            ? (gpu.previous_constants.jitter_offset.x - original.jitter_offset.x) / color_extent.width : 0.0F,
         consecutive
            ? (gpu.previous_constants.jitter_offset.y - original.jitter_offset.y) / color_extent.height : 0.0F},
        previous ? 1U : 0U, 0U, original.motion_vectors_invalid_value,
        static_cast<std::uint32_t>(original.motion_vectors_jittered),
        {depth_extent.left, depth_extent.top}, {depth_extent.width, depth_extent.height},
        {original.jitter_offset.x / color_extent.width, original.jitter_offset.y / color_extent.height},
        original.clip_to_prev_clip,
        {gpu.previous_constants.camera_view_to_clip.values[10],
         gpu.previous_constants.camera_view_to_clip.values[14],
         gpu.previous_constants.camera_view_to_clip.values[11], 0.0F}};
    static_assert(sizeof(MotionConstants) == 40U * sizeof(float));
    ID3D12DescriptorHeap* heaps[]{gpu.descriptors.Get()};
    commands->SetDescriptorHeaps(1U, heaps);
    commands->SetComputeRootSignature(gpu.root.Get());
    commands->SetPipelineState(gpu.pipeline.Get());
    auto handle = gpu.descriptors->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += offset;
    commands->SetComputeRootDescriptorTable(0U, handle);
    handle.ptr += 4U * gpu.descriptor_size;
    commands->SetComputeRootDescriptorTable(1U, handle);
    afw::pipeline_capture::bytes(camera.render_id,"motion-processing-constants",&constants,sizeof(constants));
    commands->SetComputeRoot32BitConstants(2U, 40U, &constants, 0U);
    commands->Dispatch((color_extent.width + 15U) / 16U, (color_extent.height + 15U) / 16U, 1U);
    for (auto* resource : {slot->step.Get(), slot->motion.Get(), slot->depth.Get()}) {
        insert_uav_barrier(commands, resource);
        transition_resource(commands, resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_COMMON);
    }
    afw::pipeline_capture::texture(commands,camera.render_id,"motion-processed-step",slot->step.Get(),D3D12_RESOURCE_STATE_COMMON);
    afw::pipeline_capture::texture(commands,camera.render_id,"motion-processed-dlss-input",slot->motion.Get(),D3D12_RESOURCE_STATE_COMMON);
    afw::pipeline_capture::texture(commands,camera.render_id,"depth-processed-history",slot->depth.Get(),D3D12_RESOURCE_STATE_COMMON);
    transition_resource(commands, motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, source_state);
    transition_resource(commands, depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depth_state);
    if (previous) transition_resource(commands, previous->step.Get(),
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (previous) transition_resource(commands, previous->depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COMMON);
    slot->recorded_on = commands;
    slot->ready = 0U;
    slot->dependency = previous;
    // Serialize private NGX history even on reset frames and queue changes.
    slot->wait_fence = gpu.previous ? gpu.previous->fence : nullptr;
    slot->wait_value = gpu.previous ? gpu.previous->ready : 0U;
    if (previous) ++previous->pending_readers;

    auto viewport = contract.viewport_handle;
    viewport.next = nullptr;
    viewport.value = 0xCFD20000U + eye;
    auto dl_constants = original;
    dl_constants.next = nullptr;
    dl_constants.reset = reset ? 1 : 0;
    dl_constants.motion_vector_scale = {
        static_cast<float>(color_extent.width) / shape[6],
        static_cast<float>(color_extent.height) / shape[7]};
    dl_constants.motion_vectors_invalid_value = 3.402823466e+38F;
    // Composed vectors retain the source jitter convention; each private eye
    // viewport supplies its own previous jitter through Streamline history.
    if (native_same_eye && !reset) {
        dl_constants.clip_to_prev_clip = original.clip_to_prev_clip;
        dl_constants.prev_clip_to_clip = original.prev_clip_to_clip;
    } else if (previous) {
        dl_constants.clip_to_prev_clip = clip_to_same_eye;
        dl_constants.prev_clip_to_clip = stereo_matrix_product(gpu.previous_constants.prev_clip_to_clip,
            original.prev_clip_to_clip);
    } else {
        dl_constants.clip_to_prev_clip = {};
        dl_constants.prev_clip_to_clip = {};
        for (std::size_t i{}; i < 4U; ++i) {
            dl_constants.clip_to_prev_clip.values[i * 5U] = 1.0F;
            dl_constants.prev_clip_to_clip.values[i * 5U] = 1.0F;
        }
    }
    if (foveated.active && settings.peripheral_dlaa) {
        auto peripheral_constants = dl_constants;
        peripheral_constants.motion_vector_scale = {1.0F, 1.0F};
        dispatch_peripheral_dlaa(commands, frame, foveated, peripheral_constants,
            settings.peripheral_dlaa_scale, slot->motion.Get(), reset);
    } else {
        invalidate_peripheral_dlaa_history();
    }
    if (foveated.active) {
        // DLSS's center viewport is a crop, not a full-frustum image. Convert
        // both ends of the temporal matrices to this viewport's clip space.
        // The configuration signature resets when the same-eye crop changes.
        SlFloat4x4 to_crop{}, from_crop{};
        for (std::size_t i{}; i < 4U; ++i) {
            to_crop.values[i * 5U] = from_crop.values[i * 5U] = 1.0F;
        }
        const float sx = static_cast<float>(color_extent.width) / shape[6];
        const float sy = static_cast<float>(color_extent.height) / shape[7];
        const float tx = sx - 2.0F * shape[4] / shape[6] - 1.0F;
        const float ty = 1.0F - sy + 2.0F * shape[5] / shape[7];
        to_crop.values[0] = sx; to_crop.values[5] = sy;
        to_crop.values[12] = tx; to_crop.values[13] = ty;
        from_crop.values[0] = 1.0F / sx; from_crop.values[5] = 1.0F / sy;
        from_crop.values[12] = -tx / sx; from_crop.values[13] = -ty / sy;
        dl_constants.camera_view_to_clip = stereo_matrix_product(original.camera_view_to_clip, to_crop);
        dl_constants.clip_to_camera_view = stereo_matrix_product(from_crop, original.clip_to_camera_view);
        dl_constants.clip_to_prev_clip = stereo_matrix_product(stereo_matrix_product(from_crop,
            dl_constants.clip_to_prev_clip), to_crop);
        dl_constants.prev_clip_to_clip = stereo_matrix_product(stereo_matrix_product(from_crop,
            dl_constants.prev_clip_to_clip), to_crop);
        dl_constants.camera_aspect_ratio = static_cast<float>(shape[6]) / shape[7];
        dl_constants.camera_fov = 2.0F * std::atan(1.0F / std::abs(dl_constants.camera_view_to_clip.values[5]));
    }
    auto resources = contract.tags;
    if (foveated.active) {
        for (std::size_t i{}; i < foveated.tags.size(); ++i) {
            const auto type = foveated.tags[i].type;
            resources[type].resource = *foveated.tags[i].resource;
            resources[type].tag = foveated.tags[i];
        }
    }
    auto& mvec = resources[sl_tag_motion_vectors];
    mvec.resource.native = slot->motion.Get();
    mvec.resource.memory = mvec.resource.view = nullptr;
    mvec.resource.state = D3D12_RESOURCE_STATE_COMMON;
    mvec.resource.width = color_extent.width; mvec.resource.height = color_extent.height;
    mvec.resource.native_format = DXGI_FORMAT_R32G32_FLOAT;
    mvec.resource.mip_levels = mvec.resource.array_layers = 1U;
    mvec.tag.extent = {shape[5], shape[4], shape[6], shape[7]};
    if (foveated.active && settings.fix_motion_blur) {
        auto* packed = prepare_dlss_motion_crop(commands, slot->motion.Get(),
            shape[4], shape[5], shape[6], shape[7], D3D12_RESOURCE_STATE_COMMON);
        if (!packed) return fail("motion blur fix copy unavailable");
        mvec.resource.native = packed;
        mvec.resource.width = shape[6]; mvec.resource.height = shape[7];
        mvec.resource.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        mvec.tag.extent.left = mvec.tag.extent.top = 0U;
    }
    std::array<SlResourceTag, sl_tag_capacity> tags{};
    std::uint32_t tag_count{};
    for (auto& resource : resources) {
        if (!resource.present) continue;
        resource.resource.next = nullptr;
        resource.tag.next = nullptr;
        resource.tag.resource = &resource.resource;
        tags[tag_count++] = resource.tag;
    }
    struct EvaluationScope {
        EvaluationScope() noexcept { stereo_dlss_evaluating = true; }
        ~EvaluationScope() { stereo_dlss_evaluating = false; }
    } scope;
    result = options_function(&viewport, &options);
    const char* stage = "options";
    if (result == 0U) {
        stage = "constants";
#if XRFB_NATIVE_HISTORY_TRACE
        if (fh6::native_trace::recording())
            fh6::native_trace::constants(native_camera_frame(frame), viewport.value,
                dl_constants.clip_to_prev_clip.values, static_cast<unsigned char>(dl_constants.reset),
                &dl_constants.jitter_offset.x, static_cast<unsigned char>(dl_constants.motion_vectors_jittered));
#endif
        result = constants_function(&dl_constants, frame, &viewport);
    }
    if (result == 0U) {
        stage = "tags";
#if XRFB_NATIVE_HISTORY_TRACE
        native_trace_tags(frame, true, &viewport, tags.data(), tag_count, commands);
#endif
        result = tags_function(frame, &viewport, tags.data(), tag_count, commands);
    }
    if (result != 0U) {
        if (!gpu.failure_logged)
            emit_essential("stereo DLSS setup failed eye=%u viewport=%u token=%u stage=%s result=0x%08X",
                 eye, viewport.value, token.index, stage, result);
        return fail("isolated viewport options/constants/tags rejected");
    }
    const void* inputs[]{&viewport};
#if XRFB_NATIVE_HISTORY_TRACE
    if (fh6::native_trace::recording())
        fh6::native_trace::evaluation(native_camera_frame(frame), viewport.value, 0U, commands);
#endif
    afw::pipeline_capture::bytes(camera.render_id,"streamline-selected-dlss-constants",&dl_constants,sizeof(dl_constants));
    afw::pipeline_capture::bytes(camera.render_id,"streamline-selected-dlss-options",&options,sizeof(options));
    const auto capture_tag=[&](unsigned type,const char* label) {
        const auto& tag=resources[type];if(!tag.present || tag.resource.state==0xFFFFFFFFU)return;
        auto* resource=static_cast<ID3D12Resource*>(tag.resource.native);if(!resource)return;
        const auto desc=resource->GetDesc();const auto& e=tag.tag.extent;
        const D3D12_BOX box{e.left,e.top,0,e.left+(e.width?e.width:static_cast<UINT>(desc.Width)),e.top+(e.height?e.height:desc.Height),1};
        afw::pipeline_capture::texture(commands,camera.render_id,label,resource,static_cast<D3D12_RESOURCE_STATES>(tag.resource.state),box);
    };
    capture_tag(sl_tag_scaling_input,"dlss-actual-color-input");
    capture_tag(sl_tag_depth,"dlss-actual-depth-input");
    capture_tag(sl_tag_motion_vectors,"dlss-actual-motion-input");
    result = evaluate(0U, frame, inputs, 1U, commands);
    if(result==0U)capture_tag(sl_tag_scaling_output,"dlss-output");
    // Streamline manages tagged-resource transitions and restores its supplied
    // state (COMMON), so the next owner can access these private textures.
    history = {result == 0U, token.index, camera.render_id, signature,
               contract.ownership.generation, native_same_eye};
    gpu.previous = slot;
    gpu.previous_valid = result == 0U && original.reset == 0;
    gpu.previous_constants = original;
    gpu.previous_token = token.index; gpu.previous_eye = eye;
    gpu.previous_render = camera.render_id; gpu.source_viewport = contract.viewport;
    gpu.waiting_logged = false;
    if (result == 0U) gpu.failure_logged = false;
    const auto count = ++gpu.evaluations;
    if (count <= 8U || count % 240U == 0U || result != 0U) {
        emit("stereo DLSS eye=%s viewport=%u token=%u render=%llu cameraSequence=%llu reset=%u composedMotion=%u nativeSameEye=%u resetReasons=0x%02X result=0x%08X",
            eye == 0U ? "left" : "right", viewport.value, token.index,
            static_cast<unsigned long long>(camera.render_id),
            static_cast<unsigned long long>(camera.camera_sequence), reset ? 1U : 0U,
            previous ? 1U : 0U, native_same_eye ? 1U : 0U, reset_reasons, result);
    }
    // The private evaluation was attempted, even if it failed. Propagate its
    // result without a second, full-size evaluation on the game viewport.
    // Failed histories remain invalid and reset on their next evaluation.
    return true;
}

bool stereo_submission_contains(const StereoDlssMotionSlot& slot, UINT count,
                                 ID3D12CommandList* const* commands) noexcept {
    if (!slot.recorded_on) return false;
    for (UINT i{}; i < count; ++i) if (slot.recorded_on == commands[i]) return true;
    return false;
}

void prepare_stereo_dlss_submission(ID3D12CommandQueue* queue, UINT count,
                                   ID3D12CommandList* const* commands) noexcept {
    std::lock_guard lock{stereo_dlss.mutex};
    if (!queue || !commands) return;
    for (auto& slot : stereo_dlss.slots) {
        if (stereo_submission_contains(slot, count, commands) && slot.wait_fence &&
            FAILED(queue->Wait(slot.wait_fence.Get(), slot.wait_value))) {
            stereo_dlss.fatal = true;
            emit_essential("stereo DLSS motion dependency wait failed");
        }
    }
}

void notify_stereo_dlss_submission(ID3D12CommandQueue* queue, UINT count,
                                  ID3D12CommandList* const* commands) noexcept {
    std::lock_guard lock{stereo_dlss.mutex};
    if (!queue || !commands) return;
    for (auto& slot : stereo_dlss.slots) {
        if (!stereo_submission_contains(slot, count, commands)) continue;
        const auto signal = ++slot.signal;
        if (FAILED(queue->Signal(slot.fence.Get(), signal))) {
            stereo_dlss.fatal = true;
            emit_essential("stereo DLSS motion retirement signal failed");
            return;
        }
        slot.ready = signal;
        slot.recorded_on = nullptr;
        slot.last_use_fence = slot.fence;
        slot.last_use = signal;
        if (slot.dependency) {
            slot.dependency->last_use_fence = slot.fence;
            slot.dependency->last_use = signal;
            --slot.dependency->pending_readers;
            slot.dependency = nullptr;
        }
        slot.wait_fence.Reset();
    }
}
