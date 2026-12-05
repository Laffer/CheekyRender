Texture2D<float> Depth : register(t0);
Texture2D<float2> Motion : register(t1);
RWTexture2D<float> SavedDepth : register(u0);
RWTexture2D<float2> SavedMotion : register(u1);
cbuffer Params : register(b0) {
    uint2 Size, DepthOrigin, MotionOrigin, MotionSize;
    float2 MotionScale, JitterCorrection;
    float InvalidMotion;
};
[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID) {
    if(any(id.xy >= Size)) return;
    SavedDepth[id.xy] = Depth.Load(int3(id.xy + DepthOrigin,0));
    uint2 p = min(uint2((float2(id.xy)+0.5)/float2(Size)*MotionSize),MotionSize-1);
    float2 raw = Motion.Load(int3(p+MotionOrigin,0));
    const float invalid = asfloat(0x7f7fffff);
    bool valid = all(isfinite(raw)) && all(abs(raw)<1e10) &&
        all(raw != InvalidMotion);
    SavedMotion[id.xy] = valid ? raw*MotionScale-JitterCorrection : float2(invalid,invalid);
}
