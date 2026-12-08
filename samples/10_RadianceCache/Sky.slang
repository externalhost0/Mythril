import Shared;

struct SkyPushConstant {
    Ptr<ExposureState> exposure;
    // radiance in nits
    float3 color;
    float pad;
};

[[vk::push_constant]]
SkyPushConstant push;

struct SkyOutput {
    float4 FragColor : SV_Target0;
    float4 Emission : SV_Target1;
};

// drawn after the geometry at the reverse z far plane so it only lands where nothing was drawn
[shader("vertex")]
float4 vs_main(uint VertexID: SV_VulkanVertexID) : SV_Position {
    const float2 uv = float2((VertexID << 1) & 2, VertexID & 2);
    return float4(uv * 2.0 - 1.0, 0.0, 1.0);
}

[shader("fragment")]
SkyOutput fs_main() {
    SkyOutput output;
    output.FragColor = float4(push.color * push.exposure->exposure, 1);
    output.Emission = float4(0, 0, 0, 1);
    return output;
}
