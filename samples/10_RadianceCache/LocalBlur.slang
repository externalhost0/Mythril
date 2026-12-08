import Shared;

struct LocalBlurPushConstant {
    Ptr<float2> source;
    Ptr<float2> destination;
    uint gridWidth;
    uint gridHeight;
};

[[vk::push_constant]]
LocalBlurPushConstant push;

// 3x3x3 binomial blur across cells and slices, sums and counts blur together so empty cells borrow from their neighbours
[shader("compute")]
[numthreads(64, 1, 1)]
void cs_main(uint3 id: SV_DispatchThreadID) {
    const uint cellCount = push.gridWidth * push.gridHeight;
    if (id.x >= cellCount * kLocalSliceCount) return;
    const int3 size = int3(push.gridWidth, push.gridHeight, kLocalSliceCount);
    const int3 c = int3(id.x % push.gridWidth, (id.x / push.gridWidth) % push.gridHeight, id.x / cellCount);
    const float kWeights[3] = { 1, 2, 1 };
    float2 sum = 0;
    for (int dz = -1; dz <= 1; dz++)
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                const int3 n = c + int3(dx, dy, dz);
                if (any(n < 0) || any(n >= size)) continue;
                sum += kWeights[dx + 1] * kWeights[dy + 1] * kWeights[dz + 1] * push.source[(n.z * size.y + n.y) * size.x + n.x];
            }
    push.destination[id.x] = sum / 64.0;
}
