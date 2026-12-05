Texture2D<float4> SourceTexture : register(t0);
SamplerState SourceSampler : register(s0);

cbuffer RenderControl : register(b0) {
    uint4 Flags;
    float4 RotationRow0;
    float4 RotationRow1;
    float4 RotationRow2;
    float4 SourceFov;
    float4 TargetFov;
    float4 ColorControl0;
    float4 ColorControl1;
    float4 ColorControl2;
    float4 Reserved;
    float4 OutputFocus;
    float4 OutputContext;
    float4 OutputFocusPixels;
};

struct VertexOutput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VertexOutput VertexMain(uint id : SV_VertexID) {
    const float2 positions[3] = {
        float2(-1.0, -1.0),
        float2(-1.0,  3.0),
        float2( 3.0, -1.0)
    };
    VertexOutput output;
    const float2 position = positions[id];
    output.position = float4(position, 0.0, 1.0);
    output.uv = float2(
        (position.x + 1.0) * 0.5,
        1.0 - (position.y + 1.0) * 0.5
    );
    return output;
}

float3 ApplyColorGrade(float3 color) {
    const float exposure = exp2(ColorControl0.x);
    const float3 whiteBalance = max(float3(
        1.0 + 0.10 * ColorControl1.y + 0.05 * ColorControl1.z,
        1.0 - 0.10 * ColorControl1.z,
        1.0 - 0.10 * ColorControl1.y + 0.05 * ColorControl1.z
    ), 0.0);
    color *= exposure * whiteBalance;

    float luma = max(dot(color, float3(0.2126, 0.7152, 0.0722)), 0.0);
    const float shadowWeight = 1.0 - saturate(luma / 0.5);
    color += ColorControl2.x +
        ColorControl1.w * shadowWeight * shadowWeight;
    color = (color - ColorControl0.z) * ColorControl0.y +
        ColorControl0.z;

    luma = dot(color, float3(0.2126, 0.7152, 0.0722));
    const float chroma = saturate(max(color.r, max(color.g, color.b)) -
        min(color.r, min(color.g, color.b)));
    const float saturation = max(
        0.0,
        ColorControl0.w + ColorControl1.x * (1.0 - chroma)
    );
    color = luma + (color - luma) * saturation;

    color = max(color, 0.0);
    const float highlightLuma = max(
        dot(color, float3(0.2126, 0.7152, 0.0722)),
        0.0
    );
    if (highlightLuma > 0.000001 && ColorControl2.y != 0.0) {
        const float highlightWeight = smoothstep(0.20, 0.75, highlightLuma);
        const float adjustedLuma = ColorControl2.y < 0.0
            ? highlightLuma /
                (1.0 + -ColorControl2.y * highlightWeight)
            : highlightLuma + ColorControl2.y * 0.75 * highlightWeight *
                max(1.0 - highlightLuma, 0.0);
        color *= adjustedLuma / highlightLuma;
    }
    if (ColorControl2.z > 0.0) {
        const float3 denominator = color +
            ColorControl2.z * max(1.0 - color, 0.0);
        color = color * color / max(denominator, 0.000001);
    }
    if (ColorControl2.w > 0.0) {
        color = color * (1.0 + ColorControl2.w) /
            (1.0 + ColorControl2.w * color);
    }
    return saturate(color);
}

float3 DecodeSrgb(float3 color) {
    const float3 low = color / 12.92;
    const float3 high = pow((color + 0.055) / 1.055, 2.4);
    const float3 useLow = 1.0 - step(0.04045, color);
    return lerp(high, low, useLow);
}

float3 SampleSource(float2 uv) {
    float3 color;
    if (Flags.w != 0) {
        const float2 atlasSize = OutputContext.zw;
        const float2 contextSize = OutputContext.xy;
        const float2 contextPixel = clamp(uv * contextSize, 0.5, contextSize - 0.5);
        color = SourceTexture.SampleLevel(SourceSampler,
            (contextPixel + float2(0, OutputFocusPixels.z)) / atlasSize, 0).rgb;
        const float2 local = (uv - OutputFocus.xy) / max(OutputFocus.zw, 0.000001);
        if (Flags.w == 1 && all(local >= 0) && all(local <= 1)) {
            const float2 focusSize = OutputFocusPixels.xy;
            const float2 pixel = clamp(local * focusSize, 0.5, focusSize - 0.5);
            const float3 focus = SourceTexture.SampleLevel(SourceSampler, pixel / atlasSize, 0).rgb;
            const float2 edge = min(local, 1 - local) * focusSize;
            const float edgeDistance = min(edge.x, edge.y);
            const float weight = OutputFocusPixels.w > 0 ? smoothstep(0, OutputFocusPixels.w, edgeDistance) : 1;
            color = lerp(color, focus, weight);
        }
    } else {
        color = SourceTexture.Sample(SourceSampler, uv).rgb;
    }
    return Flags.z == 0 ? color : DecodeSrgb(color);
}

float2 ProjectionUv(float2 uv, out bool valid) {
    valid = true;
    if (Flags.x == 0) {
        return uv;
    }
    const float3 currentRay = float3(
        lerp(TargetFov.x, TargetFov.y, uv.x),
        lerp(TargetFov.z, TargetFov.w, uv.y),
        -1.0
    );
    const float3 renderRay = float3(
        dot(RotationRow0.xyz, currentRay),
        dot(RotationRow1.xyz, currentRay),
        dot(RotationRow2.xyz, currentRay)
    );
    if (renderRay.z >= -0.0001) {
        valid = false;
        return 0.0;
    }
    const float horizontal = -renderRay.x / renderRay.z;
    const float vertical = -renderRay.y / renderRay.z;
    uv.x = (horizontal - SourceFov.x) / (SourceFov.y - SourceFov.x);
    uv.y = (SourceFov.z - vertical) / (SourceFov.z - SourceFov.w);
    valid = all(uv >= 0.0) && all(uv <= 1.0);
    return uv;
}

float4 ProjectionPixel(VertexOutput input) {
    bool valid;
    const float2 uv = ProjectionUv(input.uv, valid);
    if (!valid) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    const float3 color = SampleSource(uv);
    return float4(ApplyColorGrade(color), 1.0);
}

float4 ProjectionPixelMain(VertexOutput input) : SV_Target {
    return ProjectionPixel(input);
}

struct MonoPixelOutput {
    float4 left : SV_Target0;
    float4 right : SV_Target1;
};

MonoPixelOutput ProjectionPixelMainMono(VertexOutput input) {
    MonoPixelOutput output;
    output.left = ProjectionPixel(input);
    output.right = output.left;
    return output;
}

// Separate HUD image: premultiplied, display encoded. Returns straight alpha.
float4 SampleHud(float2 uv) {
    const float4 hud = SourceTexture.Sample(SourceSampler, uv);
    const float3 color = DecodeSrgb(saturate(hud.rgb / max(hud.a, 1.0 / 255.0)));
    return float4(ApplyColorGrade(color), hud.a);
}

float4 HudPixelMain(VertexOutput input) : SV_Target {
    return SampleHud(input.uv);
}
