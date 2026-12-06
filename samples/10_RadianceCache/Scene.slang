struct Vertex {
    float3 position;
    float uv_x;
    float3 normal;
    float uv_y;
    float4 tangent;
};

struct Material {
    float4 baseColorFactor;
    float3 emissiveFactor;
    float alphaCutoff;
    float3 specularFactor;
    float glossinessFactor;
    DescriptorHandle<Texture2D> baseColorTexture;
    DescriptorHandle<Texture2D> normalTexture;
    DescriptorHandle<Texture2D> specularGlossinessTexture;
    DescriptorHandle<Texture2D> emissiveTexture;
};

struct DrawData {
    float4x4 model;
    float4x4 normalMatrix;
    uint materialIndex;
    uint pad[3];
};

struct ScenePushConstant {
    float4x4 viewProj;
    Ptr<Vertex> vertices;
    Ptr<DrawData> draws;
    Ptr<Material> materials;
    DescriptorHandle<SamplerState> linearSampler;
    float3 sunDirection;
    float ambient;
};

[[vk::push_constant]]
ScenePushConstant push;

// SV_VulkanInstanceID holds firstInstance, so the indirect command carries the draw index
struct VSInput {
    uint VertexID : SV_VulkanVertexID;
    uint InstanceID : SV_VulkanInstanceID;
};
struct v2f {
    float4 ClipPos : SV_Position;
    float3 Normal : NORMAL;
    float4 Tangent : TANGENT;
    float2 UV : TEXCOORD0;
    nointerpolation uint MaterialIndex : MATERIAL;
};
struct FSOutput {
    float4 FragColor : SV_Target0;
};

[shader("vertex")]
v2f vs_main(VSInput input) {
    const Vertex v = push.vertices[input.VertexID];
    const DrawData draw = push.draws[input.InstanceID];

    v2f output;
    output.ClipPos = mul(push.viewProj, mul(draw.model, float4(v.position, 1)));
    output.Normal = mul(draw.normalMatrix, float4(v.normal, 0)).xyz;
    output.Tangent = float4(mul(draw.model, float4(v.tangent.xyz, 0)).xyz, v.tangent.w);
    output.UV = float2(v.uv_x, v.uv_y);
    output.MaterialIndex = draw.materialIndex;
    return output;
}

float3 shadeSurface(v2f input, Material material, float3 albedo) {
    float2 nxy = material.normalTexture.Sample(push.linearSampler, input.UV).xy * 2.0 - 1.0;
    float3 nTangent = float3(nxy, sqrt(saturate(1.0 - dot(nxy, nxy))));

    float3 N = normalize(input.Normal);
    float3 T = normalize(input.Tangent.xyz - N * dot(N, input.Tangent.xyz));
    float3 B = cross(N, T) * input.Tangent.w;
    N = normalize(nTangent.x * T + nTangent.y * B + nTangent.z * N);

    float NoL = saturate(dot(N, -push.sunDirection));
    float3 emissive = material.emissiveFactor * material.emissiveTexture.Sample(push.linearSampler, input.UV).rgb;
    return albedo * (push.ambient + NoL) + emissive;
}

// the masked pipeline turns this on, so opaque draws keep early depth
[SpecializationConstant]
const bool kAlphaTest = false;

[shader("fragment")]
FSOutput fs_main(v2f input, bool isFrontFace: SV_IsFrontFace) {
    const Material material = push.materials[input.MaterialIndex];
    float4 baseColor = material.baseColorFactor * material.baseColorTexture.Sample(push.linearSampler, input.UV);
    if (kAlphaTest && baseColor.a < material.alphaCutoff) discard;

    if (!isFrontFace) input.Normal = -input.Normal;
    FSOutput output;
    output.FragColor = float4(shadeSurface(input, material, baseColor.rgb), 1);
    return output;
}
