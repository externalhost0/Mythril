import Shared;

struct ShadowVSInput {
    uint VertexID : SV_VulkanVertexID;
    uint InstanceID : SV_VulkanInstanceID;
};
struct ShadowV2F {
    float4 ClipPos : SV_Position;
}
struct ShadowPushConstant {
    Ptr<Cascades> cascades;
    Ptr<float3> positions; // we dont need any other attributes that Vertex provides
    Ptr<DrawData> draws;
    uint cascade;
    uint pad;
}

[[vk::push_constant]]
ShadowPushConstant push;

[shader("vertex")]
ShadowV2F vs_main(ShadowVSInput input) {
    const DrawData draw = push.draws[input.InstanceID];
    ShadowV2F output;
    output.ClipPos = mul(push.cascades[0].viewProj[push.cascade], mul(draw.model, float4(push.positions[input.VertexID], 1)));
    return output;
}

[shader("pixel")]
void fs_main() {}
