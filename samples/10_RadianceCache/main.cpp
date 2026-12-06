//
// Created by Hayden Rivas on 12/5/26.
//

#include "mythril/CTXBuilder.h"
#include "mythril/CTX.h"
#include "mythril/RenderGraphBuilder.h"

#include <vector>

#include "glm/glm.hpp"
#include "glm/ext/matrix_transform.hpp"
#include "glm/ext/matrix_clip_space.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include "BasicRed.shadergen.h"
#include "../SDL3Usage.h"
#include "../FlyCamera.h"

const std::vector<shaders::Vertex> cubeVertices = {
    // front face
    { { -1.f, -1.f, -1.f } }, // A 0
    { { 1.f, -1.f, -1.f } }, // B 1
    { { 1.f, 1.f, -1.f } }, // C 2
    { { -1.f, 1.f, -1.f } }, // D 3

    // back face
    { { -1.f, -1.f, 1.f } }, // E 4
    { { 1.f, -1.f, 1.f } }, // F 5
    { { 1.f, 1.f, 1.f } }, // G 6
    { { -1.f, 1.f, 1.f } }, // H 7

    // left face
    { { -1.f, 1.f, -1.f } }, // D 8
    { { -1.f, -1.f, -1.f } }, // A 9
    { { -1.f, -1.f, 1.f } }, // E 10
    { { -1.f, 1.f, 1.f } }, // H 11

    // right face
    { { 1.f, -1.f, -1.f } }, // B 12
    { { 1.f, 1.f, -1.f } }, // C 13
    { { 1.f, 1.f, 1.f } }, // G 14
    { { 1.f, -1.f, 1.f } }, // F 15

    // bottom face
    { { -1.f, -1.f, -1.f } }, // A 16
    { { 1.f, -1.f, -1.f } }, // B 17
    { { 1.f, -1.f, 1.f } }, // F 18
    { { -1.f, -1.f, 1.f } }, // E 19

    // top face
    { { 1.f, 1.f, -1.f } }, // C 20
    { { -1.f, 1.f, -1.f } }, // D 21
    { { -1.f, 1.f, 1.f } }, // H 22
    { { 1.f, 1.f, 1.f } }, // G 23
};

const std::vector<uint32_t> cubeIndices = {
    // front and back
    0, 3, 2,
    2, 1, 0,
    4, 5, 6,
    6, 7, 4,
    // left and right
    11, 8, 9,
    9, 10, 11,
    12, 13, 14,
    14, 15, 12,
    // bottom and top
    16, 17, 18,
    18, 19, 16,
    20, 21, 22,
    22, 23, 20
};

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
                })
                .build();

        mythril::Shader standardShader = ctx->createShader({
            .path = kDataDir / shaders::BasicRed::kSpirvFile,
            .debugName = "Red Object Shader",
        });
        mythril::GraphicsPipeline mainPipeline = ctx->createGraphicsPipeline({
            .vertexShader = { standardShader },
            .fragmentShader = { standardShader },
            .topology = mythril::TopologyMode::TRIANGLE,
            .polygon = mythril::PolygonMode::FILL,
            .blend = mythril::BlendingMode::OFF,
            .cull = mythril::CullMode::BACK,
            .multisample = mythril::SampleCount::X1,
            .debugName = "Main Pipeline",
        });

        mythril::RenderGraph graph(*ctx);
        const mythril::GraphBuffer rgCubeVertices = graph.createBuffer({
            .initialData = cubeVertices,
            .debugName = "Cube Vertex Buffer",
        });
        const mythril::GraphBuffer rgCubeIndices = graph.createBuffer({
            .initialData = cubeIndices,
            .debugName = "Cube Index Buffer",
        });

        FlyCamera camera(sdlWindow, { 0.f, 0.f, 5.f }, {
            .pitch = 0.f,
        });
        const auto startTime = std::chrono::steady_clock::now();

        const mythril::GraphTexture rgColorTarget = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .debugName = "Color Texture",
        });
        const mythril::GraphTexture rgDepthTarget = graph.createTexture({
            .size = mythril::RelativeSize{},
            .format = VK_FORMAT_D32_SFLOAT_S8_UINT,
            .debugName = "Depth Texture",
        });

        struct MainPass {
            mythril::GraphicsPipelineHandle pipeline;
            mythril::GraphBuffer indexBuffer;
            uint32_t indexCount = 0;
            glm::mat4 mvp{};
            mythril::DeviceAddress vertices;
        };
        const auto buildGraph = [&] {
            graph.addGraphicsPass<MainPass>("main", [&](mythril::GraphicsPassBuilder& b, MainPass& d) {
                b.attachment(rgColorTarget, {
                    .clearValue = mythril::ClearValue::color(0.2f, 0.2f, 0.2f, 1.f),
                    .loadOp = mythril::LoadOp::CLEAR,
                    .storeOp = mythril::StoreOp::STORE,
                });
                b.attachment(rgDepthTarget, {
                    .clearValue = mythril::ClearValue::depth(1.f, 0),
                    .loadOp = mythril::LoadOp::CLEAR,
                });
                b.dependency(rgCubeVertices, mythril::BufferAccess::ShaderRead);
                b.dependency(rgCubeIndices, mythril::BufferAccess::IndexRead);

                const auto [width, height] = GetSDLWindowFramebufferSize(sdlWindow);
                const float aspectRatio = static_cast<float>(width) / static_cast<float>(height);

                // rotating cube!
                const auto currentTime = std::chrono::steady_clock::now();
                const float time = std::chrono::duration<float>(currentTime - startTime).count();
                glm::mat4 model = glm::rotate(glm::mat4(1.0f), time, glm::vec3(0.0f, 1.0f, 0.0f));
                model = glm::rotate(model, time * 0.5f, glm::vec3(1.0f, 0.0f, 0.0f));
                d.pipeline = mainPipeline.handle();
                d.indexBuffer = rgCubeIndices;
                d.indexCount = static_cast<uint32_t>(cubeIndices.size());
                d.mvp = camera.projection(aspectRatio) * camera.view() * model;
                d.vertices = b.gpuAddress(rgCubeVertices);
            },
                [](const MainPass& d, mythril::GraphicsCmd& cmd) {
                    cmd.cmdBindGraphicsPipeline(d.pipeline);
                    const shaders::PushConstant push = {
                        .mvp = d.mvp,
                        .vertexBufferAddress = d.vertices,
                    };
                    cmd.cmdPushConstants(push);
                    cmd.cmdBindIndexBuffer(d.indexBuffer);
                    cmd.cmdDrawIndexed(d.indexCount);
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

            graph.reset();
            buildGraph();
            graph.compile();
            graph.execute();
        }
    }
    DestroySDLWindow(sdlWindow);
    return 0;
}
