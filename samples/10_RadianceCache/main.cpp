//
// Created by Hayden Rivas on 12/5/26.
//

#include "mythril/CTXBuilder.h"
#include "mythril/CTX.h"
#include "mythril/RenderGraphBuilder.h"
#include "mythril/ImGui.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>

#include "glm/glm.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <imgui.h>
#include <backends/imgui_impl_sdl3.h>
#include <backends/imgui_impl_vulkan.h>

#define STB_IMAGE_IMPLEMENTATION
#include "SceneLoader.h"
#include "Shadow.shadergen.h"
#include "FrustumCull.shadergen.h"
#include "ClusterCull.shadergen.h"
#include "Tonemap.shadergen.h"
#include "Histogram.shadergen.h"
#include "VisBuffer.shadergen.h"
#include "LocalGrid.shadergen.h"
#include "LocalBlur.shadergen.h"
#include "Exposure.shadergen.h"

#include "../SDL3Usage.h"
#include "../FlyCamera.h"
#include "../GpuTimeline.h"

// VK_DRIVER_FILES=$HOME/Projects/Company/kosmickrisp/install/share/vulkan/icd.d/kosmickrisp_mesa_icd.aarch64.json

constexpr uint32_t kLocalGridMaxCells = 128;
constexpr VkFormat kSwapchainFormat = VK_FORMAT_B8G8R8A8_UNORM;

struct LocalGridLayout {
    uint32_t width, height, cellSize;
};

// cells are at least 32 pixels and the grid never grows past kLocalGridMaxCells a side, so its buffers have a fixed size
static LocalGridLayout LocalGridLayoutFor(const mythril::Dimensions d) {
    const uint32_t cellSize = std::max(32u, (std::max(d.width, d.height) + kLocalGridMaxCells - 1) / kLocalGridMaxCells);
    return { (d.width + cellSize - 1) / cellSize, (d.height + cellSize - 1) / cellSize, cellSize };
}

static glm::mat4 FitCascade(const std::array<glm::vec3, 8>& corners, const glm::vec3 toSun) {
    glm::vec3 center(0.f);
    for (const glm::vec3& c: corners) {
        center += c;
    }
    center /= static_cast<float>(corners.size());

    float radius = 0.f;
    for (const glm::vec3& c: corners) {
        radius = std::max(radius, glm::distance(c, center));
    }
    radius = std::ceil(radius * 16.f) / 16.f;

    // fixed orientation, then snap the center to whole texels so moving the camera does not crawl the map
    const glm::mat4 view = glm::lookAt(glm::vec3(0.f), -toSun, glm::vec3(0.f, 1.f, 0.f));
    glm::vec3 lightCenter = view * glm::vec4(center, 1.f);
    const float texel = 2.f * radius / static_cast<float>(shaders::Shared::kCascadeSize);
    lightCenter.x = std::floor(lightCenter.x / texel) * texel;
    lightCenter.y = std::floor(lightCenter.y / texel) * texel;

    constexpr float kCasterReach = 100.f;
    return glm::ortho(lightCenter.x - radius, lightCenter.x + radius, lightCenter.y - radius, lightCenter.y + radius,
               -lightCenter.z - radius - kCasterReach, -lightCenter.z + radius) *
           view;
}

struct CascadeSettings {
    float distance = 50.f;
    // 0 spaces uniformly, 1 logarithmically
    float splitLambda = 0.85f;
    float overlap = 0.1f;
};

static shaders::Cascades ComputeCascades(const FlyCamera& camera, const glm::vec3 toSun, const CascadeSettings& settings) {
    const std::array<glm::vec4, 8> corners = camera.getFrustumCornersWorldSpace();
    const float nearPlane = camera.nearPlane();
    const float farPlane = camera.farPlane();
    shaders::Cascades cascades{ .overlap = settings.overlap };
    float previousEnd = nearPlane;
    for (int i = 0; i < shaders::Shared::kCascadeCount; i++) {
        const float fraction = static_cast<float>(i + 1) / shaders::Shared::kCascadeCount;
        const float uniformEnd = nearPlane + (settings.distance - nearPlane) * fraction;
        const float logEnd = nearPlane * std::pow(settings.distance / nearPlane, fraction);
        const float end = glm::mix(uniformEnd, logEnd, settings.splitLambda);
        // start inside the previous cascade so both cover the band the shader blends across
        const float start = i == 0 ? nearPlane : previousEnd * (1.f - settings.overlap);
        const float t0 = (start - nearPlane) / (farPlane - nearPlane);
        const float t1 = (end - nearPlane) / (farPlane - nearPlane);
        std::array<glm::vec3, 8> slice{};
        for (uint32_t edge = 0; edge < 4; edge++) {
            // reverse z puts the near corner at z = 1
            const glm::vec3 nearCorner = corners[edge * 2 + 1];
            const glm::vec3 farCorner = corners[edge * 2];
            slice[edge * 2] = glm::mix(nearCorner, farCorner, t0);
            slice[edge * 2 + 1] = glm::mix(nearCorner, farCorner, t1);
        }
        cascades.viewProj[i] = FitCascade(slice, toSun);
        previousEnd = end;
    }
    return cascades;
}

static void DrawWorldLine(const glm::vec4 worldStart, const glm::vec4 worldEnd, const glm::mat4& viewProj) {
    constexpr float kMinW = 0.01f;
    constexpr ImU32 kColor = IM_COL32(255, 220, 0, 255);
    const glm::vec4 start = viewProj * worldStart;
    const glm::vec4 end = viewProj * worldEnd;
    if (start.w < kMinW && end.w < kMinW) return;

    const auto clipBehindCamera = [](const glm::vec4& point, const glm::vec4& other) {
        return point.w >= kMinW ? point : glm::mix(point, other, (kMinW - point.w) / (other.w - point.w));
    };
    const auto toScreen = [](const glm::vec4& clip) {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        return ImVec2(viewport->Pos.x + (0.5f + 0.5f * clip.x / clip.w) * viewport->Size.x,
            viewport->Pos.y + (0.5f - 0.5f * clip.y / clip.w) * viewport->Size.y);
    };
    ImGui::GetBackgroundDrawList()->AddLine(toScreen(clipBehindCamera(start, end)), toScreen(clipBehindCamera(end, start)), kColor, 2.f);
}

static void DrawFrustum(const FlyCamera& camera, const glm::mat4& viewProj) {
    const std::array<glm::vec4, 8> corners = camera.getFrustumCornersWorldSpace();
    for (const size_t axisBit: { 1, 2, 4 }) {
        for (size_t corner = 0; corner < corners.size(); corner++) {
            if ((corner & axisBit) == 0) DrawWorldLine(corners[corner], corners[corner | axisBit], viewProj);
        }
    }
}

int main() {
    static const std::filesystem::path kDataDir = std::filesystem::path(MYTH_SAMPLE_NAME).concat("_data/");
    SDL_Window* sdlWindow = BuildSDLWindow(false);
    {
        const auto initialWindowSize = GetSDLWindowFramebufferSize(sdlWindow);
        Uint32 sdlExtensionCount = 0;
        const char* const* sdlExtensions = SDL_Vulkan_GetInstanceExtensions(&sdlExtensionCount);
        auto ctx =
            mythril::CTXBuilder{}
                .set_vulkan_cfg({
                    .app_name = "Cool App Name",
                    .engine_name = "Cool Engine Name",
                    .initialMaxTextureCount = 512,
                })
                .set_window_surface({
                    .instanceExtensions = std::span(sdlExtensions, sdlExtensionCount),
                    .createFunc = [sdlWindow](VkInstance instance) {
                        VkSurfaceKHR surface;
                        SDL_Vulkan_CreateSurface(sdlWindow, instance, nullptr, &surface);
                        return surface;
                    },
                    .destroyFunc = [](VkInstance instance, VkSurfaceKHR surface) {
                        SDL_Vulkan_DestroySurface(instance, surface, nullptr);
                    },
                })
                .with_default_swapchain({
                    .width = initialWindowSize.width,
                    .height = initialWindowSize.height,
                    .format = kSwapchainFormat,
                    .presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR,
                })
                .with_ImGui({
                    .format = kSwapchainFormat,
                    .windowInitFunction = [sdlWindow] {
                        ImGui_ImplSDL3_InitForVulkan(sdlWindow);
                    },
                    .windowDestroyFunction = [] {
                        ImGui_ImplSDL3_Shutdown();
                    },
                })
                .build();

        mythril::Shader sceneShader = ctx->createShader({
            .path = kDataDir / shaders::Scene::kSpirvFile,
            .debugName = "Scene Shader",
        });
        mythril::Shader shadowShader = ctx->createShader({
            .path = kDataDir / shaders::Shadow::kSpirvFile,
            .debugName = "Shadow Shader",
        });
        mythril::Shader visBufferShader = ctx->createShader({
            .path = kDataDir / shaders::VisBuffer::kSpirvFile,
            .debugName = "Vis Buffer Shader",
        });
        constexpr VkBool32 kAlphaTestOff = VK_FALSE;
        constexpr VkBool32 kAlphaTestOn = VK_TRUE;
        mythril::GraphicsPipeline visOpaquePipeline = ctx->createGraphicsPipeline({
            .vertexShader = { visBufferShader },
            .fragmentShader = { visBufferShader },
            .cull = mythril::CullMode::BACK,
            .specConstants = { mythril::SpecializationConstantEntry{ &kAlphaTestOff, sizeof(kAlphaTestOff), "kAlphaTest" } },
            .debugName = "Vis Opaque Pipeline",
        });
        mythril::GraphicsPipeline visMaskedPipeline = ctx->createGraphicsPipeline({
            .vertexShader = { visBufferShader },
            .fragmentShader = { visBufferShader },
            .cull = mythril::CullMode::OFF,
            .specConstants = { mythril::SpecializationConstantEntry{ &kAlphaTestOn, sizeof(kAlphaTestOn), "kAlphaTest" } },
            .debugName = "Vis Masked Pipeline",
        });
        mythril::GraphicsPipeline resolvePipeline = ctx->createGraphicsPipeline({
            .vertexShader = { sceneShader },
            .fragmentShader = { sceneShader },
            .debugName = "Resolve Pipeline",
        });
        mythril::Shader histogramShader = ctx->createShader({
            .path = kDataDir / shaders::Histogram::kSpirvFile,
            .debugName = "Histogram Shader",
        });
        mythril::ComputePipeline histogramPipeline = ctx->createComputePipeline({
            .shader = histogramShader.handle(),
            .debugName = "Histogram Pipeline",
        });
        mythril::Shader exposureShader = ctx->createShader({
            .path = kDataDir / shaders::Exposure::kSpirvFile,
            .debugName = "Exposure Shader",
        });
        mythril::ComputePipeline exposurePipeline = ctx->createComputePipeline({
            .shader = exposureShader.handle(),
            .debugName = "Exposure Pipeline",
        });
        mythril::Shader localGridShader = ctx->createShader({
            .path = kDataDir / shaders::LocalGrid::kSpirvFile,
            .debugName = "Local Grid Shader",
        });
        mythril::ComputePipeline localGridPipeline = ctx->createComputePipeline({
            .shader = localGridShader.handle(),
            .debugName = "Local Grid Pipeline",
        });
        mythril::Shader localBlurShader = ctx->createShader({
            .path = kDataDir / shaders::LocalBlur::kSpirvFile,
            .debugName = "Local Blur Shader",
        });
        mythril::ComputePipeline localBlurPipeline = ctx->createComputePipeline({
            .shader = localBlurShader.handle(),
            .debugName = "Local Blur Pipeline",
        });
        mythril::Shader tonemapShader = ctx->createShader({
            .path = kDataDir / shaders::Tonemap::kSpirvFile,
            .debugName = "Tonemap Shader",
        });
        mythril::GraphicsPipeline tonemapPipeline = ctx->createGraphicsPipeline({
            .vertexShader = { tonemapShader },
            .fragmentShader = { tonemapShader },
            .cull = mythril::CullMode::BACK,
            .debugName = "Tonemap Pipeline",
        });
        // the near two cascades render every frame and the far two take turns
        static_assert(shaders::Shared::kCascadeCount == 4);
        constexpr std::array<uint32_t, 3> kCascadeMasks = { 0b1111, 0b0111, 0b1011 };
        constexpr std::array<const char*, shaders::Shared::kCascadeCount> kCascadePassNames = { "cascade 0", "cascade 1", "cascade 2", "cascade 3" };
        mythril::GraphicsPipeline shadowPipeline = ctx->createGraphicsPipeline({
            .vertexShader = { shadowShader },
            .fragmentShader = { shadowShader },
            .cull = mythril::CullMode::BACK,
            .debugName = "Shadow Pipeline",
        });
        mythril::Shader frustumCullShader = ctx->createShader({
            .path = kDataDir / shaders::FrustumCull::kSpirvFile,
            .debugName = "Frustum Cull Shader",
        });
        mythril::ComputePipeline frustumCullPipeline = ctx->createComputePipeline({
            .shader = frustumCullShader.handle(),
            .debugName = "Frustum Cull Pipeline",
        });
        mythril::Shader clusterCullShader = ctx->createShader({
            .path = kDataDir / shaders::ClusterCull::kSpirvFile,
            .debugName = "Cluster Cull Shader",
        });
        mythril::ComputePipeline clusterCullPipeline = ctx->createComputePipeline({
            .shader = clusterCullShader.handle(),
            .debugName = "Cluster Cull Pipeline",
        });

        mythril::Sampler repeatSampler = ctx->createSampler({
            .magFilter = mythril::SamplerFilter::Linear,
            .minFilter = mythril::SamplerFilter::Linear,
            .mipMap = mythril::SamplerMipMap::Linear,
            .wrapU = mythril::SamplerWrap::Repeat,
            .wrapV = mythril::SamplerWrap::Repeat,
            .wrapW = mythril::SamplerWrap::Repeat,
            .debugName = "Repeat Sampler",
        });
        mythril::Sampler shadowSampler = ctx->createSampler({
            .wrapU = mythril::SamplerWrap::ClampEdge,
            .wrapV = mythril::SamplerWrap::ClampEdge,
            .depthCompareEnabled = true,
            .depthCompareOp = mythril::CompareOp::LessEqual,
            .debugName = "Shadow Sampler",
        });


        const auto loadStart = std::chrono::steady_clock::now();
        LoadedScene bistro = LoadScene(std::filesystem::path(MYTH_ASSET_ROOT) / "bistro/bistro-lights.gltf");
        SAMPLE_ASSERT_MSG(bistro.pointLights.size() <= shaders::Shared::kMaxPointLights, "{} point lights loaded, but there is a max of {} cluster masks!", bistro.pointLights.size(), shaders::Shared::kMaxPointLights);
        std::printf("loaded bistro in %.1fs: %zu vertices, %zu indices, %zu draws, %zu materials\n",
            std::chrono::duration<float>(std::chrono::steady_clock::now() - loadStart).count(),
            bistro.vertices.size(), bistro.indices.size(), bistro.draws.size(), bistro.materials.size());

        // lux, candela and nits throughout. the file's sun has intensity 0 and its emissive factors are 400x below the candela of the lamps they sit in
        constexpr float kSunIlluminance = 100000.f;
        constexpr float kEmissiveNits = 400.f;
        constexpr float kDayAmbientIlluminance = 1000.f;
        constexpr float kNightAmbientIlluminance = 0.05f;
        constexpr glm::vec3 kDaySkyColor = { 4600.f, 6200.f, 8500.f };
        constexpr glm::vec3 kNightSkyColor = { 0.01f, 0.015f, 0.03f };

        constexpr std::array kCategoryNames = { "Sun", "Point", "Emissive" };

        if (bistro.sun && bistro.sun->color == glm::vec3(0.f)) bistro.sun->color = glm::vec3(kSunIlluminance);
        for (shaders::Material& m: bistro.materials) m.emissiveFactor *= kEmissiveNits;
        const std::array<size_t, kCategoryNames.size()> categoryCounts = { bistro.sun ? 1u : 0u, bistro.pointLights.size(), bistro.emissiveDrawCount };

        std::array<bool, kCategoryNames.size()> categoryEnabled{};
        categoryEnabled.fill(true);
        categoryEnabled[static_cast<size_t>(LightCategory::Point)] = false;

        // SCENE DEFAULT SETTINGS
        bool ambientEnabled = true;
        bool lightCullingEnabled = true;
        bool texturesEnabled = false;
        float exposureCompensation = 1.f;
        float adaptToDarkSpeed = 1.5f;
        float adaptToBrightSpeed = 3.f;
        bool autoExposureEnabled = true;
        float manualEV100 = 15.f;
        float lowPercentile = 0.5f;
        float highPercentile = 0.95f;
        bool localExposureEnabled = false;
        bool showLocalExposure = false;
        float highlightContrast = 0.7f;
        float shadowContrast = 0.8f;
        float detailStrength = 1.f;
        bool agxEnabled = false;

        // + debug info for imgui
        constexpr std::array kDebugViewNames = { "Lit", "World position", "Normal", "UV", "Material index", "Cascade", "Cluster lights", "Triangles", "Cluster index", "Culling errors" };
        static_assert(kDebugViewNames.size() == shaders::Scene::kDebugViewCount);
        int debugView = shaders::Scene::kDebugViewLit;


        std::vector<std::byte> lightBytes;
        const auto gatherLights = [&] {
            const auto enabled = [&](LightCategory c) {
                return categoryEnabled[static_cast<size_t>(c)];
            };
            std::vector<shaders::PointLight> points;
            if (enabled(LightCategory::Point)) points = bistro.pointLights;
            const shaders::LightSources header{
                .sun = bistro.sun && enabled(LightCategory::Sun) ? *bistro.sun : shaders::DirectionalLight{},
                .pointCount = static_cast<uint32_t>(points.size()),
            };
            lightBytes.resize(sizeof(header) + points.size() * sizeof(shaders::PointLight));
            std::memcpy(lightBytes.data(), &header, sizeof(header));
            std::memcpy(lightBytes.data() + sizeof(header), points.data(), points.size() * sizeof(shaders::PointLight));
        };
        gatherLights();
        bool lightsChanged = false;
        const auto drawLightingWindow = [&] {
            ImGui::Begin("Lighting", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
            for (size_t i = 0; i < kCategoryNames.size(); i++) {
                char label[64];
                std::snprintf(label, sizeof(label), "%s (%zu)", kCategoryNames[i], categoryCounts[i]);
                if (ImGui::Checkbox(label, &categoryEnabled[i]) && i != static_cast<size_t>(LightCategory::Emissive)) {
                    gatherLights();
                    lightsChanged = true;
                }
            }
            ImGui::Checkbox("Ambient", &ambientEnabled);
            ImGui::Checkbox("Light culling", &lightCullingEnabled);
            ImGui::TextUnformatted("P: freeze culling camera");
            ImGui::Separator();
            ImGui::Checkbox("Textures", &texturesEnabled);
            ImGui::Separator();
            ImGui::Checkbox("Auto exposure", &autoExposureEnabled);
            if (autoExposureEnabled) {
                ImGui::SliderFloat("Exposure compensation", &exposureCompensation, -6.f, 6.f, "%.1f EV");
                ImGui::SliderFloat("Adapt to dark", &adaptToDarkSpeed, 0.1f, 10.f, "%.1f", ImGuiSliderFlags_Logarithmic);
                ImGui::SliderFloat("Adapt to bright", &adaptToBrightSpeed, 0.1f, 10.f, "%.1f", ImGuiSliderFlags_Logarithmic);
                ImGui::SliderFloat("Low percentile", &lowPercentile, 0.f, highPercentile, "%.2f");
                ImGui::SliderFloat("High percentile", &highPercentile, lowPercentile, 1.f, "%.2f");
            } else {
                ImGui::SliderFloat("EV100", &manualEV100, -2.f, 18.f, "%.1f");
            }
            ImGui::Separator();
            ImGui::Checkbox("Local exposure", &localExposureEnabled);
            if (localExposureEnabled) {
                ImGui::SliderFloat("Highlight contrast", &highlightContrast, 0.f, 1.f, "%.2f");
                ImGui::SliderFloat("Shadow contrast", &shadowContrast, 0.f, 1.f, "%.2f");
                ImGui::SliderFloat("Detail strength", &detailStrength, 0.f, 2.f, "%.2f");
                ImGui::Checkbox("Show local exposure", &showLocalExposure);
            }
            ImGui::Separator();
            ImGui::Checkbox("AgX tonemap", &agxEnabled);
            ImGui::Combo("Debug view", &debugView, kDebugViewNames.data(), kDebugViewNames.size());
            ImGui::Text("%zu active point lights", (lightBytes.size() - sizeof(shaders::LightSources)) / sizeof(shaders::PointLight));
            ImGui::End();
        };

        mythril::RenderGraph graph(*ctx);
        constexpr float kReverseZFarDepth = 0.f;

        constexpr uint32_t kFallbackColor = 0xFFFFFFFFu;
        constexpr uint32_t kFallbackNormal = 0xFFFF8080u;
        std::vector<mythril::GraphTexture> sampledTextures = {
            graph.createPersistentTexture({ .dimension = { 1, 1 }, .format = VK_FORMAT_R8G8B8A8_UNORM, .initialData = kFallbackColor, .debugName = "Bistro White" }),
            graph.createPersistentTexture({ .dimension = { 1, 1 }, .format = VK_FORMAT_R8G8B8A8_UNORM, .initialData = kFallbackNormal, .debugName = "Bistro Flat Normal" }),
        };
        std::vector<shaders::Material> materials = bistro.materials;
        std::vector<std::vector<std::pair<size_t, MaterialTexture>>> imageUsers;
        for (size_t i = 0; i < materials.size(); i++) {
            for (size_t t = 0; t < bistro.materialImages[i].size(); t++) {
                const auto texture = static_cast<MaterialTexture>(t);
                TextureSlotOf(materials[i], texture) = graph.exportTexture(sampledTextures[texture == MaterialTexture::Normal ? 1 : 0]);
                if (const int32_t image = bistro.materialImages[i][t]; image != kNoImage) {
                    if (imageUsers.size() <= static_cast<size_t>(image)) imageUsers.resize(image + 1);
                    imageUsers[image].emplace_back(i, texture);
                }
            }
        }
        std::vector<shaders::Material> untexturedMaterials = materials;
        for (shaders::Material& m: untexturedMaterials) {
            m.baseColorFactor = glm::vec4(1.f);
            m.specularFactor = glm::vec3(0.04f);
            m.glossinessFactor = 0.5f;
        }
        // but all the loaded data into some buffers
        std::vector<TextureRequest> textureRequests = std::move(bistro.textures);
        std::optional<TextureStreamer> streamer;
        std::chrono::steady_clock::time_point streamStart;
        const mythril::GraphBuffer rgVertices = graph.createBuffer({ .initialData = bistro.vertices, .debugName = "Bistro Vertices" });
        std::vector<mythril::GPU::float3> positions(bistro.vertices.size());
        std::ranges::transform(bistro.vertices, positions.begin(), &shaders::Vertex::position);
        const mythril::GraphBuffer rgPositions = graph.createBuffer({ .initialData = positions, .debugName = "Bistro Positions" });
        const mythril::GraphBuffer rgIndices = graph.createBuffer({ .initialData = bistro.indices, .debugName = "Bistro Indices" });
        const mythril::GraphBuffer rgDraws = graph.createBuffer({ .initialData = bistro.draws, .debugName = "Bistro Draws" });
        const mythril::GraphBuffer rgMaterials = graph.createBuffer({ .initialData = materials, .debugName = "Bistro Materials" });
        const mythril::GraphBuffer rgUntexturedMaterials = graph.createBuffer({ .initialData = untexturedMaterials, .debugName = "Bistro Untextured Materials" });
        const mythril::GraphBuffer rgCommands = graph.createBuffer({ .initialData = bistro.commands, .debugName = "Bistro Indirect Commands" });
        const size_t maxLightBytes = sizeof(shaders::LightSources) + bistro.pointLights.size() * sizeof(shaders::PointLight);
        const mythril::GraphBuffer rgLights = graph.createBuffer({ .size = maxLightBytes, .initialData = lightBytes, .debugName = "Bistro Lights" });
        const uint32_t opaqueCount = bistro.opaqueCommandCount;
        const mythril::GraphBuffer rgBounds = graph.createBuffer({ .initialData = bistro.bounds, .debugName = "Bistro Draw Bounds" });
        const uint32_t drawCount = static_cast<uint32_t>(bistro.commands.size());
        // the scene's list, then one list per cascade
        const mythril::GraphBuffer rgCulledCommands = graph.createBuffer({
            .size = (1 + shaders::Shared::kCascadeCount) * drawCount * sizeof(VkDrawIndexedIndirectCommand),
            .debugName = "Culled Indirect Commands",
        });

        const glm::vec3 forward = bistro.startingCameraForward;
        FlyCamera camera(sdlWindow, bistro.startingCameraPosition, { .yaw = glm::degrees(std::atan2(forward.z, forward.x)), .pitch = glm::degrees(std::asin(glm::clamp(forward.y, -1.f, 1.f))), .farPlane = 500.f, .reverseDepth = true });
        std::optional<FlyCamera> frozenCamera;

        CascadeSettings cascadeSettings;
        bool cacheFarCascades = true;
        bool shadowsEnabled = true;
        bool cascadesDirty = true;
        shaders::Cascades cascadeState{};
        const mythril::GraphBuffer rgCascades = graph.createBuffer({ .size = sizeof(shaders::Cascades), .debugName = "Cascades" });
        const mythril::GraphBuffer rgClusterGrid = graph.createBuffer({
            .size = sizeof(shaders::ClusterGrid),
            .debugName = "Cluster Grid",
        });

        // metered range in log2 nits, wide enough for a moonless night and the sun's disc
        constexpr float kHistogramMinLog2 = -10.f;
        constexpr float kHistogramLog2Range = 32.f;
        constexpr std::array<uint32_t, shaders::Histogram::kBinCount> zeroBins{};
        const mythril::GraphBuffer rgHistogram = graph.createBuffer({ .initialData = zeroBins, .debugName = "Luminance Histogram" });
        // starts at sunny 16 so the first frames do not overflow fp16 before the meter catches up
        constexpr float kInitialExposure = 1.f / (1.2f * 32768.f);
        constexpr shaders::ExposureState initialExposure{ .exposure = kInitialExposure, .preExposure = kInitialExposure };
        const mythril::GraphBuffer rgExposure = graph.createBuffer({ .initialData = initialExposure, .debugName = "Exposure" });
        constexpr size_t kLocalGridBytes = static_cast<size_t>(kLocalGridMaxCells) * kLocalGridMaxCells * shaders::Shared::kLocalSliceCount * sizeof(glm::vec2);
        const mythril::GraphBuffer rgLocalGrid = graph.createBuffer({ .size = kLocalGridBytes, .debugName = "Local Exposure Grid" });
        const mythril::GraphBuffer rgLocalGridBlurred = graph.createBuffer({ .size = kLocalGridBytes, .debugName = "Local Exposure Grid Blurred" });

        const mythril::GraphTexture rgColorTarget = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_B10G11R11_UFLOAT_PACK32,
            .debugName = "Color Texture",
        });
        const mythril::GraphTexture rgEmissionTarget = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_B10G11R11_UFLOAT_PACK32,
            .debugName = "Emission Texture",
        });
        const mythril::GraphTexture rgVisBuffer = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_R32G32_UINT,
            .debugName = "Vis Buffer",
        });
        const mythril::GraphTexture rgDepthTarget = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_D32_SFLOAT,
            .debugName = "Depth Texture",
        });
        const mythril::GraphTexture cascadeTexture = graph.createPersistentTexture({
            .dimension = { shaders::Shared::kCascadeSize, shaders::Shared::kCascadeSize },
            .format = VK_FORMAT_D16_UNORM,
            .numLayers = shaders::Shared::kCascadeCount,
            .debugName = "Sun Cascades",
        });
        const mythril::TextureHandle cascades = graph.exportTexture(cascadeTexture);
        std::array<mythril::TextureHandle, shaders::Shared::kCascadeCount> cascadeLayerViews;
        for (uint32_t i = 0; i < cascadeLayerViews.size(); i++) {
            const mythril::TextureViewKey key = ctx->createTextureView(cascades, { .type = VK_IMAGE_VIEW_TYPE_2D, .layer = i, .debugName = "Sun Cascade Layer" });
            cascadeLayerViews[i] = ctx->getTextureViewHandle(cascades, key);
        }
        bool showCascadeLayers = false;
        const auto drawShadowWindow = [&] {
            ImGui::Begin("Shadows", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
            cascadesDirty |= ImGui::Checkbox("Enabled", &shadowsEnabled);
            cascadesDirty |= ImGui::SliderFloat("Shadow distance", &cascadeSettings.distance, 10.f, camera.farPlane(), "%.0f m", ImGuiSliderFlags_Logarithmic);
            cascadesDirty |= ImGui::SliderFloat("Split quality", &cascadeSettings.splitLambda, 0.f, 1.f, "%.2f");
            cascadesDirty |= ImGui::SliderFloat("Cascade overlap", &cascadeSettings.overlap, 0.f, 0.5f, "%.2f");
            ImGui::Checkbox("Cache far cascades", &cacheFarCascades);
            bool showCascades = debugView == shaders::Scene::kDebugViewCascade;
            if (ImGui::Checkbox("Show cascades", &showCascades))
                debugView = showCascades ? (int)shaders::Scene::kDebugViewCascade : (int)shaders::Scene::kDebugViewLit;
            ImGui::Checkbox("Show cascade layers", &showCascadeLayers);
            if (showCascadeLayers) {
                for (uint32_t i = 0; i < cascadeLayerViews.size(); i++) {
                    if (i % 2 == 1) ImGui::SameLine();
                    ImGui::Image(cascadeLayerViews[i], { 256, 256 });
                }
            }
            ImGui::End();
        };

        struct FrustumCullPass {
            mythril::ComputePipelineHandle pipeline;
            shaders::FrustumCullPushConstant push{};
        };
        struct ClusterCullPass {
            mythril::ComputePipelineHandle pipeline;
            shaders::ClusterCullPushConstant push{};
        };
        struct CascadePass {
            mythril::GraphicsPipelineHandle shadowPipeline;
            mythril::GraphBuffer indices;
            mythril::GraphBuffer commands;
            VkDeviceSize commandOffset = 0;
            uint32_t opaqueCount = 0;
            shaders::ShadowPushConstant push{};
        };

        struct VisBufferPass {
            mythril::GraphicsPipelineHandle opaquePipeline;
            mythril::GraphicsPipelineHandle maskedPipeline;
            mythril::GraphBuffer indices;
            mythril::GraphBuffer commands;
            uint32_t opaqueCount = 0;
            uint32_t twoSidedCount = 0;
            shaders::VisBufferPushConstant push{};
        };
        struct ResolvePass {
            mythril::GraphicsPipelineHandle pipeline;
            mythril::GraphTexture visBuffer;
            shaders::ScenePushConstant push{};
        };
        struct StreamedImage {
            mythril::GraphTexture texture;
            DecodedImage image;
        };
        constexpr size_t kStreamTopMipBytesPerFrame = 32ull << 20;
        std::vector<StreamedImage> arrived;
        const auto streamTextures = [&] {
            for (DecodedImage& image: streamer->take(kStreamTopMipBytesPerFrame)) {
                const mythril::GraphTexture texture = graph.createPersistentTexture({
                    .dimension = { image.width, image.height },
                    .format = image.format,
                    .numMipLevels = sample::CalcNumMipLevels(image.width, image.height),
                    .debugName = image.name,
                });
                for (const auto& [material, slot]: imageUsers[image.imageIndex])
                    TextureSlotOf(materials[material], slot) = graph.exportTexture(texture);
                sampledTextures.push_back(texture);
                arrived.push_back({ texture, std::move(image) });
            }
        };

        const auto buildGraph = [&](const float deltaTime) {
            if (!arrived.empty()) {
                graph.addTransferPass("stream_upload", [&](mythril::TransferBuilder& b) {
                    for (const StreamedImage& s: arrived)
                        b.upload(s.texture, s.image.pixels);
                    b.update(rgMaterials, materials);
                });
                graph.addTransferPass("stream_mips", [&](mythril::TransferBuilder& b) {
                    for (const StreamedImage& s: arrived)
                        b.generateMipmaps(s.texture);
                });
            }
            if (lightsChanged)
                graph.addTransferPass("light_update", [&](mythril::TransferBuilder& b) {
                    b.update(rgLights, lightBytes);
                });
            lightsChanged = false;

            const uint32_t cascadeSchedule = (cacheFarCascades && !cascadesDirty) ? (1 + ctx->getCurrentFrameNumber() % 2) : 0;
            const uint32_t cascadeMask = shadowsEnabled ? kCascadeMasks[cascadeSchedule] : 0u;
            cascadesDirty = false;
            // a layer that is not rendered this frame keeps the matrix it was rendered with
            const FlyCamera& cullCamera = frozenCamera ? *frozenCamera : camera;
            shaders::Cascades nextCascades = ComputeCascades(cullCamera, bistro.sun->direction, cascadeSettings);
            for (uint32_t i = 0; i < shaders::Shared::kCascadeCount; i++) {
                if ((cascadeMask & (1u << i)) == 0) nextCascades.viewProj[i] = cascadeState.viewProj[i];
            }
            cascadeState = nextCascades;
            const glm::mat4 viewProj = camera.projection() * camera.view();
            const glm::mat4 cullProjection = cullCamera.projection();
            const glm::mat4 cullViewProj = cullProjection * cullCamera.view();
            graph.addTransferPass("cascade_update", [&](mythril::TransferBuilder& b) {
                b.update(rgCascades, cascadeState);
            });
            graph.addTransferPass("cluster_grid_update", [&](mythril::TransferBuilder& b) {
                b.update(rgClusterGrid, cullViewProj);
            });
            graph.addComputePass<ClusterCullPass>("cluster_cull", [&](mythril::ComputePassBuilder& b, ClusterCullPass& d) {
                b.dependency(rgLights, mythril::BufferAccess::ShaderRead);
                b.dependency(rgClusterGrid, mythril::BufferAccess::ShaderWrite);
                d = {
                    .pipeline = clusterCullPipeline.handle(),
                    .push = {
                        .view = cullCamera.view(),
                        .lights = b.gpuAddress(rgLights),
                        .pointLights = b.gpuAddress(rgLights, sizeof(shaders::LightSources)),
                        .grid = b.gpuAddress(rgClusterGrid),
                        .tanHalfFov = 1.f / glm::vec2(cullProjection[0][0], cullProjection[1][1]),
                    },
                };
            },
                [](const ClusterCullPass& d, mythril::ComputeCmd& cmd) {
                    cmd.cmdBindComputePipeline(d.pipeline);
                    cmd.cmdPushConstants(d.push);
                    cmd.cmdDispatchThreadGroup(sample::GroupsFor({ .width = shaders::Shared::kClusterCount }, shaders::ClusterCull::kThreadGroupSize));
                });

            graph.addComputePass<FrustumCullPass>("frustum_cull", [&](mythril::ComputePassBuilder& b, FrustumCullPass& d) {
                b.dependency(rgCascades, mythril::BufferAccess::ShaderRead);
                b.dependency(rgBounds, mythril::BufferAccess::ShaderRead);
                b.dependency(rgCommands, mythril::BufferAccess::ShaderRead);
                b.dependency(rgCulledCommands, mythril::BufferAccess::ShaderWrite);
                d = {
                    .pipeline = frustumCullPipeline.handle(),
                    .push = {
                        .viewProj = cullViewProj,
                        .cascades = b.gpuAddress(rgCascades),
                        .bounds = b.gpuAddress(rgBounds),
                        .commands = b.gpuAddress(rgCommands),
                        .culled = b.gpuAddress(rgCulledCommands),
                        .drawCount = drawCount,
                        .opaqueCount = opaqueCount,
                        .cascadeMask = cascadeMask,
                    },
                };
            },
                [](const FrustumCullPass& d, mythril::ComputeCmd& cmd) {
                    cmd.cmdBindComputePipeline(d.pipeline);
                    cmd.cmdPushConstants(d.push);
                    cmd.cmdDispatchThreadGroup(sample::GroupsFor({ d.push.drawCount }, shaders::FrustumCull::kThreadGroupSize));
                });
            for (uint32_t i = 0; i < shaders::Shared::kCascadeCount; i++) {
                if ((cascadeMask & (1u << i)) == 0) continue;
                graph.addGraphicsPass<CascadePass>(kCascadePassNames[i], [&](mythril::GraphicsPassBuilder& b, CascadePass& d) {
                    mythril::TextureDesc layer(cascadeTexture);
                    layer.baseLayer = i;
                    b.attachment(layer, {
                        .clearValue = mythril::ClearValue::depth(1.f, 0),
                        .loadOp = mythril::LoadOp::CLEAR,
                        .storeOp = mythril::StoreOp::STORE,
                    });
                    b.dependency(rgCascades, mythril::BufferAccess::ShaderRead);
                    b.dependency(rgPositions, mythril::BufferAccess::ShaderRead);
                    b.dependency(rgDraws, mythril::BufferAccess::ShaderRead);
                    b.dependency(rgIndices, mythril::BufferAccess::IndexRead);
                    b.dependency(rgCulledCommands, mythril::BufferAccess::IndirectRead);
                    d = {
                        .shadowPipeline = shadowPipeline.handle(),
                        .indices = rgIndices,
                        .commands = rgCulledCommands,
                        .commandOffset = (i + 1) * drawCount * sizeof(VkDrawIndexedIndirectCommand),
                        .opaqueCount = opaqueCount,
                        .push = {
                            .cascades = b.gpuAddress(rgCascades),
                            .positions = b.gpuAddress(rgPositions),
                            .draws = b.gpuAddress(rgDraws),
                            .cascade = i,
                        },
                    };
                },
                    [](const CascadePass& d, mythril::GraphicsCmd& cmd) {
                        cmd.cmdBindDepthState({ mythril::CompareOp::Less, true });
                        cmd.cmdBindIndexBuffer(d.indices);
                        cmd.cmdBindGraphicsPipeline(d.shadowPipeline);
                        cmd.cmdPushConstants(d.push);
                        cmd.cmdDrawIndexedIndirect(d.commands, d.commandOffset, d.opaqueCount);
                    });
            }

            const bool lit = debugView == shaders::Scene::kDebugViewLit;
            const mythril::GraphBuffer rgActiveMaterials = texturesEnabled ? rgMaterials : rgUntexturedMaterials;
            graph.addGraphicsPass<VisBufferPass>("vis_buffer", [&](mythril::GraphicsPassBuilder& b, VisBufferPass& d) {
                b.attachment(rgVisBuffer, {
                    .clearValue = mythril::ClearValue::color(0.f, 0.f, 0.f, 0.f),
                    .loadOp = mythril::LoadOp::CLEAR,
                    .storeOp = mythril::StoreOp::STORE,
                });
                b.attachment(rgDepthTarget, {
                    .clearValue = mythril::ClearValue::depth(kReverseZFarDepth, 0),
                    .loadOp = mythril::LoadOp::CLEAR,
                });
                b.dependency(rgVertices, mythril::BufferAccess::ShaderRead);
                b.dependency(rgIndices, mythril::BufferAccess::IndexRead);
                b.dependency(rgDraws, mythril::BufferAccess::ShaderRead);
                b.dependency(rgActiveMaterials, mythril::BufferAccess::ShaderRead);
                b.dependency(sampledTextures, mythril::TextureAccess::Sampled);
                b.dependency(rgCulledCommands, mythril::BufferAccess::IndirectRead);
                d = {
                    .opaquePipeline = visOpaquePipeline.handle(),
                    .maskedPipeline = visMaskedPipeline.handle(),
                    .indices = rgIndices,
                    .commands = rgCulledCommands,
                    .opaqueCount = opaqueCount,
                    .twoSidedCount = drawCount - opaqueCount,
                    .push = {
                        .viewProj = viewProj,
                        .vertices = b.gpuAddress(rgVertices),
                        .draws = b.gpuAddress(rgDraws),
                        .materials = b.gpuAddress(rgActiveMaterials),
                        .linearSampler = repeatSampler,
                    },
                };
            },
                [](const VisBufferPass& d, mythril::GraphicsCmd& cmd) {
                    cmd.cmdBindDepthState({ mythril::CompareOp::Greater, true });
                    cmd.cmdBindIndexBuffer(d.indices);
                    cmd.cmdBindGraphicsPipeline(d.opaquePipeline);
                    cmd.cmdPushConstants(d.push);
                    cmd.cmdDrawIndexedIndirect(d.commands, 0, d.opaqueCount);

                    cmd.cmdBindGraphicsPipeline(d.maskedPipeline);
                    cmd.cmdPushConstants(d.push);
                    cmd.cmdDrawIndexedIndirect(d.commands, d.opaqueCount * sizeof(VkDrawIndexedIndirectCommand), d.twoSidedCount);
                });
            graph.addGraphicsPass<ResolvePass>("resolve", [&](mythril::GraphicsPassBuilder& b, ResolvePass& d) {
                const bool day = categoryEnabled[static_cast<size_t>(LightCategory::Sun)];
                b.attachment(rgColorTarget, {
                    .loadOp = mythril::LoadOp::DONT_CARE,
                    .storeOp = mythril::StoreOp::STORE,
                });
                b.attachment(rgEmissionTarget, {
                    .loadOp = mythril::LoadOp::DONT_CARE,
                    .storeOp = mythril::StoreOp::STORE,
                });
                b.dependency(rgVisBuffer, mythril::TextureAccess::Sampled);
                b.dependency(rgVertices, mythril::BufferAccess::ShaderRead);
                b.dependency(rgIndices, mythril::BufferAccess::ShaderRead);
                b.dependency(rgDraws, mythril::BufferAccess::ShaderRead);
                b.dependency(rgActiveMaterials, mythril::BufferAccess::ShaderRead);
                b.dependency(sampledTextures, mythril::TextureAccess::Sampled);
                b.dependency(rgLights, mythril::BufferAccess::ShaderRead);
                b.dependency(rgClusterGrid, mythril::BufferAccess::ShaderRead);
                b.dependency(rgCascades, mythril::BufferAccess::ShaderRead);
                b.dependency(cascadeTexture, mythril::TextureAccess::Sampled);
                b.dependency(rgExposure, mythril::BufferAccess::ShaderRead);
                d = {
                    .pipeline = resolvePipeline.handle(),
                    .visBuffer = rgVisBuffer,
                    .push = {
                        .viewProj = viewProj,
                        .cameraPos = camera.position(),
                        .ambient = ambientEnabled ? (day ? kDayAmbientIlluminance : kNightAmbientIlluminance) : 0.f,
                        .vertices = b.gpuAddress(rgVertices),
                        .indices = b.gpuAddress(rgIndices),
                        .draws = b.gpuAddress(rgDraws),
                        .materials = b.gpuAddress(rgActiveMaterials),
                        .linearSampler = repeatSampler,
                        .lights = b.gpuAddress(rgLights),
                        .pointLights = b.gpuAddress(rgLights, sizeof(shaders::LightSources)),
                        .clusterGrid = b.gpuAddress(rgClusterGrid),
                        .cascades = b.gpuAddress(rgCascades),
                        .shadowMap = graph.exportTexture(cascadeTexture),
                        .shadowSampler = shadowSampler,
                        .exposure = b.gpuAddress(rgExposure),
                        .skyColor = day ? kDaySkyColor : kNightSkyColor,
                        .debugView = static_cast<uint32_t>(debugView),
                        .shadowsEnabled = shadowsEnabled ? 1u : 0u,
                        .lightCullingEnabled = lightCullingEnabled ? 1u : 0u,
                    },
                };
            },
                [](const ResolvePass& d, mythril::GraphicsCmd& cmd) {
                    cmd.cmdBindGraphicsPipeline(d.pipeline);
                    shaders::ScenePushConstant push = d.push;
                    push.visBuffer = cmd.texture(d.visBuffer);
                    cmd.cmdPushConstants(push);
                    cmd.cmdDraw(3);
                });

            const float emissionScale = categoryEnabled[static_cast<size_t>(LightCategory::Emissive)] ? 1.f : 0.f;
            // debug views write display values, metering them would throw the exposure off for when lit comes back
            const bool localExposure = lit && localExposureEnabled;
            if (lit && autoExposureEnabled) {
                struct HistogramPass {
                    mythril::ComputePipelineHandle pipeline;
                    mythril::GraphTexture hdr;
                    mythril::GraphTexture emission;
                    shaders::HistogramPushConstant push{};
                };
                graph.addComputePass<HistogramPass>("histogram", [&](mythril::ComputePassBuilder& b, HistogramPass& d) {
                    b.dependency(rgColorTarget, mythril::TextureAccess::Sampled);
                    b.dependency(rgEmissionTarget, mythril::TextureAccess::Sampled);
                    b.dependency(rgHistogram, mythril::BufferAccess::ShaderReadWrite);
                    b.dependency(rgExposure, mythril::BufferAccess::ShaderRead);
                    d = {
                        .pipeline = histogramPipeline.handle(),
                        .hdr = rgColorTarget,
                        .emission = rgEmissionTarget,
                        .push = {
                            .bins = b.gpuAddress(rgHistogram),
                            .exposure = b.gpuAddress(rgExposure),
                            .emissionScale = emissionScale,
                            .minLog2 = kHistogramMinLog2,
                            .invLog2Range = 1.f / kHistogramLog2Range,
                        },
                    };
                },
                    [](const HistogramPass& d, mythril::ComputeCmd& cmd) {
                        cmd.cmdBindComputePipeline(d.pipeline);
                        const mythril::ResolvedTexture hdr = cmd.texture(d.hdr);
                        shaders::HistogramPushConstant push = d.push;
                        push.hdrTexture = hdr;
                        push.emissionTexture = cmd.texture(d.emission);
                        cmd.cmdPushConstants(push);
                        cmd.cmdDispatchThreadGroup(sample::GroupsFor({ hdr.dimensions.width, hdr.dimensions.height }, shaders::Histogram::kThreadGroupSize));
                    });
            }
            if (lit) {
                struct ExposurePass {
                    mythril::ComputePipelineHandle pipeline;
                    shaders::ExposurePushConstant push{};
                };
                graph.addComputePass<ExposurePass>("exposure", [&](mythril::ComputePassBuilder& b, ExposurePass& d) {
                    b.dependency(rgHistogram, mythril::BufferAccess::ShaderReadWrite);
                    b.dependency(rgExposure, mythril::BufferAccess::ShaderReadWrite);
                    d = {
                        .pipeline = exposurePipeline.handle(),
                        .push = {
                            .bins = b.gpuAddress(rgHistogram),
                            .exposure = b.gpuAddress(rgExposure),
                            .minLog2 = kHistogramMinLog2,
                            .log2Range = kHistogramLog2Range,
                            .lowPercentile = lowPercentile,
                            .highPercentile = highPercentile,
                            .compensationEV = exposureCompensation,
                            .speedUp = adaptToDarkSpeed,
                            .speedDown = adaptToBrightSpeed,
                            .deltaTime = deltaTime,
                            // Lagarde's saturation based exposure, 1.2 is 78 / (100 * 0.65)
                            .manualExposure = autoExposureEnabled ? 0.f : 1.f / (1.2f * std::exp2(manualEV100)),
                        },
                    };
                },
                    [](const ExposurePass& d, mythril::ComputeCmd& cmd) {
                        cmd.cmdBindComputePipeline(d.pipeline);
                        cmd.cmdPushConstants(d.push);
                        cmd.cmdDispatchThreadGroup({ 1, 1 });
                    });
            }
            if (localExposure) {
                struct LocalGridPass {
                    mythril::ComputePipelineHandle pipeline;
                    mythril::GraphTexture hdr;
                    mythril::GraphTexture emission;
                    shaders::LocalGridPushConstant push{};
                };
                graph.addComputePass<LocalGridPass>("local_grid", [&](mythril::ComputePassBuilder& b, LocalGridPass& d) {
                    b.dependency(rgColorTarget, mythril::TextureAccess::Sampled);
                    b.dependency(rgEmissionTarget, mythril::TextureAccess::Sampled);
                    b.dependency(rgExposure, mythril::BufferAccess::ShaderRead);
                    b.dependency(rgLocalGrid, mythril::BufferAccess::ShaderWrite);
                    d = {
                        .pipeline = localGridPipeline.handle(),
                        .hdr = rgColorTarget,
                        .emission = rgEmissionTarget,
                        .push = { .grid = b.gpuAddress(rgLocalGrid), .exposure = b.gpuAddress(rgExposure), .emissionScale = emissionScale },
                    };
                },
                    [](const LocalGridPass& d, mythril::ComputeCmd& cmd) {
                        cmd.cmdBindComputePipeline(d.pipeline);
                        const mythril::ResolvedTexture hdr = cmd.texture(d.hdr);
                        const LocalGridLayout layout = LocalGridLayoutFor(hdr.dimensions);
                        shaders::LocalGridPushConstant push = d.push;
                        push.hdrTexture = hdr;
                        push.emissionTexture = cmd.texture(d.emission);
                        push.gridWidth = layout.width;
                        push.gridHeight = layout.height;
                        push.cellSize = layout.cellSize;
                        cmd.cmdPushConstants(push);
                        cmd.cmdDispatchThreadGroup({ layout.width, layout.height, 1 });
                    });
                struct LocalBlurPass {
                    mythril::ComputePipelineHandle pipeline;
                    mythril::GraphTexture hdr;
                    shaders::LocalBlurPushConstant push{};
                };
                graph.addComputePass<LocalBlurPass>("local_blur", [&](mythril::ComputePassBuilder& b, LocalBlurPass& d) {
                    // only for its size, which sets the grid layout
                    b.dependency(rgColorTarget, mythril::TextureAccess::Sampled);
                    b.dependency(rgLocalGrid, mythril::BufferAccess::ShaderRead);
                    b.dependency(rgLocalGridBlurred, mythril::BufferAccess::ShaderWrite);
                    d = {
                        .pipeline = localBlurPipeline.handle(),
                        .hdr = rgColorTarget,
                        .push = { .source = b.gpuAddress(rgLocalGrid), .destination = b.gpuAddress(rgLocalGridBlurred) },
                    };
                },
                    [](const LocalBlurPass& d, mythril::ComputeCmd& cmd) {
                        cmd.cmdBindComputePipeline(d.pipeline);
                        const LocalGridLayout layout = LocalGridLayoutFor(cmd.texture(d.hdr).dimensions);
                        shaders::LocalBlurPushConstant push = d.push;
                        push.gridWidth = layout.width;
                        push.gridHeight = layout.height;
                        cmd.cmdPushConstants(push);
                        cmd.cmdDispatchThreadGroup(sample::GroupsFor({ layout.width * layout.height * shaders::Shared::kLocalSliceCount }, shaders::LocalBlur::kThreadGroupSize));
                    });
            }
            struct TonemapPass {
                mythril::GraphicsPipelineHandle pipeline;
                mythril::GraphTexture hdr;
                mythril::GraphTexture emission;
                shaders::TonemapPushConstant push{};
            };
            graph.addGraphicsPass<TonemapPass>("tonemap", [&](mythril::GraphicsPassBuilder& b, TonemapPass& d) {
                b.attachment(graph.backBuffer(), {
                    .loadOp = mythril::LoadOp::DONT_CARE,
                    .storeOp = mythril::StoreOp::STORE,
                });
                b.dependency(rgColorTarget, mythril::TextureAccess::Sampled);
                b.dependency(rgEmissionTarget, mythril::TextureAccess::Sampled);
                b.dependency(rgExposure, mythril::BufferAccess::ShaderRead);
                if (localExposure) b.dependency(rgLocalGridBlurred, mythril::BufferAccess::ShaderRead);
                uint32_t flags = 0;
                if (!lit) flags |= shaders::Tonemap::kFlagPassthrough;
                if (agxEnabled) flags |= shaders::Tonemap::kFlagAgx;
                if (localExposure) flags |= shaders::Tonemap::kFlagLocalExposure;
                if (localExposure && showLocalExposure) flags |= shaders::Tonemap::kFlagShowLocalExposure;
                d = {
                    .pipeline = tonemapPipeline.handle(),
                    .hdr = rgColorTarget,
                    .emission = rgEmissionTarget,
                    .push = {
                        .exposure = b.gpuAddress(rgExposure),
                        .localGrid = localExposure ? b.gpuAddress(rgLocalGridBlurred) : mythril::DeviceAddress{},
                        .emissionScale = emissionScale,
                        .flags = flags,
                        .highlightContrast = highlightContrast,
                        .shadowContrast = shadowContrast,
                        .detailStrength = detailStrength,
                    },
                };
            },
                [](const TonemapPass& d, mythril::GraphicsCmd& cmd) {
                    cmd.cmdBindGraphicsPipeline(d.pipeline);
                    const mythril::ResolvedTexture hdr = cmd.texture(d.hdr);
                    const LocalGridLayout layout = LocalGridLayoutFor(hdr.dimensions);
                    shaders::TonemapPushConstant push = d.push;
                    push.hdrTexture = hdr;
                    push.emissionTexture = cmd.texture(d.emission);
                    push.gridWidth = layout.width;
                    push.gridHeight = layout.height;
                    push.cellSize = layout.cellSize;
                    cmd.cmdPushConstants(push);
                    cmd.cmdDraw(3);
                });
            graph.addGraphicsPass("gui", [&](mythril::GraphicsPassBuilder& b, mythril::NoPassData&) {
                b.attachment(graph.backBuffer(), {
                    .loadOp = mythril::LoadOp::LOAD,
                    .storeOp = mythril::StoreOp::STORE,
                });
                if (showCascadeLayers) b.dependency(cascadeTexture, mythril::TextureAccess::Sampled);
            },
                [](const mythril::NoPassData&, mythril::GraphicsCmd& cmd) {
                    cmd.cmdDrawImGui();
                });
        };

        GpuTimeline gpuTimeline{
            .pool = CreateGpuTimelinePool(*ctx),
        };
        const auto toggleFrozenCamera = [&] {
            if (frozenCamera)
                frozenCamera.reset();
            else
                frozenCamera = camera;
        };

        auto lastTime = std::chrono::steady_clock::now();
        bool quit = false;
        while (!quit) {
            const auto now = std::chrono::steady_clock::now();
            const float deltaTime = std::chrono::duration<float>(now - lastTime).count();
            lastTime = now;

            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                ImGui_ImplSDL3_ProcessEvent(&e);
                camera.handleEvent(e);
                if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_P) toggleFrozenCamera();
                if (e.type == SDL_EVENT_QUIT) quit = true;
            }

            {
                camera.updateMovement(deltaTime);
                const auto [width, height] = GetSDLWindowFramebufferSize(sdlWindow);
                const float aspectRatio = static_cast<float>(width) / static_cast<float>(height);
                camera.updateWindow(aspectRatio);
            }

            ImGui_ImplVulkan_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            drawLightingWindow();
            drawShadowWindow();
            if (frozenCamera) DrawFrustum(*frozenCamera, camera.projection() * camera.view());

            if (texturesEnabled && !streamer) {
                streamer.emplace(std::move(textureRequests));
                streamStart = std::chrono::steady_clock::now();
            }
            if (streamer) {
                const bool streaming = !streamer->done();
                streamTextures();
                if (streaming && streamer->done())
                    std::printf("streamed %zu textures in %.1fs\n", streamer->total(), std::chrono::duration<float>(std::chrono::steady_clock::now() - streamStart).count());
            }

            DrawGpuTimeline(gpuTimeline);

            const auto recordStart = std::chrono::steady_clock::now();
            graph.reset();
            buildGraph(deltaTime);
            graph.compile();
            gpuTimeline.collect(*ctx, graph.schedule());
            const auto executeStart = std::chrono::steady_clock::now();
            graph.execute(gpuTimeline.pool.handle(), gpuTimeline.firstQuery());
            const auto executeEnd = std::chrono::steady_clock::now();
            using Ms = std::chrono::duration<double, std::milli>;
            gpuTimeline.recordCpu(deltaTime * 1000.0, Ms(executeStart - recordStart).count(), Ms(executeEnd - executeStart).count());
            gpuTimeline.advance();
            for (StreamedImage& s: arrived)
                streamer->recycle(std::move(s.image.pixels));
            arrived.clear();
        }
    }
    DestroySDLWindow(sdlWindow);
    return 0;
}
