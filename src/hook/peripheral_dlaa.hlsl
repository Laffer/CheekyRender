
Texture2D<float4> Color : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float2> Motion : register(t2);
RWTexture2D<float4> WorkingColor : register(u0);
RWTexture2D<float> WorkingDepth : register(u1);
RWTexture2D<float2> WorkingMotion : register(u2);
cbuffer Constants : register(b0) {
    uint2 Size; uint2 ColorBase; uint2 ColorSize;
    uint2 DepthBase; uint2 DepthSize; uint2 MotionBase; uint2 MotionSize;
    float2 MotionScale; float InvalidMotion; uint Padding;
};
float4 LoadColor(int2 p) { return Color.Load(int3(ColorBase+clamp(p,int2(0,0),int2(ColorSize)-1),0)); }
[numthreads(16,16,1)]
void Main(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy>=Size)) return;
    float2 uv=(float2(tid.xy)+0.5)/float2(Size);
    float2 cp=uv*float2(ColorSize)-0.5;
    int2 b=int2(floor(cp)); float2 f=frac(cp);
    WorkingColor[tid.xy]=lerp(lerp(LoadColor(b),LoadColor(b+int2(1,0)),f.x),
        lerp(LoadColor(b+int2(0,1)),LoadColor(b+int2(1,1)),f.x),f.y);
    WorkingDepth[tid.xy]=Depth.Load(int3(DepthBase+min(uint2(uv*DepthSize),DepthSize-1),0));
    float2 raw=Motion.Load(int3(MotionBase+min(uint2(uv*MotionSize),MotionSize-1),0));
    float2 step=raw*MotionScale;
    float2 previousUV=uv+step;
    bool valid=all(isfinite(raw)) && all(abs(raw)<1e20) && !any(raw==InvalidMotion)
        && all(previousUV>=0) && all(previousUV<=1);
    WorkingMotion[tid.xy]=valid ? step*float2(Size) : float2(3.402823466e+38,3.402823466e+38);
}
