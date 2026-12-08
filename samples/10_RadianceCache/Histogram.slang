import Shared;

static const uint kBinCount = 256;

struct HistogramPushConstant {
    DescriptorHandle<Texture2D> hdrTexture;
    DescriptorHandle<Texture2D> emissionTexture;
    Ptr<uint> bins;
    Ptr<ExposureState> exposure;
    float emissionScale;
    float minLog2;
    float invLog2Range;
    float pad;
};

[[vk::push_constant]]
HistogramPushConstant push;

groupshared uint gsBins[kBinCount];

// bin 0 holds everything below minLog2 so black pixels never pull the average down
[shader("compute")]
[numthreads(16, 16, 1)]
void cs_main(uint3 id: SV_DispatchThreadID, uint gi: SV_GroupIndex) {
    gsBins[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint2 size;
    push.hdrTexture.GetDimensions(size.x, size.y);
    if (all(id.xy < size)) {
        const int3 texel = int3(id.xy, 0);
        const float3 c = push.hdrTexture.Load(texel).rgb + push.emissionScale * push.emissionTexture.Load(texel).rgb;
        const float lum = luminance(c) / push.exposure->exposure;
        const float t = (log2(max(lum, 1e-10)) - push.minLog2) * push.invLog2Range;
        const uint bin = t <= 0 ? 0 : uint(min(t, 1.0) * float(kBinCount - 2)) + 1;
        InterlockedAdd(gsBins[bin], 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gsBins[gi] != 0) InterlockedAdd(push.bins[gi], gsBins[gi]);
}
