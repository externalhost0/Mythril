import Shared;

struct TonemapPushConstant {
    DescriptorHandle<Texture2D> hdrTexture;
    DescriptorHandle<Texture2D> emissionTexture;
    Ptr<ExposureState> exposure;
    Ptr<float2> localGrid;
    float emissionScale;
    uint flags;
    uint gridWidth;
    uint gridHeight;
    uint cellSize;
    float highlightContrast;
    float shadowContrast;
    float detailStrength;
};

static const uint kFlagPassthrough = 1;
static const uint kFlagAgx = 2;
static const uint kFlagLocalExposure = 4;
static const uint kFlagShowLocalExposure = 8;

[[vk::push_constant]]
TonemapPushConstant push;

struct TonemapV2F {
    float4 ClipPos : SV_Position;
};
struct TonemapOutput {
    float4 FragColor : SV_Target0;
};

[shader("vertex")]
TonemapV2F vs_main(uint VertexID : SV_VertexID) {
    const float2 uv = float2((VertexID << 1) & 2, VertexID & 2);
    TonemapV2F output;
    output.ClipPos = float4(uv * 2.0 - 1.0, 0.0, 1.0);
    return output;
}

// Troy Sobotka's AgX with Benjamin Wrensch's polynomial fit of its sigmoid, https://iolite-engine.com/blog_posts/minimal_agx_implementation
static const float3x3 kAgxInset = float3x3(
    0.842479062253094, 0.0423282422610123, 0.0423756549057051,
    0.0784335999999992, 0.878468636469772, 0.0784336,
    0.0792237451477643, 0.0791661274605434, 0.879142973793104);
static const float3x3 kAgxOutset = float3x3(
    1.19687900512017, -0.0528968517574562, -0.0529716355144438,
    -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
    -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
static const float kAgxMinEv = -12.47393;
static const float kAgxMaxEv = 4.026069;

float3 agxContrast(float3 x) {
    const float3 x2 = x * x;
    const float3 x4 = x2 * x2;
    return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}

// matrices are column major as in the reference so the vector goes on the left, and the result is already display encoded
float3 agx(float3 color) {
    float3 v = mul(max(color, 0), kAgxInset);
    v = clamp(log2(max(v, 1e-10)), kAgxMinEv, kAgxMaxEv);
    v = (v - kAgxMinEv) / (kAgxMaxEv - kAgxMinEv);
    return mul(agxContrast(v), kAgxOutset);
}

float3 linearToSrgb(float3 c) {
    return select(c <= 0.0031308, c * 12.92, 1.055 * pow(c, 1.0 / 2.4) - 0.055);
}

float2 gridFetch(int3 c) {
    c = clamp(c, 0, int3(push.gridWidth - 1, push.gridHeight - 1, kLocalSliceCount - 1));
    return push.localGrid[(c.z * push.gridHeight + c.y) * push.gridWidth + c.x];
}

// trilinear slice of the grid at this pixel and its own luminance, returns the summed grid coordinate and pixel count
float2 sliceGrid(float2 pixel, float t) {
    const float3 g = float3(pixel / float(push.cellSize) - 0.5, t * kLocalSliceCount - 0.5);
    const int3 i0 = int3(floor(g));
    const float3 f = g - float3(i0);
    float2 sum = 0;
    for (int dz = 0; dz <= 1; dz++)
        for (int dy = 0; dy <= 1; dy++)
            for (int dx = 0; dx <= 1; dx++) {
                const float w = (dx != 0 ? f.x : 1 - f.x) * (dy != 0 ? f.y : 1 - f.y) * (dz != 0 ? f.z : 1 - f.z);
                sum += w * gridFetch(i0 + int3(dx, dy, dz));
            }
    return sum;
}

// UE5 style local exposure, scales the smooth base layer's distance from middle grey and keeps the detail on top
float localExposure(float2 pixel, float lum) {
    const float t = localGridCoord(lum);
    const float2 g = sliceGrid(pixel, t);
    const float baseT = g.y > 1e-3 ? g.x / g.y : t;
    const float base = kLocalMinLog2 + baseT * kLocalLog2Range;
    const float logLum = log2(max(lum, 1e-10));
    const float kMiddleGrey = log2(0.18);
    const float contrast = base > kMiddleGrey ? push.highlightContrast : push.shadowContrast;
    const float target = kMiddleGrey + (base - kMiddleGrey) * contrast + (logLum - base) * push.detailStrength;
    return exp2(target - logLum);
}

// writes display encoded values to a UNORM target so imgui can draw on top with its own sRGB colors
[shader("fragment")]
TonemapOutput fs_main(TonemapV2F input) {
    const int3 texel = int3(int2(input.ClipPos.xy), 0);
    const float3 hdr = push.hdrTexture.Load(texel).rgb + push.emissionScale * push.emissionTexture.Load(texel).rgb;
    TonemapOutput output;
    // debug views already hold display values
    if ((push.flags & kFlagPassthrough) != 0) {
        output.FragColor = float4(saturate(hdr), 1);
        return output;
    }
    float3 color = hdr * (push.exposure->exposure / push.exposure->preExposure);
    if ((push.flags & kFlagLocalExposure) != 0) {
        const float factor = localExposure(input.ClipPos.xy, luminance(color));
        if ((push.flags & kFlagShowLocalExposure) != 0) {
            // green brightens and red darkens, full at 4 stops
            const float stops = log2(factor) / 4;
            output.FragColor = float4(saturate(float3(-stops, stops, 0)) + 0.1, 1);
            return output;
        }
        color *= factor;
    }
    output.FragColor = float4((push.flags & kFlagAgx) != 0 ? saturate(agx(color)) : linearToSrgb(saturate(color)), 1);
    return output;
}
