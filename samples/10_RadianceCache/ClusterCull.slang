import Shared;

struct ClusterCullPushConstant {
    float4x4 view;
    Ptr<LightSources> lights;
    Ptr<PointLight> pointLights;
    Ptr<ClusterGrid> grid;
    float2 tanHalfFov;
};

[[vk::push_constant]]
ClusterCullPushConstant push;

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_main(uint3 id: SV_DispatchThreadID) {
    if (id.x >= kClusterCount) return;
    const uint2 tile = uint2(id.x % kClusterCountX, id.x / kClusterCountX % kClusterCountY);
    const uint slice = id.x / (kClusterCountX * kClusterCountY);

    const float2 counts = float2(kClusterCountX, kClusterCountY);
    const float2 lo = (float2(tile) / counts * 2 - 1) * push.tanHalfFov;
    const float2 hi = (float2(tile + 1) / counts * 2 - 1) * push.tanHalfFov;
    const float dNear = clusterSliceDepth(slice);
    const float dFar = clusterSliceDepth(slice + 1);
    const float3 boxMin = float3(min(lo * dNear, lo * dFar), dNear);
    const float3 boxMax = float3(max(hi * dNear, hi * dFar), dFar);

    uint4 mask = 0;
    for (uint i = 0; i < push.lights->pointCount; i++) {
        const PointLight light = push.pointLights[i];
        const float3 center = mul(push.view, float4(light.position, 1)).xyz * float3(1, 1, -1);
        const float3 d = center - clamp(center, boxMin, boxMax);
        if (dot(d, d) * light.invRangeSq < 1) mask[i / 32] |= 1u << (i % 32);
    }
    push.grid->masks[id.x] = mask;
}
