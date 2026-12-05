Texture2D<float4> PreviousColor : register(t0);
Texture2D<float4> CurrentColor : register(t1);
Texture2D<float2> Motion : register(t2);
Texture2D<float> Depth : register(t3);
Texture2D<float> PreviousDepth : register(t4);
RWTexture2D<float4> Output : register(u0);
RWByteAddressBuffer OutputDecision : register(u1);
SamplerState LinearClamp : register(s0);
cbuffer Params : register(b0) {
    uint2 Size; uint OutputY, Method;
    uint HistoryValid, CameraMotionIncluded; float InterpolationAlpha; uint Padding1;
    row_major float4x4 ClipToPrevious;
};

bool inImage(float2 uv) { return all(isfinite(uv)) && all(uv >= 0) && all(uv <= 1); }
float readDepth(float2 uv) {
    uint w, h; Depth.GetDimensions(w, h);
    return Depth.Load(int3(min(uint2(saturate(uv) * float2(w, h)), uint2(w, h) - 1), 0));
}
bool previousClip(float2 uv, out float3 ndc) {
    float z = readDepth(uv);
    float4 clip = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, z, 1), ClipToPrevious);
    ndc = clip.xyz / max(clip.w, 0.000001);
    return isfinite(z) && z >= 0 && z <= 1 && all(isfinite(clip)) && clip.w > 0.000001;
}
bool readMotion(float2 uv, out float2 motion) {
    uint w, h; Motion.GetDimensions(w, h);
    motion = Motion.Load(int3(min(uint2(saturate(uv) * float2(w, h)), uint2(w, h) - 1), 0));
    // Both FLT_MAX and FP16's 65504 invalid sentinel are rejected here.
    if (!all(isfinite(motion)) || any(abs(motion) > 2)) return false;
    if (CameraMotionIncluded == 0) {
        float3 ndc;
        if (!previousClip(uv, ndc)) return false;
        motion += float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) - uv;
    }
    return all(isfinite(motion)) && all(abs(motion) <= 2);
}

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    if (all(id.xy == 0)) OutputDecision.Store(0, HistoryValid != 0 ? 0 : 1);
    float2 uv = (float2(id.xy) + 0.5) / float2(Size);
    float4 current = CurrentColor.SampleLevel(LinearClamp, uv, 0);
    if (HistoryValid == 0) { Output[id.xy + uint2(0, OutputY)] = current; return; }
    float4 held = PreviousColor.SampleLevel(LinearClamp, uv, 0);
    if (Method == 0) { Output[id.xy + uint2(0, OutputY)] = held; return; }

    // Motion is current -> previous in normalized full-image UVs. Invert
    // target = currentUV + (1-alpha)*motion(currentUV) using bounded fixed-point
    // iteration. Both endpoints then refer to the same interpolated pixel.
    float2 currentUV = uv, motion = 0;
    bool valid = true;
    [unroll] for (uint i = 0; i < 4; ++i) {
        if (!inImage(currentUV) || !readMotion(currentUV, motion)) { valid = false; break; }
        currentUV = uv - (1.0 - InterpolationAlpha) * motion;
    }
    valid = valid && inImage(currentUV) && readMotion(currentUV, motion);
    float2 previousUV = currentUV + motion;
    valid = valid && all(abs((currentUV + (1.0 - InterpolationAlpha) * motion - uv) * float2(Size)) <= 2);
    float4 color = Method == 1 ? held : current;
    if (valid) {
        float4 warpedCurrent = CurrentColor.SampleLevel(LinearClamp, currentUV, 0);
        if (inImage(previousUV)) {
            float4 warpedPrevious = PreviousColor.SampleLevel(LinearClamp, previousUV, 0);
            if (Method == 1) color = warpedPrevious;
            else {
                // Reject the old endpoint where depth indicates an occlusion.
                // Device depth and the transform retain the game's convention,
                // including inverted depth. This is a heuristic, not optical flow.
                uint w, h; PreviousDepth.GetDimensions(w, h);
                float oldZ = PreviousDepth.Load(int3(min(uint2(previousUV * float2(w, h)), uint2(w, h) - 1), 0));
                float3 ndc;
                bool agrees = previousClip(currentUV, ndc) && isfinite(oldZ) &&
                    oldZ >= 0 && oldZ <= 1 && abs(oldZ - ndc.z) <= 0.02;
                color = agrees ? lerp(warpedPrevious, warpedCurrent, InterpolationAlpha) : warpedCurrent;
            }
        } else if (Method == 2) color = warpedCurrent;
    }
    Output[id.xy + uint2(0, OutputY)] = color;
}
