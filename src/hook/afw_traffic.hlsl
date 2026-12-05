// This guide maps the N-1 native image to the current missing eye. Its own
// N-1 -> N-3 motion identifies rigid movement; it is never divided by two.
// Models map historical clip rays directly to reference/target camera clips.
struct Model { row_major float4x4 past; row_major float4x4 present; };
cbuffer Constants : register(b0) {
    row_major float4x4 oldClipToWorld;
    row_major float4x4 staticClipToReference;
    row_major float4x4 targetWorldToClip;
    float4 sizes; // old depth dimensions, reference depth dimensions
    float4 motion; // normalized scale XY, packed depth tolerance, has packed
    float4 outputSize; // AFW color dimensions and reciprocals
    uint count; float historicalDepthVisibilityTolerance; uint2 searchSize;
    float4 motionThresholds; // detection px, model-match px, ambiguity output px, reserved
    float4 depthThresholds; // ambiguity relative, ambiguity absolute floor, reserved
};
cbuffer Dispatch : register(b1) { uint rowOffset; uint modelOffset; };
StructuredBuffer<Model> models : register(t4);
Texture2D<float> oldDepth : register(t0);
Texture2D<float2> oldMotion : register(t1);
Texture2D<float> referenceDepth : register(t2);
Texture2D<float4> packedMotion : register(t3);
Texture2D<uint> candidateImage : register(t5);
RWTexture2D<float4> guide : register(u0);
RWTexture2D<uint> candidateOutput : register(u1);
groupshared float4 tileCorrespondence[64]; // min.xy, max.zw
groupshared float2 tileDepth[64]; // min, max
groupshared uint tileModels[2];

float2 uv(float3 ndc) { return ndc.xy * float2(.5, -.5) + .5; }
bool project(float4 clip, out float3 ndc) {
    ndc = clip.xyz / clip.w;
    return clip.w > 1e-5 && all(isfinite(ndc)) && ndc.z > 0 && ndc.z <= 1;
}
bool visible(float3 ndc) {
    float2 coord = uv(ndc);
    if (any(coord <= 0) || any(coord >= 1)) return false;
    int2 pixel = int2(coord * sizes.zw);
    // Reject depth discontinuities and occluded/deformed correspondences.
    float z = referenceDepth.Load(int3(pixel, 0));
    float tolerance = max(2e-6, abs(ndc.z) * historicalDepthVisibilityTolerance);
    return abs(z - ndc.z) <= tolerance;
}
bool surface(float2 coord, out float4 clip, out float depth,
             out float2 correspondence, out float packedDelta) {
    clip = 0; correspondence = 0; packedDelta = 0;
    depth = oldDepth.Load(int3(min(uint2(coord * sizes.xy), uint2(sizes.xy)-1), 0));
    if (!(depth > 0 && depth <= 1)) return false;
    clip = float4(coord * float2(2,-2) + float2(-1,1), depth, 1);
    uint mw, mh; oldMotion.GetDimensions(mw, mh);
    float2 observed = oldMotion.Load(int3(min(uint2(coord * float2(mw,mh)), uint2(mw-1,mh-1)), 0)) * motion.xy;
    if (!all(isfinite(observed)) || any(abs(observed) > 1)) return false;
    correspondence = coord + observed;
    if (any(correspondence <= 0) || any(correspondence >= 1)) return false;
    float3 stationary;
    if (!project(mul(clip, staticClipToReference), stationary)) return false;
    // A stationary pixel must never inherit somebody else's vehicle motion.
    if (length((uv(stationary) - correspondence) * sizes.xy) < motionThresholds.x) return false;
    if (motion.w != 0) {
        uint pw, ph; packedMotion.GetDimensions(pw, ph);
        float z = packedMotion.Load(int3(min(uint2(coord * float2(pw,ph)), uint2(pw-1,ph-1)),0)).z;
        if (!(z > 0 && z < 1)) return false; // clipped native depth velocity
        packedDelta = (z - .5004887581) / 32;
    }
    return true;
}
bool candidate(uint index, float4 clip, float depth, float2 correspondence,
               float packedDelta, out float3 target) {
    target = 0;
    Model model = models[index];
    float3 past;
    if (!project(mul(clip, model.past), past)) return false;
    if (length((uv(past) - correspondence) * sizes.xy) > motionThresholds.y) return false;
    if (motion.w != 0 && abs(depth - past.z - packedDelta) > motion.z) return false;
    if (!visible(past)) return false;
    if (!project(mul(clip, model.present), target)) return false;
    return all(abs(target.xy) <= 1);
}
bool conflicts(float3 a, float3 b) {
    return length((a.xy - b.xy) * outputSize.xy * .5) > motionThresholds.z ||
        abs(a.z - b.z) > max(depthThresholds.y, abs(b.z) * depthThresholds.x);
}
uint modelCount() {
    uint elements, stride; models.GetDimensions(elements, stride);
    return min(count, elements);
}
bool overlapsTile(uint index, float2 low, float2 high, float2 depthRange, float4 observed) {
    float4 bounds = float4(1e30, 1e30, -1e30, -1e30);
    row_major float4x4 transform = models[index].past;
    // A linear-fractional projection with positive W reaches its extrema at
    // these box corners. Bounds include every eligible texel, not sparse
    // samples or an assumed vehicle size. Unbounded cases retain the model.
    [unroll] for (uint corner=0; corner<8; ++corner) {
        float2 coord = float2((corner & 1) != 0 ? high.x : low.x,
                             (corner & 2) != 0 ? high.y : low.y);
        float z = (corner & 4) != 0 ? depthRange.y : depthRange.x;
        float4 projected = mul(float4(coord * float2(2,-2) + float2(-1,1), z, 1), transform);
        if (!all(isfinite(projected)) || projected.w <= 1e-5) return true;
        float2 previous = uv(projected.xyz / projected.w);
        bounds.xy = min(bounds.xy, previous); bounds.zw = max(bounds.zw, previous);
    }
    float2 margin = motionThresholds.y / sizes.xy;
    return all(bounds.zw + margin >= observed.xy) && all(bounds.xy - margin <= observed.zw);
}
[numthreads(8,8,1)]
void Search(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID) {
    id.y += rowOffset;
    uint lane = local.y * 8 + local.x;
    bool inside = all(id.xy < searchSize);
    uint inherited = inside && modelOffset != 0 ? candidateOutput[id.xy] : 0;
    if (inside && modelOffset == 0) candidateOutput[id.xy] = 0;
    float2 coord = (float2(id.xy) + .5) / searchSize;
    float4 clip = 0; float depth = 0, packedDelta = 0; float2 correspondence = 0;
    bool eligible = false;
    if (inside && inherited != 0xffffffff)
        eligible = surface(coord, clip, depth, correspondence, packedDelta);
    tileCorrespondence[lane] = eligible ? float4(correspondence, correspondence) : float4(1,1,0,0);
    tileDepth[lane] = eligible ? float2(depth, depth) : float2(1,0);
    if (lane == 0) { tileModels[0] = 0; tileModels[1] = 0; }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint stride=32; stride>0; stride>>=1) {
        if (lane < stride) {
            float4 a = tileCorrespondence[lane], b = tileCorrespondence[lane+stride];
            tileCorrespondence[lane] = float4(min(a.xy,b.xy), max(a.zw,b.zw));
            float2 da = tileDepth[lane], db = tileDepth[lane+stride];
            tileDepth[lane] = float2(min(da.x,db.x), max(da.y,db.y));
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (tileDepth[0].y == 0) return; // Uniform group exit after all barriers.
    uint available = modelCount();
    uint index = modelOffset + lane;
    float2 low = (float2(id.xy - local.xy) + .5) / searchSize;
    float2 high = (float2(min(id.xy - local.xy + 7, searchSize-1)) + .5) / searchSize;
    if (index < available && overlapsTile(index, low, high, tileDepth[0], tileCorrespondence[0]))
        InterlockedOr(tileModels[lane >> 5], 1u << (lane & 31));
    GroupMemoryBarrierWithGroupSync();
    if (!eligible) return;
    bool found = false;
    float3 selected = 0;
    uint selectedIndex = 0;
    if (inherited != 0 && inherited <= available) {
        if (candidate(inherited-1, clip, depth, correspondence, packedDelta, selected)) {
            found = true; selectedIndex = inherited;
        }
    }
    // Set bits are visited in model order, preserving deterministic matches
    // and ambiguity rejection while skipping impossible models for this tile.
    [unroll] for (uint half=0; half<2; ++half) {
        uint mask = tileModels[half];
        [loop] while (mask != 0) {
            uint bit = firstbitlow(mask);
            uint i = modelOffset + half * 32 + bit; mask &= mask - 1;
            float3 target;
            if (!candidate(i, clip, depth, correspondence, packedDelta, target)) continue;
            if (found && conflicts(target, selected)) {
                candidateOutput[id.xy] = 0xffffffff;
                return;
            }
            selected = target; selectedIndex = i + 1; found = true;
        }
    }
    candidateOutput[id.xy] = selectedIndex;
}
uint discoveredKey(int2 pixel, int2 dimensions, uint available) {
    uint key = candidateImage.Load(int3(clamp(pixel, int2(0,0), dimensions-1),0));
    return key != 0 && key <= available ? key : 0;
}
[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID) {
    id.y += rowOffset;
    if (any(id.xy >= uint2(outputSize.xy))) return;
    guide[id.xy] = 0;
    // Native-grid discovery only supplies candidate identities. Never interpolate
    // destination coordinates: recheck native motion/depth and reconstruct
    // each output pixel's own ray to preserve DLSS detail and object edges.
    float2 coord = (float2(id.xy) + .5) * outputSize.zw;
    uint cw, ch; candidateImage.GetDimensions(cw, ch);
    int2 first = int2(floor(coord * searchSize - .5));
    uint available = modelCount();
    uint4 keys = uint4(discoveredKey(first, int2(cw,ch), available),
                       discoveredKey(first+int2(1,0), int2(cw,ch), available),
                       discoveredKey(first+int2(0,1), int2(cw,ch), available),
                       discoveredKey(first+int2(1,1), int2(cw,ch), available));
    // Most output pixels have no moving-object candidate. Avoid their depth,
    // motion and projection work while retaining every discovered identity.
    if (all(keys == 0)) return;
    float4 clip; float depth, packedDelta; float2 correspondence;
    if (!surface(coord, clip, depth, correspondence, packedDelta)) return;
    bool found = false; float3 selected = 0;
    uint4 tested = 0;
    [unroll] for (uint i=0; i<4; ++i) {
        uint key = keys[i];
        if (key == 0 || any(tested == key)) continue;
        tested = uint4(tested.yzw, key);
        float3 target;
        if (!candidate(key-1, clip, depth, correspondence, packedDelta, target)) continue;
        if (found && conflicts(target, selected)) return;
        selected = target; found = true;
    }
    if (found) guide[id.xy] = float4(selected, 1);
}
