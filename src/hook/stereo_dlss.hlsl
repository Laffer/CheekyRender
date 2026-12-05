Texture2D<float2> Motion : register(t0);
Texture2D<float2> PreviousStep : register(t1);
Texture2D<float> Depth : register(t2);
Texture2D<float> PreviousDepth : register(t3);
RWTexture2D<float2> StoredStep : register(u0);
RWTexture2D<float2> SameEyeMotion : register(u1);
RWTexture2D<float> StoredDepth : register(u2);
cbuffer Constants : register(b0) {
    uint2 Size; uint2 MotionBase; uint2 MotionSize;
    float2 MotionScale; float2 JitterDelta; uint Compose; uint Padding;
    float InvalidMotion; uint RawJittered; uint2 DepthBase;
    uint2 DepthSize; float2 CurrentJitter;
    row_major float4x4 ClipToPrevious;
    float4 PreviousProjection;
};
bool Valid(float2 v) {
    return all(isfinite(v)) && all(abs(v) < 1e20) && !any(v == InvalidMotion);
}
float LinearDepth(float z) {
    return abs(PreviousProjection.y / (z * PreviousProjection.z - PreviousProjection.x));
}
float3 Project(float2 uv, float z) {
    float4 clip = mul(float4(uv*float2(2,-2)+float2(-1,1),z,1),ClipToPrevious);
    if (!all(isfinite(clip)) || clip.w <= 1e-8) return float3(-10,-10,-10);
    return float3(clip.xy/clip.w*float2(0.5,-0.5)+0.5,clip.z/clip.w);
}
[numthreads(16,16,1)]
void Main(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= Size)) return;
    float2 uv = (float2(tid.xy)+0.5)/float2(Size);
    float2 raw = Motion.Load(int3(MotionBase + min(uint2(uv*MotionSize),MotionSize-1),0));
    float depth = Depth.Load(int3(DepthBase + min(uint2(uv*DepthSize),DepthSize-1),0));
    StoredDepth[tid.xy] = depth;
    float2 invalid = float2(3.402823466e+38,3.402823466e+38);
    if (!Valid(raw)) { StoredStep[tid.xy] = invalid; SameEyeMotion[tid.xy] = invalid; return; }

    // Preserve the game's motion (including object animation) and jitter flag.
    // Raster jitter is used for lookup only when absent from the source vectors.
    float2 step = raw * MotionScale;
    StoredStep[tid.xy] = step;
    if (Compose != 0) {
        float2 previousUV = uv + step + (RawJittered != 0 ? float2(0,0) : JitterDelta);
        if (any(previousUV < 0) || any(previousUV > 1)) {
            SameEyeMotion[tid.xy] = invalid; return;
        }
        float2 p = previousUV * float2(Size)-0.5;
        int2 b = int2(floor(p)); float2 t = frac(p);
        float3 cameraPrevious = Project(uv-CurrentJitter,depth);
        float expected = LinearDepth(cameraPrevious.z);
        float2 unjitteredStep = step - (RawJittered != 0 ? JitterDelta : float2(0,0));
        float cameraError = length((uv+unjitteredStep-cameraPrevious.xy-CurrentJitter)*float2(Size));

        float2 combined = 0, surfaceCombined = 0;
        float weight = 0, surfaceWeight = 0;
        float minDepth = 3.402823466e+38, maxDepth = 0;
        bool depthsValid = cameraPrevious.z >= 0 && cameraPrevious.z <= 1 &&
            isfinite(expected) && expected > 0;
        [unroll] for (int y=0; y<2; ++y) [unroll] for (int x=0; x<2; ++x) {
            int2 q = clamp(b+int2(x,y),int2(0,0),int2(Size)-1);
            float2 v = PreviousStep.Load(int3(q,0));
            float w = (x==0 ? 1-t.x : t.x)*(y==0 ? 1-t.y : t.y);
            if (!Valid(v)) continue;
            combined += v*w; weight += w;
            float z = PreviousDepth.Load(int3(q,0));
            float distance = LinearDepth(z);
            bool depthValid = isfinite(z) && z > 0 && isfinite(distance) && distance > 0;
            depthsValid = depthsValid && depthValid;
            if (depthValid) {
                minDepth = min(minDepth,distance); maxDepth = max(maxDepth,distance);
                float error = abs(distance-expected)/max(expected,1e-6);
                float match = 1-smoothstep(0.05,0.15,error);
                surfaceCombined += v*w*match; surfaceWeight += w*match;
            }
        }
        if (weight <= 1e-6) { SameEyeMotion[tid.xy] = invalid; return; }
        float2 previousStep = combined/weight;
        // Depth can refine interpolation at a clear silhouette, but never
        // invalidate finite motion. Alpha foliage, sky, moving objects and
        // uncertain depth retain ordinary motion composition. Require most of
        // the footprint to agree and blend continuously to avoid binary switches.
        if (depthsValid && surfaceWeight > 1e-6) {
            float edge = smoothstep(0.25,0.75,(maxDepth-minDepth)/max(minDepth,1e-6));
            float coverage = smoothstep(0.75,1.0,surfaceWeight/weight);
            float cameraAgreement = 1-smoothstep(0.25,1.0,cameraError);
            previousStep = lerp(previousStep,surfaceCombined/surfaceWeight,edge*coverage*cameraAgreement);
        }
        step += previousStep;
    }
    SameEyeMotion[tid.xy] = step;
}
