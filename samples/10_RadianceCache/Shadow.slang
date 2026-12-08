import Shared;

struct ShadowVSInput {
    uint VertexID : SV_VulkanVertexID;
    uint InstanceID : SV_VulkanInstanceID;
    uint ViewID : SV_ViewID;
};
struct ShadowV2F {
    float4 ClipPos : SV_Position;
}
struct ShadowPushConstant {
    Ptr<Cascades> cascades;
    Ptr<Vertex> vertices;
    Ptr<DrawData> draws;
}

[[vk::push_constant]]
ShadowPushConstant push;

// multiview renders one cascade per view into the matching array layer
[shader("vertex")]
ShadowV2F vs_main(ShadowVSInput input) {
    const Vertex v = push.vertices[input.VertexID];
    const DrawData draw = push.draws[input.InstanceID];
    ShadowV2F output;
    output.ClipPos = mul(push.cascades[0].viewProj[input.ViewID], mul(draw.model, float4(v.position, 1)));
    return output;
}

[shader("pixel")]
void fs_main() {}
