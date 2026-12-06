//
// Created by Hayden Rivas on 12/5/26.
//

#include "mythril/CTXBuilder.h"
#include "mythril/CTX.h"
#include "mythril/RenderGraphBuilder.h"

#include <chrono>
#include <cmath>
#include <cstdio>

#include "glm/glm.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#define STB_IMAGE_IMPLEMENTATION
#include "SceneLoader.h"
#include "../SDL3Usage.h"
#include "../FlyCamera.h"

int main() {
    static const std::filesystem::path kDataDir = std::filesystem::path(MYTH_SAMPLE_NAME).concat("_data/");
    SDL_Window* sdlWindow = BuildSDLWindow(false);
    {
        const auto initialWindowSize = GetSDLWindowFramebufferSize(sdlWindow);
        Uint32 sdlExtensionCount = 0;
        const char* const* sdlExtensions = SDL_Vulkan_GetInstanceExtensions(&sdlExtensionCount);
        auto ctx =
            mythril::CTXBuilder{}
                .set_vulkan_cfg({ .app_name = "Cool App Name",
                    .engine_name = "Cool Engine Name",
                    .initialMaxTextureCount = 512 })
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
                    .format = VK_FORMAT_B8G8R8A8_SRGB,
                })
                .build();

        mythril::Shader sceneShader = ctx->createShader({
            .path = kDataDir / shaders::Scene::kSpirvFile,
            .debugName = "Scene Shader",
        });
        const VkBool32 kAlphaTestOff = VK_FALSE;
        const VkBool32 kAlphaTestOn = VK_TRUE;
        mythril::GraphicsPipeline opaquePipeline = ctx->createGraphicsPipeline({
            .vertexShader = { sceneShader },
            .fragmentShader = { sceneShader },
            .cull = mythril::CullMode::BACK,
            .specConstants = { mythril::SpecializationConstantEntry{ &kAlphaTestOff, sizeof(kAlphaTestOff), "kAlphaTest" } },
            .debugName = "Opaque Pipeline",
        });
        mythril::GraphicsPipeline maskedPipeline = ctx->createGraphicsPipeline({
            .vertexShader = { sceneShader },
            .fragmentShader = { sceneShader },
            .cull = mythril::CullMode::OFF,
            .specConstants = { mythril::SpecializationConstantEntry{ &kAlphaTestOn, sizeof(kAlphaTestOn), "kAlphaTest" } },
            .debugName = "Masked Pipeline",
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

        const auto loadStart = std::chrono::steady_clock::now();
        LoadedScene bistro = LoadScene(std::filesystem::path(MYTH_ASSET_ROOT) / "bistro/bistro-lights.gltf");
        std::printf("loaded bistro in %.1fs: %zu vertices, %zu indices, %zu draws, %zu materials\n",
            std::chrono::duration<float>(std::chrono::steady_clock::now() - loadStart).count(),
            bistro.vertices.size(), bistro.indices.size(), bistro.draws.size(), bistro.materials.size());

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
        // but all the loaded data into some buffers
        TextureStreamer streamer(std::move(bistro.textures));
        const mythril::GraphBuffer rgVertices = graph.createBuffer({ .initialData = bistro.vertices, .debugName = "Bistro Vertices" });
        const mythril::GraphBuffer rgIndices = graph.createBuffer({ .initialData = bistro.indices, .debugName = "Bistro Indices" });
        const mythril::GraphBuffer rgDraws = graph.createBuffer({ .initialData = bistro.draws, .debugName = "Bistro Draws" });
        const mythril::GraphBuffer rgMaterials = graph.createBuffer({ .initialData = materials, .debugName = "Bistro Materials" });
        const mythril::GraphBuffer rgCommands = graph.createBuffer({ .initialData = bistro.commands, .debugName = "Bistro Indirect Commands" });
        const uint32_t opaqueCount = bistro.opaqueCommandCount;
        const uint32_t twoSidedCount = static_cast<uint32_t>(bistro.commands.size()) - opaqueCount;

        const glm::vec3 forward = bistro.cameraForward;
        FlyCamera camera(sdlWindow, bistro.cameraPosition, {
            .yaw = glm::degrees(std::atan2(forward.z, forward.x)),
            .pitch = glm::degrees(std::asin(glm::clamp(forward.y, -1.f, 1.f))),
            .farPlane = 500.f,
        });

        const mythril::GraphTexture rgColorTarget = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_R16G16B16A16_SFLOAT,
            .debugName = "Color Texture",
        });
        const mythril::GraphTexture rgDepthTarget = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_D32_SFLOAT,
            .debugName = "Depth Texture",
        });

        struct ScenePass {
            mythril::GraphicsPipelineHandle opaquePipeline;
            mythril::GraphicsPipelineHandle maskedPipeline;
            mythril::GraphBuffer indices;
            mythril::GraphBuffer commands;
            uint32_t opaqueCount = 0;
            uint32_t twoSidedCount = 0;
            shaders::ScenePushConstant push{};
        };
        struct StreamedImage {
            mythril::GraphTexture texture;
            DecodedImage image;
        };
        constexpr size_t kStreamTopMipBytesPerFrame = 32ull << 20;
        std::vector<StreamedImage> arrived;
        const auto streamTextures = [&] {
            for (DecodedImage& image: streamer.take(kStreamTopMipBytesPerFrame)) {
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

        const auto buildGraph = [&] {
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
            graph.addGraphicsPass<ScenePass>("scene", [&](mythril::GraphicsPassBuilder& b, ScenePass& d) {
                b.attachment(rgColorTarget, {
                    .clearValue = mythril::ClearValue::color(0.45f, 0.6f, 0.8f, 1.f),
                    .loadOp = mythril::LoadOp::CLEAR,
                    .storeOp = mythril::StoreOp::STORE,
                });
                b.attachment(rgDepthTarget, {
                    .clearValue = mythril::ClearValue::depth(kReverseZFarDepth, 0),
                    .loadOp = mythril::LoadOp::CLEAR,
                });
                b.dependency(rgVertices, mythril::BufferAccess::ShaderRead);
                b.dependency(rgDraws, mythril::BufferAccess::ShaderRead);
                b.dependency(rgMaterials, mythril::BufferAccess::ShaderRead);
                b.dependency(rgIndices, mythril::BufferAccess::IndexRead);
                b.dependency(sampledTextures, mythril::TextureAccess::Sampled);
                b.dependency(rgCommands, mythril::BufferAccess::IndirectRead);

                const auto [width, height] = GetSDLWindowFramebufferSize(sdlWindow);
                const float aspectRatio = static_cast<float>(width) / static_cast<float>(height);
                d.opaquePipeline = opaquePipeline.handle();
                d.maskedPipeline = maskedPipeline.handle();
                d.indices = rgIndices;
                d.commands = rgCommands;
                d.opaqueCount = opaqueCount;
                d.twoSidedCount = twoSidedCount;
                d.push = {
                    .viewProj = camera.projection(aspectRatio, true) * camera.view(),
                    .vertices = b.gpuAddress(rgVertices),
                    .draws = b.gpuAddress(rgDraws),
                    .materials = b.gpuAddress(rgMaterials),
                    .linearSampler = repeatSampler,
                    .sunDirection = glm::normalize(glm::vec3(-0.3f, -1.f, -0.4f)),
                    .ambient = 0.15f,
                };
            },
                [](const ScenePass& d, mythril::GraphicsCmd& cmd) {
                    cmd.cmdBindDepthState({ mythril::CompareOp::Greater, true });
                    cmd.cmdBindIndexBuffer(d.indices);
                    cmd.cmdBindGraphicsPipeline(d.opaquePipeline);
                    cmd.cmdPushConstants(d.push);
                    cmd.cmdDrawIndexedIndirect(d.commands, 0, d.opaqueCount);

                    cmd.cmdBindGraphicsPipeline(d.maskedPipeline);
                    cmd.cmdPushConstants(d.push);
                    cmd.cmdDrawIndexedIndirect(d.commands, d.opaqueCount * sizeof(VkDrawIndexedIndirectCommand), d.twoSidedCount);
                });
            graph.addTransferPass("present", [&](mythril::TransferBuilder& b) {
                b.blit(rgColorTarget, graph.backBuffer());
            });
        };

        auto lastTime = std::chrono::steady_clock::now();
        bool quit = false;
        while (!quit) {
            const auto now = std::chrono::steady_clock::now();
            const float deltaTime = std::chrono::duration<float>(now - lastTime).count();
            lastTime = now;

            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                camera.handleEvent(e);
                if (e.type == SDL_EVENT_QUIT) quit = true;
            }
            camera.update(deltaTime);

            const bool streaming = !streamer.done();
            streamTextures();
            if (streaming && streamer.done())
                std::printf("streamed %zu textures in %.1fs\n", streamer.total(), std::chrono::duration<float>(std::chrono::steady_clock::now() - loadStart).count());

            graph.reset();
            buildGraph();
            graph.compile();
            graph.execute();
            for (StreamedImage& s: arrived)
                streamer.recycle(std::move(s.image.pixels));
            arrived.clear();
        }
    }
    DestroySDLWindow(sdlWindow);
    return 0;
}
