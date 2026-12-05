// Color is bilinear filtered; guides use the same nearest sample so depth,
// motion and invalid-motion sentinels stay paired at discontinuities.
Texture2D<float4> sourceColor : register(t0);
Texture2D<float> sourceDepth : register(t1);
Texture2D<float2> sourceMotion : register(t2);
RWTexture2D<float4> resizedColor : register(u0);
RWTexture2D<float> resizedDepth : register(u1);
RWTexture2D<float2> resizedMotion : register(u2);
cbuffer Settings : register(b0) {
    float2 cropOrigin, cropExtent, motionMultiplier;
    float invalidMotion; uint halfMotion;
};
float4 colorAt(int2 p, uint2 size) {
    return sourceColor.Load(int3(clamp(p, int2(0, 0), int2(size) - 1), 0));
}
[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
    uint w, h, sw, sh;
    resizedColor.GetDimensions(w, h);
    sourceColor.GetDimensions(sw, sh);
    if (id.x < w && id.y < h) {
        float2 p = (cropOrigin + (float2(id.xy) + 0.5) / float2(w, h) * cropExtent) * float2(sw, sh) - 0.5;
        int2 base = int2(floor(p)); float2 f = frac(p);
        resizedColor[id.xy] = lerp(lerp(colorAt(base, uint2(sw, sh)),
            colorAt(base + int2(1, 0), uint2(sw, sh)), f.x),
            lerp(colorAt(base + int2(0, 1), uint2(sw, sh)),
            colorAt(base + int2(1, 1), uint2(sw, sh)), f.x), f.y);
    }
    resizedDepth.GetDimensions(w, h);
    sourceDepth.GetDimensions(sw, sh);
    if (id.x < w && id.y < h) {
        uint2 p = min(uint2((cropOrigin + (float2(id.xy) + 0.5) / float2(w, h) * cropExtent) * float2(sw, sh)), uint2(sw, sh) - 1);
        resizedDepth[id.xy] = sourceDepth.Load(int3(p, 0));
        // Normalized UV motion is invariant under whole-image resizing.
        float2 motion = sourceMotion.Load(int3(p, 0));
        bool valid = all(isfinite(motion)) && all(abs(motion) < 1e10);
        motion *= motionMultiplier;
        if (halfMotion != 0) motion = clamp(motion, -32752.0, 32752.0);
        resizedMotion[id.xy] = valid ? motion : float2(invalidMotion, invalidMotion);
    }
}
