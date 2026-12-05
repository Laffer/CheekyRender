Texture2D<float4> nativeColor : register(t0);
ByteAddressBuffer decision : register(t1);
Texture2D<float4> generatedColor : register(t2);
Texture2D<float4> centerColor : register(t3);
ByteAddressBuffer centerDecision : register(t4);
RWTexture2D<float4> outputColor : register(u0);
cbuffer Settings : register(b0) {
    uint flags, focusX, focusY, focusWidth;
    uint focusHeight, centerWidth, centerHeight, contextWidth;
    uint contextHeight, contextY, packed, padding;
};
float4 nativeAt(int2 p, uint2 size) {
    return nativeColor.Load(int3(clamp(p, int2(0, 0), int2(size) - 1), 0));
}
float4 sampleNative(float2 uv) {
    uint w, h; nativeColor.GetDimensions(w, h);
    float2 p = uv * float2(w, h) - 0.5;
    int2 base = int2(floor(p)); float2 f = frac(p);
    return lerp(lerp(nativeAt(base, uint2(w, h)), nativeAt(base + int2(1, 0), uint2(w, h)), f.x),
                lerp(nativeAt(base + int2(0, 1), uint2(w, h)), nativeAt(base + int2(1, 1), uint2(w, h)), f.x), f.y);
}
[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
    uint width, height; outputColor.GetDimensions(width, height);
    if (id.x >= width || id.y >= height) return;
    const bool generated = (flags & 4) != 0 && (decision.Load(0) & 255) == 0;
    if (!generated) {
        if (packed == 0) {
            outputColor[id.xy] = nativeColor.Load(int3(id.xy, 0));
        } else if (id.y < focusHeight && id.x < focusWidth) {
            outputColor[id.xy] = nativeColor.Load(int3(id.xy + uint2(focusX, focusY), 0));
        } else if (id.y >= contextY && id.y < contextY + contextHeight && id.x < contextWidth) {
            outputColor[id.xy] = sampleNative((float2(id.x, id.y - contextY) + 0.5) / float2(contextWidth, contextHeight));
        }
        return;
    }
    // Direct regions are already written by NGX. No atlas SRV/UAV alias.
    if ((flags & 1) == 0 && id.x < contextWidth && id.y >= contextY && id.y < contextY + contextHeight)
        outputColor[id.xy] = generatedColor.Load(int3(id.x, id.y - contextY, 0));
    if (packed != 0 && (flags & 8) != 0 && (flags & 2) == 0 && (centerDecision.Load(0) & 255) == 0 &&
        id.x < centerWidth && id.y < centerHeight)
        outputColor[id.xy] = centerColor.Load(int3(id.xy, 0));
    // Rejected center interpolation is omitted from published region metadata.
}
