#pragma once

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include <fastgltf/core.hpp>
#include <fastgltf/glm_element_traits.hpp>
#include <fastgltf/tools.hpp>
#include <fastgltf/types.hpp>
#include <glm/glm.hpp>
#include <meshoptimizer.h>
#include <stb_image.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#include "Scene.shadergen.h"
#include "../SampleUtils.h"

enum class MaterialTexture { BaseColor,
    Normal,
    SpecularGlossiness,
    Emissive,
    Count };

inline mythril::SampledTextureSlot& TextureSlotOf(shaders::Material& material, const MaterialTexture texture) {
    constexpr mythril::SampledTextureSlot shaders::Material::* kSlots[] = {
        &shaders::Material::baseColorTexture,
        &shaders::Material::normalTexture,
        &shaders::Material::specularGlossinessTexture,
        &shaders::Material::emissiveTexture,
    };
    static_assert(std::size(kSlots) == static_cast<size_t>(MaterialTexture::Count));
    return material.*kSlots[static_cast<size_t>(texture)];
}

constexpr int32_t kNoImage = -1;

enum class LightCategory { Sun,
    Point,
    Emissive };

struct TextureRequest {
    size_t imageIndex = 0;
    std::filesystem::path path;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::string name;
};

struct LoadedScene {
    std::vector<shaders::Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<shaders::Material> materials;
    std::vector<std::array<int32_t, static_cast<size_t>(MaterialTexture::Count)>> materialImages;
    std::vector<shaders::DrawData> draws;
    std::vector<shaders::DrawBounds> bounds;
    std::vector<VkDrawIndexedIndirectCommand> commands;
    uint32_t opaqueCommandCount = 0;
    std::vector<TextureRequest> textures;
    std::optional<shaders::DirectionalLight> sun;
    std::vector<shaders::PointLight> pointLights;
    uint32_t emissiveDrawCount = 0;
    glm::vec3 startingCameraPosition{ 0.f };
    glm::vec3 startingCameraForward{ 0.f, 0.f, -1.f };
};

static shaders::DrawBounds WorldBounds(const glm::mat4& model, const glm::vec3 localMin, const glm::vec3 localMax) {
    const glm::vec3 center = model * glm::vec4((localMin + localMax) * 0.5f, 1.f);
    const glm::mat3 linear(model);
    const glm::mat3 absLinear(glm::abs(linear[0]), glm::abs(linear[1]), glm::abs(linear[2]));
    return { .center = center, .extent = absLinear * ((localMax - localMin) * 0.5f) };
}

struct DecodedImage {
    size_t imageIndex = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::string name;
    std::vector<uint8_t> pixels;
    uint32_t width = 0;
    uint32_t height = 0;
};

namespace scene_loader {
    constexpr uint32_t kDownscaleAboveSize = 2048;

    // in place is safe since every source texel sits at or after the texel it writes
    inline void HalveRGBA8(DecodedImage& image) {
        const uint32_t w = std::max(image.width / 2, 1u);
        const uint32_t h = std::max(image.height / 2, 1u);
        std::vector<uint8_t>& out = image.pixels;
        for (uint32_t y = 0; y < h; y++) {
            const uint32_t y0 = std::min(y * 2, image.height - 1), y1 = std::min(y * 2 + 1, image.height - 1);
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t x0 = std::min(x * 2, image.width - 1), x1 = std::min(x * 2 + 1, image.width - 1);
                for (uint32_t c = 0; c < 4; c++) {
                    const auto at = [&](uint32_t px, uint32_t py) {
                        return static_cast<uint32_t>(image.pixels[(static_cast<size_t>(py) * image.width + px) * 4 + c]);
                    };
                    out[(static_cast<size_t>(y) * w + x) * 4 + c] = static_cast<uint8_t>((at(x0, y0) + at(x1, y0) + at(x0, y1) + at(x1, y1) + 2) / 4);
                }
            }
        }
        image.pixels.resize(static_cast<size_t>(w) * h * 4);
        image.width = w;
        image.height = h;
    }

    inline DecodedImage DecodeImage(const TextureRequest& request, std::vector<uint8_t> pixels) {
        int w, h, channels;
        stbi_uc* data = stbi_load(request.path.string().c_str(), &w, &h, &channels, 4);
        SAMPLE_ASSERT_MSG(data, "Failed to load image '{}': {}", request.path.string(), stbi_failure_reason());
        pixels.assign(data, data + static_cast<size_t>(w) * h * 4);
        stbi_image_free(data);
        DecodedImage image{
            .imageIndex = request.imageIndex,
            .format = request.format,
            .name = request.name,
            .pixels = std::move(pixels),
            .width = static_cast<uint32_t>(w),
            .height = static_cast<uint32_t>(h),
        };
        while (image.width > kDownscaleAboveSize || image.height > kDownscaleAboveSize)
            HalveRGBA8(image);
        return image;
    }
}

class TextureStreamer {
public:
    explicit TextureStreamer(std::vector<TextureRequest> requests) :
        _requests(std::move(requests)) {
        const uint32_t count = std::max(std::thread::hardware_concurrency(), 2u) - 1;
        for (uint32_t i = 0; i < count; i++)
            _workers.emplace_back([this](const std::stop_token& stop) {
                work(stop);
            });
    }
    TextureStreamer(const TextureStreamer&) = delete;
    TextureStreamer& operator=(const TextureStreamer&) = delete;

    std::vector<DecodedImage> take(const size_t byteBudget) {
        std::vector<DecodedImage> out;
        std::scoped_lock lock(_mutex);
        size_t bytes = 0;
        while (!_finished.empty() && (out.empty() || bytes + _finished.front().pixels.size() <= byteBudget)) {
            bytes += _finished.front().pixels.size();
            out.push_back(std::move(_finished.front()));
            _finished.pop_front();
            _taken++;
        }
        if (!out.empty()) _changed.notify_all();
        return out;
    }
    // keeps the allocation alive for a worker, since freeing large blocks on the render thread stalls it for tens of ms
    void recycle(std::vector<uint8_t> pixels) {
        std::scoped_lock lock(_mutex);
        _spare.push_back(std::move(pixels));
    }
    bool done() const {
        std::scoped_lock lock(_mutex);
        return _taken == _requests.size();
    }
    size_t total() const { return _requests.size(); }

private:
    static constexpr size_t kMaxDecodedAwaitingUpload = 16;

    void work(const std::stop_token& stop) {
#ifdef __APPLE__
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
        while (!stop.stop_requested()) {
            size_t job;
            std::vector<uint8_t> pixels;
            {
                std::unique_lock lock(_mutex);
                if (_next == _requests.size()) return;
                job = _next++;
                if (!_spare.empty()) {
                    pixels = std::move(_spare.back());
                    _spare.pop_back();
                }
            }
            DecodedImage image = scene_loader::DecodeImage(_requests[job], std::move(pixels));
            std::unique_lock lock(_mutex);
            _changed.wait(lock, stop, [&] {
                return _finished.size() < kMaxDecodedAwaitingUpload;
            });
            if (stop.stop_requested()) return;
            _finished.push_back(std::move(image));
        }
    }

    std::vector<TextureRequest> _requests;
    mutable std::mutex _mutex;
    std::condition_variable_any _changed;
    std::deque<DecodedImage> _finished;
    std::vector<std::vector<uint8_t>> _spare;
    size_t _next = 0;
    size_t _taken = 0;
    std::vector<std::jthread> _workers;
};

// makes the provoking vertex of triangle t have local index t, which hands the vis pass its triangle id without SV_PrimitiveID
static void ReindexForProvokingVertex(LoadedScene& scene, const size_t base, const size_t firstIndex) {
    const std::span<uint32_t> local = std::span(scene.indices).subspan(firstIndex);
    const std::vector<shaders::Vertex> original(scene.vertices.begin() + base, scene.vertices.end());
    std::vector<uint32_t> ordered(local.size());
    meshopt_optimizeVertexCache(ordered.data(), local.data(), local.size(), original.size());

    std::vector<uint32_t> reorder(original.size() + local.size() / 3);
    reorder.resize(meshopt_generateProvokingIndexBuffer(local.data(), reorder.data(), ordered.data(), ordered.size(), original.size()));
    scene.vertices.resize(base + reorder.size());
    std::ranges::transform(reorder, scene.vertices.begin() + base, [&](const uint32_t v) {
        return original[v];
    });
}

constexpr glm::vec3 kStreetLampTint = { 1.82f, 0.83f, 0.27f };
constexpr float kStreetLampBrightness = 0.45f;

inline glm::vec3 StreetLampScale(std::string_view name) {
    return name == "LMBR_000018b_bulb" ? kStreetLampTint * kStreetLampBrightness : glm::vec3(1.f);
}

inline LoadedScene LoadScene(const std::filesystem::path& path) {
    auto file = fastgltf::GltfDataBuffer::FromPath(path);
    SAMPLE_ASSERT_MSG(file.error() == fastgltf::Error::None, "Failed to read '{}'", path.string());
    fastgltf::Parser parser(fastgltf::Extensions::KHR_materials_pbrSpecularGlossiness | fastgltf::Extensions::KHR_materials_transmission | fastgltf::Extensions::KHR_lights_punctual);
    auto loaded = parser.loadGltf(file.get(), path.parent_path(), fastgltf::Options::LoadExternalBuffers);
    SAMPLE_ASSERT_MSG(loaded.error() == fastgltf::Error::None, "Failed to parse '{}': {}", path.string(), fastgltf::getErrorMessage(loaded.error()));
    const fastgltf::Asset& gltf = loaded.get();

    LoadedScene scene;

    std::vector<int32_t> imageRole(gltf.images.size(), -1);
    std::vector<VkFormat> imageFormats(gltf.images.size(), VK_FORMAT_UNDEFINED);
    std::vector<bool> needsBlendPass(gltf.materials.size());
    std::vector<bool> culled(gltf.materials.size());
    std::vector<bool> emits(gltf.materials.size());
    for (size_t i = 0; i < gltf.materials.size(); i++) {
        const fastgltf::Material& m = gltf.materials[i];
        shaders::Material material{
            .baseColorFactor = glm::vec4(1.f),
            .emissiveFactor = { m.emissiveFactor.x(), m.emissiveFactor.y(), m.emissiveFactor.z() },
            .alphaCutoff = m.alphaMode == fastgltf::AlphaMode::Mask ? static_cast<float>(m.alphaCutoff) : 0.f,
            .specularFactor = glm::vec3(1.f),
            .glossinessFactor = 1.f,
        };
        material.emissiveFactor *= StreetLampScale(m.name);
        std::array<int32_t, static_cast<size_t>(MaterialTexture::Count)> images{};
        images.fill(kNoImage);
        const auto use = [&](const auto& info, MaterialTexture texture, VkFormat format) {
            if (!info) return;
            const size_t image = gltf.textures[info->textureIndex].imageIndex.value();
            images[static_cast<size_t>(texture)] = static_cast<int32_t>(image);
            SAMPLE_ASSERT_MSG(imageFormats[image] == VK_FORMAT_UNDEFINED || imageFormats[image] == format, "Image {} is sampled as both sRGB and linear", image);
            if (imageRole[image] < 0) {
                imageRole[image] = static_cast<int32_t>(texture);
                imageFormats[image] = format;
            }
        };
        if (const auto& sg = m.specularGlossiness) {
            material.baseColorFactor = { sg->diffuseFactor.x(), sg->diffuseFactor.y(), sg->diffuseFactor.z(), sg->diffuseFactor.w() };
            material.specularFactor = { sg->specularFactor.x(), sg->specularFactor.y(), sg->specularFactor.z() };
            material.glossinessFactor = sg->glossinessFactor;
            use(sg->diffuseTexture, MaterialTexture::BaseColor, VK_FORMAT_R8G8B8A8_SRGB);
            use(sg->specularGlossinessTexture, MaterialTexture::SpecularGlossiness, VK_FORMAT_R8G8B8A8_SRGB);
        } else {
            const auto& c = m.pbrData.baseColorFactor;
            material.baseColorFactor = { c.x(), c.y(), c.z(), c.w() };
            material.specularFactor = glm::vec3(0.04f);
            material.glossinessFactor = 1.f - m.pbrData.roughnessFactor;
            use(m.pbrData.baseColorTexture, MaterialTexture::BaseColor, VK_FORMAT_R8G8B8A8_SRGB);
        }
        use(m.normalTexture, MaterialTexture::Normal, VK_FORMAT_R8G8B8A8_UNORM);
        use(m.emissiveTexture, MaterialTexture::Emissive, VK_FORMAT_R8G8B8A8_SRGB);

        emits[i] = material.emissiveFactor != glm::vec3(0.f);
        needsBlendPass[i] = m.alphaMode == fastgltf::AlphaMode::Blend || m.transmission;
        culled[i] = m.alphaMode == fastgltf::AlphaMode::Opaque && !m.doubleSided;
        scene.materials.push_back(material);
        scene.materialImages.push_back(images);
    }

    for (size_t image = 0; image < gltf.images.size(); image++) {
        if (imageRole[image] < 0) continue;
        const auto* uri = std::get_if<fastgltf::sources::URI>(&gltf.images[image].data);
        SAMPLE_ASSERT_MSG(uri && uri->uri.isLocalPath(), "Image {} is not a local file", image);
        scene.textures.push_back({
            .imageIndex = image,
            .path = path.parent_path() / uri->uri.fspath(),
            .format = imageFormats[image],
            .name = gltf.images[image].name.empty() ? uri->uri.fspath().filename().string() : std::string(gltf.images[image].name),
        });
    }
    std::ranges::stable_sort(scene.textures, {}, [&](const TextureRequest& r) {
        return imageRole[r.imageIndex];
    });

    struct Primitive {
        uint32_t firstIndex, indexCount;
        int32_t vertexOffset;
        uint32_t materialIndex;
        glm::vec3 boundsMin, boundsMax;
    };
    std::vector<std::vector<Primitive>> meshes(gltf.meshes.size());
    for (size_t meshIndex = 0; meshIndex < gltf.meshes.size(); meshIndex++) {
        for (const fastgltf::Primitive& p: gltf.meshes[meshIndex].primitives) {
            SAMPLE_ASSERT(p.type == fastgltf::PrimitiveType::Triangles);
            const size_t base = scene.vertices.size();
            const fastgltf::Accessor& positions = gltf.accessors[p.findAttribute("POSITION")->accessorIndex];
            scene.vertices.resize(base + positions.count, shaders::Vertex{ .normal = { 0.f, 1.f, 0.f }, .tangent = { 1.f, 0.f, 0.f, 1.f } });
            glm::vec3 boundsMin(std::numeric_limits<float>::max());
            glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
            fastgltf::iterateAccessorWithIndex<glm::vec3>(gltf, positions, [&](glm::vec3 v, size_t i) {
                scene.vertices[base + i].position = v;
                boundsMin = glm::min(boundsMin, v);
                boundsMax = glm::max(boundsMax, v);
            });
            if (auto it = p.findAttribute("NORMAL"); it != p.attributes.end())
                fastgltf::iterateAccessorWithIndex<glm::vec3>(gltf, gltf.accessors[it->accessorIndex], [&](glm::vec3 v, size_t i) {
                    scene.vertices[base + i].normal = v;
                });
            if (auto it = p.findAttribute("TANGENT"); it != p.attributes.end())
                fastgltf::iterateAccessorWithIndex<glm::vec4>(gltf, gltf.accessors[it->accessorIndex], [&](glm::vec4 v, size_t i) {
                    scene.vertices[base + i].tangent = v;
                });
            if (auto it = p.findAttribute("TEXCOORD_0"); it != p.attributes.end())
                fastgltf::iterateAccessorWithIndex<glm::vec2>(gltf, gltf.accessors[it->accessorIndex], [&](glm::vec2 v, size_t i) {
                    scene.vertices[base + i].uv_x = v.x;
                    scene.vertices[base + i].uv_y = v.y;
                });

            const fastgltf::Accessor& indices = gltf.accessors[p.indicesAccessor.value()];
            const size_t firstIndex = scene.indices.size();
            scene.indices.resize(firstIndex + indices.count);
            fastgltf::copyFromAccessor<uint32_t>(gltf, indices, scene.indices.data() + firstIndex);
            ReindexForProvokingVertex(scene, base, firstIndex);
            meshes[meshIndex].push_back({
                .firstIndex = static_cast<uint32_t>(firstIndex),
                .indexCount = static_cast<uint32_t>(indices.count),
                .vertexOffset = static_cast<int32_t>(base),
                .materialIndex = static_cast<uint32_t>(p.materialIndex.value_or(0)),
                .boundsMin = boundsMin,
                .boundsMax = boundsMax,
            });
        }
    }

    std::vector<VkDrawIndexedIndirectCommand> twoSided;
    fastgltf::iterateSceneNodes(gltf, gltf.defaultScene.value_or(0), fastgltf::math::fmat4x4(), [&](const fastgltf::Node& node, const fastgltf::math::fmat4x4& matrix) {
        glm::mat4 model;
        std::memcpy(&model, matrix.data(), sizeof(model));
        if (node.cameraIndex) {
            scene.startingCameraPosition = glm::vec3(model[3]);
            scene.startingCameraForward = glm::normalize(glm::vec3(model * glm::vec4(0.f, 0.f, -1.f, 0.f)));
        }
        if (node.lightIndex) {
            const fastgltf::Light& l = gltf.lights[*node.lightIndex];
            const glm::vec3 color = glm::vec3(l.color.x(), l.color.y(), l.color.z()) * static_cast<float>(l.intensity) * StreetLampScale(l.name);
            if (l.type == fastgltf::LightType::Point) {
                const float range = static_cast<float>(l.range.value_or(0.f));
                scene.pointLights.push_back({ .position = glm::vec3(model[3]), .invRangeSq = range > 0.f ? 1.f / (range * range) : 0.f, .color = color });
            } else if (l.type == fastgltf::LightType::Directional) {
                SAMPLE_ASSERT_MSG(!scene.sun, "You have multiple directional lights which isnt allowed.");
                scene.sun = shaders::DirectionalLight{ .direction = glm::normalize(glm::vec3(model * glm::vec4(0.f, 0.f, 1.f, 0.f))), .color = color };
            }
        }
        if (!node.meshIndex) return;
        const glm::mat4 normalMatrix = glm::transpose(glm::inverse(model));
        for (const Primitive& p: meshes[*node.meshIndex]) {
            if (needsBlendPass[p.materialIndex]) continue;
            if (emits[p.materialIndex]) scene.emissiveDrawCount++;
            const VkDrawIndexedIndirectCommand command{
                .indexCount = p.indexCount,
                .instanceCount = 1,
                .firstIndex = p.firstIndex,
                .vertexOffset = p.vertexOffset,
                .firstInstance = static_cast<uint32_t>(scene.draws.size()),
            };
            scene.draws.push_back({ .model = model, .normalMatrix = normalMatrix, .materialIndex = p.materialIndex, .vertexOffset = p.vertexOffset, .firstIndex = p.firstIndex });
            scene.bounds.push_back(WorldBounds(model, p.boundsMin, p.boundsMax));
            (culled[p.materialIndex] ? scene.commands : twoSided).push_back(command);
        }
    });
    scene.opaqueCommandCount = static_cast<uint32_t>(scene.commands.size());
    scene.commands.insert(scene.commands.end(), twoSided.begin(), twoSided.end());
    return scene;
}
