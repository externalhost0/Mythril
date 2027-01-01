struct DrawData {
    float4x4 model;
    float4x4 normalMatrix;
    uint materialIndex;
    int vertexOffset;
    uint firstIndex;
    uint pad;
}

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

struct DrawBounds {
    float3 center;
    float pad0;
    float3 extent;
    float pad1;
};

static const uint kCascadeCount = 4;

struct Vertex {
    float3 position;
    float uv_x;
    float3 normal;
    float uv_y;
    float4 tangent;
};

static const uint kCascadeSize = 2048;

struct ExposureState {
    float exposure;
    float preExposure;
};

float luminance(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// local exposure bilateral grid, slices span log2 luminance after exposure
static const uint kLocalSliceCount = 32;
static const float kLocalMinLog2 = -10.0;
static const float kLocalLog2Range = 16.0;

float localGridCoord(float exposedLum) {
    return saturate((log2(max(exposedLum, 1e-10)) - kLocalMinLog2) / kLocalLog2Range);
}

struct Cascades {
    float4x4 viewProj[kCascadeCount];
    float overlap;
};

struct LightSample {
    float3 L;
    float3 illuminance;
};

interface ILight {
    LightSample sample(float3 position);
}

struct PointLight : ILight {
    float3 position;
    float invRangeSq;
    float3 color;
    float pad;

    // glTF KHR_lights_punctual range window on top of inverse square falloff
    LightSample sample(float3 p) {
        const float3 toLight = position - p;
        const float dist2 = max(dot(toLight, toLight), 1e-4);
        const float r = dist2 * invRangeSq;
        const float window = r >= 1 ? 0 : (1 - r * r) * (1 - r * r);
        return { toLight * rsqrt(dist2), color * (window / dist2) };
    }
};

struct DirectionalLight : ILight {
    float3 direction;
    float3 color;

    LightSample sample(float3 p) {
        return { direction, color };
    }
};

struct LightSources {
    DirectionalLight sun;
    uint pointCount;
    uint pad;
};

static const uint kClusterCountX = 16;
static const uint kClusterCountY = 9;
static const uint kClusterCountZ = 24;
static const uint kClusterCount = kClusterCountX * kClusterCountY * kClusterCountZ;
// one bit per light in a cluster's uint4
static const uint kMaxPointLights = 128;
// the slices must cover the camera's depth range
static const float kClusterNear = 0.1;
static const float kClusterFar = 500.0;

struct ClusterGrid {
    float4x4 viewProj;
    uint4 masks[kClusterCount];
};

bool insideClusterGrid(float4 clip) {
    return clip.w >= kClusterNear && clip.w <= kClusterFar && all(abs(clip.xy) <= clip.w);
}

float clusterSliceDepth(uint slice) {
    return kClusterNear * pow(kClusterFar / kClusterNear, float(slice) / kClusterCountZ);
}

uint clusterIndex(float4 clip) {
    const float2 counts = float2(kClusterCountX, kClusterCountY);
    const uint2 tile = uint2(clamp((clip.xy / clip.w * 0.5 + 0.5) * counts, 0, counts - 1));
    const float slice = log2(clip.w / kClusterNear) / log2(kClusterFar / kClusterNear) * kClusterCountZ;
    return (uint(clamp(slice, 0, kClusterCountZ - 1)) * kClusterCountY + tile.y) * kClusterCountX + tile.x;
}
