import Shared;

struct VSInput {
    uint VertexID : SV_VulkanVertexID;
    uint InstanceID : SV_VulkanInstanceID;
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

interface ILight {
    float3 irradiance(float3 position, float3 N);
}

struct PointLight : ILight {
    float3 position;
    float invRangeSq;
    float3 color;
    float pad;

    // glTF KHR_lights_punctual range window on top of inverse square falloff
    float3 irradiance(float3 p, float3 N) {
        const float3 toLight = position - p;
        const float dist2 = max(dot(toLight, toLight), 1e-4);
        const float r = dist2 * invRangeSq;
        if (r >= 1) return 0;
        const float window = (1 - r * r) * (1 - r * r);
        return color * (max(dot(N, toLight), 0) * rsqrt(dist2) * window / dist2);
    }
};

struct DirectionalLight : ILight {
    float3 direction;
    float3 color;

    float3 irradiance(float3 p, float3 N) {
        return color * saturate(dot(N, direction));
    }
};

struct LightSources {
    DirectionalLight sun;
    uint pointCount;
    uint pad;
};

static const uint kDebugViewLit = 0;
static const uint kDebugViewWorldPos = 1;
static const uint kDebugViewNormal = 2;
static const uint kDebugViewUV = 3;
static const uint kDebugViewMaterialIndex = 4;
static const uint kDebugViewCascade = 5;

struct ScenePushConstant {
    float4x4 viewProj;
    Ptr<Vertex> vertices;
    Ptr<DrawData> draws;
    Ptr<Material> materials;
    DescriptorHandle<SamplerState> linearSampler;
    Ptr<LightSources> lights;
    Ptr<PointLight> pointLights;
    Ptr<Cascades> cascades;
    DescriptorHandle<Texture2DArray<float>> shadowMap;
    DescriptorHandle<SamplerComparisonState> shadowSampler;
    // uniform sky illuminance in lux
    float ambient;
    uint debugView;
    Ptr<ExposureState> exposure;
};

[[vk::push_constant]]
ScenePushConstant push;

struct v2f {
    float4 ClipPos : SV_Position;
    float3 WorldPos : POSITION;
    float3 Normal : NORMAL;
    float4 Tangent : TANGENT;
    float2 UV : TEXCOORD0;
    nointerpolation uint MaterialIndex : MATERIAL;
};
struct FSOutput {
    float4 FragColor : SV_Target0;
    float4 Emission : SV_Target1;
};

[shader("vertex")]
v2f vs_main(VSInput input) {
    const Vertex v = push.vertices[input.VertexID];
    const DrawData draw = push.draws[input.InstanceID];

    v2f output;
    const float4 worldPos = mul(draw.model, float4(v.position, 1));
    output.ClipPos = mul(push.viewProj, worldPos);
    output.WorldPos = worldPos.xyz;
    output.Normal = mul(draw.normalMatrix, float4(v.normal, 0)).xyz;
    output.Tangent = float4(mul(draw.model, float4(v.tangent.xyz, 0)).xyz, v.tangent.w);
    output.UV = float2(v.uv_x, v.uv_y);
    output.MaterialIndex = draw.materialIndex;
    return output;
}

static const float kPi = 3.14159265;

float3 accumulate<L : ILight>(Ptr<L> lights, uint count, float3 p, float3 N) {
    float3 sum = 0;
    for (uint i = 0; i < count; i++)
        sum += lights[i].irradiance(p, N);
    return sum;
}

float3 shadingNormal(v2f input, Material material) {
    float2 nxy = material.normalTexture.Sample(push.linearSampler, input.UV).xy * 2.0 - 1.0;
    float3 nTangent = float3(nxy, sqrt(saturate(1.0 - dot(nxy, nxy))));

    float3 N = normalize(input.Normal);
    float3 T = normalize(input.Tangent.xyz - N * dot(N, input.Tangent.xyz));
    float3 B = cross(N, T) * input.Tangent.w;
    return normalize(nTangent.x * T + nTangent.y * B + nTangent.z * N);
}

float3 shadowCoord(float3 p, uint i) {
    const float4 clip = mul(push.cascades[0].viewProj[i], float4(p, 1));
    const float3 ndc = clip.xyz / clip.w;
    // the shadow pass output went through Slang's vertex y inversion, this ndc did not
    return float3(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5, ndc.z);
}

// uv distance to the nearest map edge, minus what the 5x5 filter reads past the center texel
float edgeDistance(float3 c) {
    if (c.z >= 1) return -1;
    return min(min(c.x, 1 - c.x), min(c.y, 1 - c.y)) - 3.0 / kCascadeSize;
}

struct CascadeHit {
    uint index;
    float3 coord;
};

// the first map that contains the point is the sharpest, the sphere fit makes each map cover more than its slice
CascadeHit findCascade(float3 p, uint first) {
    CascadeHit hit = { first, float3(0) };
    for (; hit.index < kCascadeCount; hit.index++) {
        hit.coord = shadowCoord(p, hit.index);
        if (edgeDistance(hit.coord) > 0) break;
    }
    return hit;
}

float cascadeVisibility(CascadeHit hit) {
    if (hit.index == kCascadeCount) return 1;
    const float3 c = hit.coord;
    const uint i = hit.index;
    const float kBias = 0.002;
    const float depth = c.z - kBias;
    // The Witness 5x5 tent filter
    const float2 texel = c.xy * kCascadeSize;
    const float2 base = floor(texel + 0.5);
    const float2 st = texel + 0.5 - base;
    const float2 weights[3] = { 4 - 3 * st, float2(7), 1 + 3 * st };
    const float2 offsets[3] = { (3 - 2 * st) / weights[0] - 2, (3 + st) / weights[1], st / weights[2] + 2 };
    float sum = 0;
    for (uint y = 0; y < 3; y++) {
        for (uint x = 0; x < 3; x++) {
            const float2 tap = (base - 0.5 + float2(offsets[x].x, offsets[y].y)) / kCascadeSize;
            sum += weights[x].x * weights[y].y * push.shadowMap.SampleCmpLevelZero(push.shadowSampler, float3(tap, i), depth);
        }
    }
    return sum / 144;
}

float sunVisibility(float3 p) {
    const CascadeHit hit = findCascade(p, 0);
    const float visibility = cascadeVisibility(hit);
    if (hit.index == kCascadeCount) return visibility;
    // fade into the next map that contains the point across the edge band
    const float t = saturate(edgeDistance(hit.coord) / (0.5 * push.cascades[0].overlap));
    if (t >= 1) return visibility;
    return lerp(cascadeVisibility(findCascade(p, hit.index + 1)), visibility, t);
}

float3 shadeSurface(v2f input, float3 albedo, float3 N) {
    const LightSources lights = *push.lights;
    float3 irradiance = lights.sun.irradiance(input.WorldPos, N);
    if (any(irradiance > 0)) irradiance *= sunVisibility(input.WorldPos);
    irradiance += accumulate(push.pointLights, lights.pointCount, input.WorldPos, N);
    return albedo * (push.ambient + irradiance) / kPi;
}

float3 indexColor(uint i) {
    i = i * 747796405u + 2891336453u;
    i = ((i >> ((i >> 28u) + 4u)) ^ i) * 277803737u;
    i = (i >> 22u) ^ i;
    return float3(i & 0xFF, (i >> 8) & 0xFF, (i >> 16) & 0xFF) / 255.0;
}

float3 debugColor(v2f input, float3 N) {
    switch (push.debugView) {
        case kDebugViewWorldPos: return frac(input.WorldPos);
        case kDebugViewNormal: return N * 0.5 + 0.5;
        case kDebugViewUV: return float3(frac(input.UV), 0);
        case kDebugViewMaterialIndex: return indexColor(input.MaterialIndex);
        case kDebugViewCascade: {
            const float3 kColors[kCascadeCount + 1] = { float3(1, 0.2, 0.2), float3(0.2, 1, 0.2), float3(0.2, 0.4, 1), float3(1, 0.9, 0.2), float3(1) };
            return kColors[findCascade(input.WorldPos, 0).index] * lerp(0.25, 1, sunVisibility(input.WorldPos));
        }
        default: return float3(1, 0, 1);
    }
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
    const float3 N = shadingNormal(input, material);
    const bool lit = push.debugView == kDebugViewLit;
    const float exposure = push.exposure->exposure;

    FSOutput output;
    output.FragColor = float4(lit ? shadeSurface(input, baseColor.rgb, N) * exposure : debugColor(input, N), 1);
    output.Emission = float4(lit ? material.emissiveFactor * material.emissiveTexture.Sample(push.linearSampler, input.UV).rgb * exposure : 0, 1);
    return output;
}

