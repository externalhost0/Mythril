import Shared;

struct LocalGridPushConstant {
    DescriptorHandle<Texture2D> hdrTexture;
    DescriptorHandle<Texture2D> emissionTexture;
    Ptr<float2> grid;
    Ptr<ExposureState> exposure;
    uint gridWidth;
    uint gridHeight;
    uint cellSize;
    float emissionScale;
};

[[vk::push_constant]]
LocalGridPushConstant push;

// fixed point so the sums can use integer groupshared atomics
static const float kFixedScale = 1024.0;
groupshared uint gsSum[kLocalSliceCount];
groupshared uint gsCount[kLocalSliceCount];

// one group per cell, each slice holds the sum of grid coordinates and the pixel count that fell in it
[shader("compute")]
[numthreads(16, 16, 1)]
void cs_main(uint3 group: SV_GroupID, uint3 thread: SV_GroupThreadID, uint gi: SV_GroupIndex) {
    if (gi < kLocalSliceCount) {
        gsSum[gi] = 0;
        gsCount[gi] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    uint2 size;
    push.hdrTexture.GetDimensions(size.x, size.y);
    const float ratio = push.exposure->exposure / push.exposure->preExposure;
    const uint2 origin = group.xy * push.cellSize;
    for (uint y = thread.y; y < push.cellSize; y += 16) {
        for (uint x = thread.x; x < push.cellSize; x += 16) {
            const uint2 p = origin + uint2(x, y);
            if (any(p >= size)) continue;
            const int3 texel = int3(p, 0);
            const float3 c = (push.hdrTexture.Load(texel).rgb + push.emissionScale * push.emissionTexture.Load(texel).rgb) * ratio;
            const float t = localGridCoord(luminance(c));
            const uint slice = min(uint(t * kLocalSliceCount), kLocalSliceCount - 1);
            InterlockedAdd(gsSum[slice], uint(t * kFixedScale));
            InterlockedAdd(gsCount[slice], 1);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < kLocalSliceCount)
        push.grid[(gi * push.gridHeight + group.y) * push.gridWidth + group.x] = float2(float(gsSum[gi]) / kFixedScale, float(gsCount[gi]));
}
