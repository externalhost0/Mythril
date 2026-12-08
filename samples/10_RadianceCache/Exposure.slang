import Shared;

static const uint kBinCount = 256;

struct ExposurePushConstant {
    Ptr<uint> bins;
    Ptr<ExposureState> exposure;
    float minLog2;
    float log2Range;
    // fractions of the metered pixels to skip at the dark and bright ends
    float lowPercentile;
    float highPercentile;
    float compensationEV;
    float speedUp;
    float speedDown;
    float deltaTime;
    // a positive value skips the meter and holds this exposure
    float manualExposure;
    float pad;
};

[[vk::push_constant]]
ExposurePushConstant push;

groupshared float gsScan[kBinCount];
groupshared float2 gsSum[kBinCount];

[shader("compute")]
[numthreads(256, 1, 1)]
void cs_main(uint gi: SV_GroupIndex) {
    const float count = gi == 0 ? 0 : float(push.bins[gi]);
    push.bins[gi] = 0;

    gsScan[gi] = count;
    GroupMemoryBarrierWithGroupSync();
    for (uint offset = 1; offset < kBinCount; offset <<= 1) {
        const float add = gi >= offset ? gsScan[gi - offset] : 0;
        GroupMemoryBarrierWithGroupSync();
        gsScan[gi] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    const float total = gsScan[kBinCount - 1];

    // the part of this bin that falls inside the percentile window
    const float lo = total * push.lowPercentile;
    const float hi = total * push.highPercentile;
    const float end = gsScan[gi];
    const float weight = max(clamp(end, lo, hi) - clamp(end - count, lo, hi), 0);
    const float binLog2 = push.minLog2 + (float(gi) - 0.5) / float(kBinCount - 2) * push.log2Range;
    gsSum[gi] = float2(weight * binLog2, weight);
    GroupMemoryBarrierWithGroupSync();
    for (uint s = kBinCount / 2; s > 0; s >>= 1) {
        if (gi < s) gsSum[gi] += gsSum[gi + s];
        GroupMemoryBarrierWithGroupSync();
    }

    if (gi != 0) return;
    const float previous = push.exposure->exposure;
    float next = previous;
    if (push.manualExposure > 0) {
        next = push.manualExposure;
    } else if (gsSum[0].y > 0) {
        // Lagarde's saturation based exposure, 1.2 * 2^EV100 with EV100 = log2(L * 100 / 12.5)
        const float avgLum = exp2(gsSum[0].x / gsSum[0].y);
        const float target = log2(1.0 / (9.6 * avgLum)) + push.compensationEV;
        const float current = log2(previous);
        const float speed = target > current ? push.speedUp : push.speedDown;
        next = exp2(current + (target - current) * (1 - exp(-push.deltaTime * speed)));
    }
    push.exposure->preExposure = previous;
    push.exposure->exposure = next;
}
