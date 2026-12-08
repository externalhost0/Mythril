struct DrawData {
    float4x4 model;
    float4x4 normalMatrix;
    uint materialIndex;
    uint pad[3];
}

struct Vertex {
    float3 position;
    float uv_x;
    float3 normal;
    float uv_y;
    float4 tangent;
};

static const uint kCascadeCount = 4;
static const uint kCascadeSize = 2048;

struct ExposureState {
    // the scene pass multiplies by this, the exposure pass writes next frame's value
    float exposure;
    // the exposure the color targets were written with this frame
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
    // fraction of each map's half width that blends into the next cascade
    float overlap;
};
