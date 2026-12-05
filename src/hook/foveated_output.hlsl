Texture2D<float4> Source : register(t0);
SamplerState LinearClamp : register(s0);
cbuffer Pack : register(b0) {
    float2 SourceSize;
    float2 CropOrigin;
    float2 CropSize;
    float2 TargetOrigin;
    float2 TargetSize;
};

float4 VertexMain(uint id : SV_VertexID) : SV_Position {
    const float2 vertices[3] = {float2(-1, -1), float2(-1, 3), float2(3, -1)};
    return float4(vertices[id], 0, 1);
}

float4 PixelMain(float4 position : SV_Position) : SV_Target {
    const float2 uv = (CropOrigin + (position.xy - TargetOrigin) /
                      TargetSize * CropSize) / SourceSize;
    // UNORM views preserve the encoded source colors, including native FG.
    return Source.SampleLevel(LinearClamp, uv, 0);
}
