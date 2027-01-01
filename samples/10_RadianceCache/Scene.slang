import Shared;

static const uint kDebugViewLit = 0;
static const uint kDebugViewWorldPos = 1;
static const uint kDebugViewNormal = 2;
static const uint kDebugViewUV = 3;
static const uint kDebugViewMaterialIndex = 4;
static const uint kDebugViewCascade = 5;
static const uint kDebugViewClusterLights = 6;
static const uint kDebugViewTriangle = 7;
static const uint kDebugViewClusterIndex = 8;
static const uint kDebugViewCullingErrors = 9;
static const uint kDebugViewCount = 10;

static const float3 kOutsideClusterGridColor = float3(0.05);

struct ScenePushConstant {
    float4x4 viewProj;
    float3 cameraPos;
    // uniform sky illuminance in lux
    float ambient;
    Ptr<Vertex> vertices;
    Ptr<uint> indices;
    Ptr<DrawData> draws;
    Ptr<Material> materials;
    DescriptorHandle<SamplerState> linearSampler;
    DescriptorHandle<Texture2D<uint2>> visBuffer;
    Ptr<LightSources> lights;
    Ptr<PointLight> pointLights;
    Ptr<ClusterGrid> clusterGrid;
    Ptr<Cascades> cascades;
    DescriptorHandle<Texture2DArray<float>> shadowMap;
    DescriptorHandle<SamplerComparisonState> shadowSampler;
    Ptr<ExposureState> exposure;
    // radiance in nits
    float3 skyColor;
    uint debugView;
    uint shadowsEnabled;
    uint lightCullingEnabled;
};

[[vk::push_constant]]
ScenePushConstant push;

struct SurfaceInput {
    float3 WorldPos;
    float3 Normal;
    float4 Tangent;
    float2 UV;
    float2 UVdx;
    float2 UVdy;
    uint MaterialIndex;
    uint Triangle;
};

struct FSOutput {
    float4 FragColor : SV_Target0;
    float4 Emission : SV_Target1;
};

float4 sampleMaterial(DescriptorHandle<Texture2D> texture, SurfaceInput input) {
    return texture.SampleGrad(push.linearSampler, input.UV, input.UVdx, input.UVdy);
}

static const float kPi = 3.14159265;
static const float kMinRoughness = 0.045;

struct Surface {
    float3 N;
    float3 V;
    float NoV;
    float3 diffuse;
    float3 f0;
    float roughness;
    float alpha;
};

// KHR_materials_pbrSpecularGlossiness reference model
Surface surfaceOf(SurfaceInput input, Material material, float3 baseColor, float3 N) {
    const float4 sg = sampleMaterial(material.specularGlossinessTexture, input);
    const float3 f0 = material.specularFactor * sg.rgb;
    const float roughness = max(1 - material.glossinessFactor * sg.a, kMinRoughness);

    Surface s;
    s.N = N;
    s.V = normalize(push.cameraPos - input.WorldPos);
    s.NoV = max(dot(N, s.V), 1e-4);
    s.diffuse = baseColor * (1 - max(f0.r, max(f0.g, f0.b)));
    s.f0 = f0;
    s.roughness = roughness;
    s.alpha = roughness * roughness;
    return s;
}

float distributionGGX(float NoH, float alpha) {
    const float a2 = alpha * alpha;
    const float d = NoH * NoH * (a2 - 1) + 1;
    return a2 / (kPi * d * d);
}

// height-correlated Smith G with the 1 / (4 NoL NoV) folded in
float visibilitySmithGGX(float NoL, float NoV, float alpha) {
    const float a2 = alpha * alpha;
    const float lambdaV = NoL * sqrt(NoV * NoV * (1 - a2) + a2);
    const float lambdaL = NoV * sqrt(NoL * NoL * (1 - a2) + a2);
    return 0.5 / (lambdaV + lambdaL);
}

float3 fresnelSchlick(float3 f0, float VoH) {
    return f0 + (1 - f0) * pow(1 - VoH, 5);
}

float3 evaluateLight(Surface s, LightSample light) {
    const float NoL = dot(s.N, light.L);
    if (NoL <= 0) return 0;
    const float3 H = normalize(s.V + light.L);
    const float NoH = saturate(dot(s.N, H));
    const float VoH = saturate(dot(s.V, H));
    const float3 F = fresnelSchlick(s.f0, VoH);
    const float3 specular = F * distributionGGX(NoH, s.alpha) * visibilitySmithGGX(NoL, s.NoV, s.alpha);
    const float3 diffuse = (1 - F) * s.diffuse / kPi;
    return (diffuse + specular) * light.illuminance * NoL;
}

uint4 allLightsMask() {
    uint4 mask;
    for (uint w = 0; w < 4; w++) {
        const int count = int(push.lights->pointCount) - int(w * 32);
        mask[w] = count >= 32 ? ~0u : (1u << max(count, 0)) - 1;
    }
    return mask;
}

float4 clusterGridClip(float3 p) {
    return mul(push.clusterGrid->viewProj, float4(p, 1));
}

uint4 clusterMask(float3 p) {
    if (push.lightCullingEnabled == 0) return allLightsMask();
    const float4 clip = clusterGridClip(p);
    if (!insideClusterGrid(clip)) return 0;
    return push.clusterGrid->masks[clusterIndex(clip)];
}

uint4 reachingLightsMask(float3 p) {
    uint4 mask = 0;
    for (uint i = 0; i < push.lights->pointCount; i++) {
        if (any(push.pointLights[i].sample(p).illuminance > 0)) mask[i / 32] |= 1u << (i % 32);
    }
    return mask;
}

uint countLights(uint4 mask) {
    const uint4 counts = countbits(mask);
    return counts.x + counts.y + counts.z + counts.w;
}

float3 accumulatePointLights(float3 p, Surface s) {
    const uint4 mask = clusterMask(p);
    float3 sum = 0;
    for (uint w = 0; w < 4; w++) {
        for (uint bits = mask[w]; bits != 0; bits &= bits - 1)
            sum += evaluateLight(s, push.pointLights[w * 32 + firstbitlow(bits)].sample(p));
    }
    return sum;
}

// Karis 2014 analytic fit of the split-sum DFG term, stands in for a LUT
float3 environmentDFG(float3 f0, float NoV, float roughness) {
    const float4 c0 = { -1, -0.0275, -0.572, 0.022 };
    const float4 c1 = { 1, 0.0425, 1.04, -0.04 };
    const float4 r = roughness * c0 + c1;
    const float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    const float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
    return f0 * ab.x + ab.y;
}

float3 ambientRadiance(Surface s) {
    const float skyRadiance = push.ambient / kPi;
    return skyRadiance * (s.diffuse + environmentDFG(s.f0, s.NoV, s.roughness));
}

float3 shadingNormal(SurfaceInput input, Material material) {
    float2 nxy = sampleMaterial(material.normalTexture, input).xy * 2.0 - 1.0;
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
    if (push.shadowsEnabled == 0) return 1;
    const CascadeHit hit = findCascade(p, 0);
    const float visibility = cascadeVisibility(hit);
    if (hit.index == kCascadeCount) return visibility;
    // fade into the next map that contains the point across the edge band
    const float t = saturate(edgeDistance(hit.coord) / (0.5 * push.cascades[0].overlap));
    if (t >= 1) return visibility;
    return lerp(cascadeVisibility(findCascade(p, hit.index + 1)), visibility, t);
}

float3 shadeSurface(SurfaceInput input, Surface s) {
    const LightSources lights = *push.lights;
    float3 sun = evaluateLight(s, lights.sun.sample(input.WorldPos));
    if (any(sun > 0)) sun *= sunVisibility(input.WorldPos);
    return sun + accumulatePointLights(input.WorldPos, s) + ambientRadiance(s);
}

float3 indexColor(uint i) {
    i = i * 747796405u + 2891336453u;
    i = ((i >> ((i >> 28u) + 4u)) ^ i) * 277803737u;
    i = (i >> 22u) ^ i;
    return float3(i & 0xFF, (i >> 8) & 0xFF, (i >> 16) & 0xFF) / 255.0;
}

float3 lightCountColor(uint count) {
    const float3 kBlue = float3(0, 0, 0.3);
    const float3 kCyan = float3(0, 0.8, 0.8);
    const float3 kGreen = float3(0, 0.8, 0);
    const float3 kYellow = float3(1, 0.9, 0);
    const float3 kRed = float3(1, 0, 0);
    const float3 kColors[5] = { kBlue, kCyan, kGreen, kYellow, kRed };
    const float kLightsPerColor = 10;

    const float position = min(count / kLightsPerColor, 4);
    const uint lower = min(uint(position), 3);
    return lerp(kColors[lower], kColors[lower + 1], position - lower);
}

float3 clusterIndexColor(float3 p) {
    const float4 clip = clusterGridClip(p);
    return insideClusterGrid(clip) ? indexColor(clusterIndex(clip)) : kOutsideClusterGridColor;
}

float3 cullingErrorColor(float3 p) {
    if (!insideClusterGrid(clusterGridClip(p))) return kOutsideClusterGridColor;
    const uint4 listed = clusterMask(p);
    const uint4 reaching = reachingLightsMask(p);
    const uint missed = countLights(reaching & ~listed);
    const uint wasted = countLights(listed & ~reaching);
    if (missed > 0) return float3(1, 0, 0);
    return float3(0, float(wasted) / max(countLights(listed), 1), 0);
}

float3 debugColor(SurfaceInput input, float3 N) {
    switch (push.debugView) {
        case kDebugViewWorldPos: return frac(input.WorldPos);
        case kDebugViewNormal: return N * 0.5 + 0.5;
        case kDebugViewUV: return float3(frac(input.UV), 0);
        case kDebugViewMaterialIndex: return indexColor(input.MaterialIndex);
        case kDebugViewCascade: {
            const float3 kColors[kCascadeCount + 1] = { float3(1, 0.2, 0.2), float3(0.2, 1, 0.2), float3(0.2, 0.4, 1), float3(1, 0.9, 0.2), float3(1) };
            return kColors[findCascade(input.WorldPos, 0).index] * lerp(0.25, 1, sunVisibility(input.WorldPos));
        }
        case kDebugViewClusterLights: return lightCountColor(countLights(clusterMask(input.WorldPos)));
        case kDebugViewTriangle: return indexColor(input.Triangle);
        case kDebugViewClusterIndex: return clusterIndexColor(input.WorldPos);
        case kDebugViewCullingErrors: return cullingErrorColor(input.WorldPos);
        default: return float3(1, 0, 1);
    }
}

// perspective-correct barycentrics of an ndc point from the triangle's projected vertices
float3 barycentrics(float2 ndc[3], float3 invW, float2 p) {
    const float2 d = p - ndc[0], e1 = ndc[1] - ndc[0], e2 = ndc[2] - ndc[0];
    const float2 st = float2(d.x * e2.y - d.y * e2.x, e1.x * d.y - e1.y * d.x) / (e1.x * e2.y - e1.y * e2.x);
    const float3 b = float3(1 - st.x - st.y, st) * invW;
    return b / (b.x + b.y + b.z);
}

SurfaceInput reconstructSurface(uint2 id, float2 pixel, float2 viewport) {
    const DrawData draw = push.draws[id.x - 1];
    float3x3 positions, normals, tangents;
    float3x2 uvs;
    float2 ndc[3];
    float3 invW;
    float handedness;
    for (uint k = 0; k < 3; k++) {
        const Vertex v = push.vertices[push.indices[draw.firstIndex + id.y * 3 + k] + draw.vertexOffset];
        positions[k] = mul(draw.model, float4(v.position, 1)).xyz;
        normals[k] = v.normal;
        tangents[k] = v.tangent.xyz;
        uvs[k] = float2(v.uv_x, v.uv_y);
        handedness = v.tangent.w;
        const float4 clip = mul(push.viewProj, float4(positions[k], 1));
        invW[k] = 1 / clip.w;
        ndc[k] = clip.xy * invW[k];
    }
    // the vertex stage flips y, so one pixel down is a negative ndc step
    const float2 step = float2(2, -2) / viewport;
    const float2 p = pixel * step + float2(-1, 1);
    const float3 b = barycentrics(ndc, invW, p);

    SurfaceInput input;
    input.WorldPos = mul(b, positions);
    input.Normal = mul(draw.normalMatrix, float4(mul(b, normals), 0)).xyz;
    input.Tangent = float4(mul(draw.model, float4(mul(b, tangents), 0)).xyz, handedness);
    input.UV = mul(b, uvs);
    input.UVdx = mul(barycentrics(ndc, invW, p + float2(step.x, 0)) - b, uvs);
    input.UVdy = mul(barycentrics(ndc, invW, p + float2(0, step.y)) - b, uvs);
    input.MaterialIndex = draw.materialIndex;
    input.Triangle = id.y;

    // stands in for SV_IsFrontFace: flip when the viewer is on the other side of the plane from the vertex normal
    const float3 geometric = cross(positions[1] - positions[0], positions[2] - positions[0]);
    if (dot(geometric, push.cameraPos - input.WorldPos) * dot(geometric, input.Normal) < 0) input.Normal = -input.Normal;
    return input;
}

[shader("vertex")]
float4 vs_main(uint VertexID: SV_VulkanVertexID) : SV_Position {
    const float2 uv = float2((VertexID << 1) & 2, VertexID & 2);
    return float4(uv * 2.0 - 1.0, 0.0, 1.0);
}

[shader("fragment")]
FSOutput fs_main(float4 position: SV_Position) {
    const bool lit = push.debugView == kDebugViewLit;
    const float exposure = push.exposure->exposure;
    const uint2 id = push.visBuffer.Load(int3(int2(position.xy), 0));

    FSOutput output;
    output.Emission = float4(0, 0, 0, 1);
    if (id.x == 0) {
        output.FragColor = float4(lit ? push.skyColor * exposure : 0, 1);
        return output;
    }

    uint2 size;
    push.visBuffer.GetDimensions(size.x, size.y);
    const SurfaceInput input = reconstructSurface(id, position.xy, float2(size));
    const Material material = push.materials[input.MaterialIndex];
    const float4 baseColor = material.baseColorFactor * sampleMaterial(material.baseColorTexture, input);
    const float3 N = shadingNormal(input, material);
    const Surface surface = surfaceOf(input, material, baseColor.rgb, N);

    output.FragColor = float4(lit ? shadeSurface(input, surface) * exposure : debugColor(input, N), 1);
    if (lit) output.Emission.rgb = material.emissiveFactor * sampleMaterial(material.emissiveTexture, input).rgb * exposure;
    return output;
}
