import Shared;

struct VisBufferPushConstant {
    float4x4 viewProj;
    Ptr<Vertex> vertices;
    Ptr<DrawData> draws;
    Ptr<Material> materials;
    DescriptorHandle<SamplerState> linearSampler;
};

[[vk::push_constant]]
VisBufferPushConstant push;

struct VisVertex {
    float4 ClipPos : SV_Position;
    float2 UV : TEXCOORD0;
    // draw index + 1 so the cleared value 0 means sky
    nointerpolation uint2 Id : VISID;
};

[shader("vertex")]
VisVertex vs_main(uint VertexID: SV_VulkanVertexID, uint InstanceID: SV_VulkanInstanceID) {
    const DrawData draw = push.draws[InstanceID];
    const Vertex v = push.vertices[VertexID];

    VisVertex output;
    output.ClipPos = mul(push.viewProj, mul(draw.model, float4(v.position, 1)));
    output.UV = float2(v.uv_x, v.uv_y);
    // the loader reindexed each mesh so the provoking vertex of triangle t has local index t
    output.Id = uint2(InstanceID + 1, VertexID - draw.vertexOffset);
    return output;
}

[SpecializationConstant]
const bool kAlphaTest = false;

[shader("fragment")]
uint2 fs_main(VisVertex input) : SV_Target0 {
    if (kAlphaTest) {
        const Material material = push.materials[push.draws[input.Id.x - 1].materialIndex];
        const float alpha = material.baseColorFactor.a * material.baseColorTexture.Sample(push.linearSampler, input.UV).a;
        if (alpha < material.alphaCutoff) discard;
    }
    return input.Id;
}
