//
// Created by Hayden Rivas on 10/8/25.
//

#pragma once

#include "Objects.h"
#include "ObjectHandles.h"
#include "RenderGraphDescriptions.h"
#include "ShaderSlots.h"
#include "SubmitHandle.h"

#include <volk.h>

#include <concepts>
#include <cstddef>
#include <memory>
#include <new>
#include <ranges>
#include <type_traits>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>

namespace mythril {
    class RenderGraph;
    class GraphicsCmd;
    class ComputeCmd;
    class RayTracingCmd;
    class TransferCmd;


    // GPU pipeline stage/access pair tracked per buffer in the render graph.
    struct StageAccess {
        VkPipelineStageFlags2 stage;
        VkAccessFlags2 access;
    };

    struct AttachmentInfo;
    struct SubresourceRange;
    struct TextureAccessCache;
    namespace vkutil {
        struct BufferAccessTracker;
    }
    namespace detail {
        class AllocatedTexture;
    }
    struct CompiledImageBarrier;
    struct CompiledBufferBarrier;
    struct CompiledPass;
    struct PassMember;
    struct TextureShape;
    struct GraphResource;
    struct PassUses;
    struct GraphBufferResource;
    struct PushResourceField;
    struct OwnershipTransfer;
    struct ExternalUse;
    class ImmediateCommands;


    struct TransientKey {
        Dimensions dimensions{};
        TextureType type{};
        VkFormat format{};
        SampleCount samples{};
        uint32_t numMips{};
        uint32_t numLayers{};
        ComponentMapping components{};
        TextureUsageBits usage{};
        StorageType storage{};
        bool concurrent{};
        bool operator==(const TransientKey&) const = default;
    };
    inline constexpr uint64_t kPoolIdleFrames = 8;
    struct TransientPool {
        struct Entry {
            TransientKey key;
            Texture texture;
            uint64_t lastUsedFrame = 0;
            bool taken = false;
        };
        std::vector<Entry> entries;

        void beginCompile() {
            for (Entry& e: entries)
                e.taken = false;
        }
        TextureHandle acquire(CTX& ctx, const TransientKey& key, TextureHandle previous, const TextureSpec& spec);

        void evictIdle(uint64_t frame) {
            std::erase_if(entries, [frame](const Entry& e) {
                return !e.taken && frame - e.lastUsedFrame > kPoolIdleFrames;
            });
        }
    };


    class PassArena {
    public:
        PassArena() = default;
        ~PassArena() { clear(); }
        PassArena(const PassArena&) = delete;
        PassArena& operator=(const PassArena&) = delete;
        PassArena(PassArena&&) noexcept = default;
        PassArena& operator=(PassArena&&) noexcept = default;

        template<typename T>
        T& create() {
            T* object = ::new (allocate(sizeof(T), alignof(T))) T{};
            if constexpr (!std::is_trivially_destructible_v<T>)
                _destructors.push_back({ object, [](void* o) {
                                            static_cast<T*>(o)->~T();
                                        } });
            return *object;
        }
        std::span<const std::byte> copy(std::span<const std::byte> bytes);
        void clear();
    private:
        void* allocate(size_t size, size_t align);
        struct Block {
            std::unique_ptr<std::byte[]> bytes;
            size_t size = 0;
        };
        struct Destructor {
            void* object;
            void (*destroy)(void*);
        };
        std::vector<Block> _blocks;
        size_t _block = 0;
        size_t _offset = 0;
        std::vector<Destructor> _destructors;
    };

    struct NoPassData {};

    struct BasePassBuilder {
        BasePassBuilder() = delete;
        BasePassBuilder(RenderGraph& rGraph, const char* pName, PassDesc::Type type);
        // reads see the most recent write declared before this pass
        void dependency(const TextureDesc& texDesc, TextureAccess access);
        void dependency(GraphBuffer buffer, BufferAccess access);
        void dependency(GraphAccelerationStructure structure, AccelerationStructureAccess access);
        // asserts this pass declared the buffer first
        DeviceAddress gpuAddress(GraphBuffer buffer, size_t offset) const;
        void attachment(GraphTexture texture, const AttachmentOptions& options);
        void attachment(GraphTexture texture, GraphTexture resolve, const AttachmentOptions& options);
    private:
        void declare(GraphBuffer buffer, BufferAccess access);
        // a read the pass already declared with the same access is not declared again
        void declareOnce(GraphBuffer buffer, BufferAccess access);
        RenderGraph& _rGraph;
        PassDesc _passSource;
        friend class RenderGraph;
        friend class GraphicsPassBuilder;
        friend class ComputePassBuilder;
        friend class TransferBuilder;
        friend class RayTracingPassBuilder;
    };

    class GraphicsPassBuilder {
    public:
        GraphicsPassBuilder() = delete;

        void attachment(const GraphTexture texture, const AttachmentOptions& options) {
            base.attachment(texture, options);
        }
        void attachment(const GraphTexture texture, const GraphTexture resolve, const AttachmentOptions& options) {
            base.attachment(texture, resolve, options);
        }
        void dependency(const TextureDesc& texDesc, const TextureAccess access = TextureAccess::Sampled) {
            base.dependency(texDesc, access);
        }
        void dependency(const std::span<const GraphTexture> textures, const TextureAccess access = TextureAccess::Sampled) {
            for (const GraphTexture texture: textures)
                base.dependency(texture, access);
        }
        void dependency(const GraphBuffer buffer, const BufferAccess access) {
            base.dependency(buffer, access);
        }
        DeviceAddress gpuAddress(const GraphBuffer buffer, const size_t offset = 0) const {
            return base.gpuAddress(buffer, offset);
        }
        void dependency(const GraphAccelerationStructure structure, const AccelerationStructureAccess access = AccelerationStructureAccess::Read) {
            base.dependency(structure, access);
        }
        void multiview(uint32_t layerCount, uint32_t viewMask) {
            this->base._passSource.layerCount = layerCount;
            this->base._passSource.viewMask = viewMask;
        }
        // keeps the pass when nothing the graph sees reads its output (queries, bindless writes, debug printf)
        void sideEffect() {
            this->base._passSource.sideEffect = true;
        }
    private:
        GraphicsPassBuilder(RenderGraph& rGraph, const char* pName) :
            base(rGraph, pName, PassDesc::Type::Graphics) {}
        BasePassBuilder base;
        friend class RenderGraph;
    };

    class ComputePassBuilder {
    public:
        ComputePassBuilder() = delete;

        void dependency(const TextureDesc& texDesc, const TextureAccess access = TextureAccess::StorageReadWrite) {
            base.dependency(texDesc, access);
        }
        void dependency(const std::span<const GraphTexture> textures, const TextureAccess access = TextureAccess::StorageReadWrite) {
            for (const GraphTexture texture: textures)
                base.dependency(texture, access);
        }
        void dependency(const GraphBuffer buffer, const BufferAccess access) {
            base.dependency(buffer, access);
        }
        DeviceAddress gpuAddress(const GraphBuffer buffer, const size_t offset = 0) const {
            return base.gpuAddress(buffer, offset);
        }
        void dependency(const GraphAccelerationStructure structure, const AccelerationStructureAccess access = AccelerationStructureAccess::Read) {
            base.dependency(structure, access);
        }
        // dispatches in this pass are unordered unless requested, use when one dispatch reads what a previous one wrote (ie: mip chain)
        // has a performance overhead so only use if the commands in your pass need to be dependent on previous
        void executeCmdsInOrder() {
            this->base._passSource.executeInOrder = true;
        }
        // runs on the async compute queue, or on main when there is none
        void async() {
            this->base._passSource.async = true;
        }
        // keeps the pass when nothing the graph sees reads its output (queries, bindless writes, debug printf)
        void sideEffect() {
            this->base._passSource.sideEffect = true;
        }
    private:
        ComputePassBuilder(RenderGraph& rGraph, const char* pName) :
            base(rGraph, pName, PassDesc::Type::Compute) {}
        BasePassBuilder base;
        friend class RenderGraph;
    };

    class RayTracingPassBuilder {
    public:
        RayTracingPassBuilder() = delete;

        void dependency(const TextureDesc& texDesc, const TextureAccess access = TextureAccess::StorageReadWrite) {
            base.dependency(texDesc, access);
        }
        void dependency(const std::span<const GraphTexture> textures, const TextureAccess access = TextureAccess::StorageReadWrite) {
            for (const GraphTexture texture: textures)
                base.dependency(texture, access);
        }
        void dependency(const GraphBuffer buffer, const BufferAccess access) {
            base.dependency(buffer, access);
        }
        DeviceAddress gpuAddress(const GraphBuffer buffer, const size_t offset = 0) const {
            return base.gpuAddress(buffer, offset);
        }
        void dependency(const GraphAccelerationStructure structure, const AccelerationStructureAccess access = AccelerationStructureAccess::Read) {
            base.dependency(structure, access);
        }
        void executeCmdsInOrder() {
            this->base._passSource.executeInOrder = true;
        }
        // runs on the async compute queue, or on main when there is none
        void async() {
            this->base._passSource.async = true;
        }
        // keeps the pass when nothing the graph sees reads its output (queries, bindless writes, debug printf)
        void sideEffect() {
            this->base._passSource.sideEffect = true;
        }
    private:
        RayTracingPassBuilder(RenderGraph& rGraph, const char* pName) :
            base(rGraph, pName, PassDesc::Type::RayTracing) {}
        BasePassBuilder base;
        friend class RenderGraph;
    };

    class TransferBuilder {
    public:
        TransferBuilder() = delete;

        void copy(TextureDesc src, TextureDesc dst);
        void blit(TextureDesc src, TextureDesc dst);
        // copies all of src to the start of dst
        void copy(GraphBuffer src, GraphBuffer dst);
        // one mip of src, tightly packed at the start of dst
        void readback(TextureDesc src, GraphBuffer dst);
        // fills every mip below the top one with blits, needs main so async asserts
        void generateMipmaps(GraphTexture texture);
        // for the raw commands of an execute, transfer accesses only
        void dependency(const TextureDesc& texDesc, TextureAccess access);
        void dependency(GraphBuffer buffer, BufferAccess access);
        // bytes are copied into the graph at setup
        void update(GraphBuffer buffer, std::span<const std::byte> bytes, size_t dstOffset = 0);
        void upload(GraphBuffer buffer, std::span<const std::byte> bytes, size_t dstOffset = 0);
        // one whole mip of dst, tightly packed like readback
        void upload(TextureDesc dst, std::span<const std::byte> bytes);
        template<std::ranges::contiguous_range Range> requires std::is_trivially_copyable_v<std::ranges::range_value_t<Range>>
        void upload(TextureDesc dst, const Range& range) { upload(dst, std::span<const std::byte>(std::as_bytes(std::span(range)))); }

        template<std::ranges::contiguous_range Range> requires std::is_trivially_copyable_v<std::ranges::range_value_t<Range>>
        void update(GraphBuffer buffer, const Range& range, size_t dstOffset = 0) { update(buffer, std::span<const std::byte>(std::as_bytes(std::span(range))), dstOffset); }
        template<typename T> requires (std::is_trivially_copyable_v<T> && !std::ranges::range<T>)
        void update(GraphBuffer buffer, const T& value, size_t dstOffset = 0) { update(buffer, std::span<const std::byte>(std::as_bytes(std::span(&value, 1))), dstOffset); }
        template<std::ranges::contiguous_range Range> requires std::is_trivially_copyable_v<std::ranges::range_value_t<Range>>
        void upload(GraphBuffer buffer, const Range& range, size_t dstOffset = 0) { upload(buffer, std::span<const std::byte>(std::as_bytes(std::span(range))), dstOffset); }
        template<typename T> requires (std::is_trivially_copyable_v<T> && !std::ranges::range<T>)
        void upload(GraphBuffer buffer, const T& value, size_t dstOffset = 0) { upload(buffer, std::span<const std::byte>(std::as_bytes(std::span(&value, 1))), dstOffset); }
        // inputs are every buffer the structure was created from, a TLAS also names the BLASes its instances point to
        void build(GraphAccelerationStructure structure, std::span<const GraphBuffer> inputs, std::span<const GraphAccelerationStructure> instanced = {});
        // like build, keeps the topology and needs VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR
        void refit(GraphAccelerationStructure structure, std::span<const GraphBuffer> inputs, std::span<const GraphAccelerationStructure> instanced = {});
        // runs on the transfer queue, then async compute, then main, a blit needs main and asserts, a build skips the transfer queue
        void async() {
            this->base._passSource.async = true;
        }
    private:
        TransferBuilder(RenderGraph& rGraph, const char* pName) :
            base(rGraph, pName, PassDesc::Type::Transfer) {}
        void declareBuild(GraphAccelerationStructure structure, std::span<const GraphBuffer> inputs, std::span<const GraphAccelerationStructure> instanced, bool refit);
        BasePassBuilder base;
        friend class RenderGraph;
    };

    struct ScheduledPass {
        static constexpr uint32_t kCulled = UINT32_MAX;
        std::string name;
        PassDesc::Type type = PassDesc::Type::Graphics;
        QueueAffinity queue = QueueAffinity::Graphics;
        // per queue, a batch ends where another queue reads its work and a new one starts where it waits on another queue
        uint32_t batch = kCulled;
        // passes sharing a rendering scope share a group, it is also the record order
        uint32_t mergeGroup = kCulled;
        bool culled = false;
    };
    class RenderGraph {
    public:
        // really dont worry about these you wont need them, purely debugging
        struct Options {
            bool cull = true;
            bool merge = true;
            bool async = true;
            // an ALL_COMMANDS barrier between every pass
            bool fullBarriers = false;
            bool declaredOrder = false;
            bool operator==(const Options&) const = default;
        };
        explicit RenderGraph(CTX& rCtx);
        ~RenderGraph();
        RenderGraph(const RenderGraph&) = delete;
        RenderGraph& operator=(const RenderGraph&) = delete;
        RenderGraph(RenderGraph&&) noexcept;
        RenderGraph& operator=(RenderGraph&&) noexcept;

        // setup runs now and fills Data, execute runs at record time and must not capture
        template<typename Data = NoPassData, typename Setup, typename Execute>
        void addGraphicsPass(const char* pName, Setup&& setup, Execute&& execute) {
            addPass<Data, GraphicsCmd, GraphicsPassBuilder>(pName, setup, execute);
        }
        template<typename Data = NoPassData, typename Setup, typename Execute>
        void addComputePass(const char* pName, Setup&& setup, Execute&& execute) {
            addPass<Data, ComputeCmd, ComputePassBuilder>(pName, setup, execute);
        }
        template<typename Data = NoPassData, typename Setup, typename Execute>
        void addRayTracingPass(const char* pName, Setup&& setup, Execute&& execute) {
            addPass<Data, RayTracingCmd, RayTracingPassBuilder>(pName, setup, execute);
        }
        template<typename Setup>
        void addTransferPass(const char* pName, Setup&& setup) {
            TransferBuilder builder{ *this, pName };
            setup(builder);
            addTransferDesc(std::move(builder.base._passSource));
        }
        // execute runs after the pass's operations
        template<typename Data = NoPassData, typename Setup, typename Execute>
        void addTransferPass(const char* pName, Setup&& setup, Execute&& execute) {
            addPass<Data, TransferCmd, TransferBuilder>(pName, setup, execute);
        }
        // compile is where ALL of the overhead should be, all data stored during setup is now translated into pieces that are easier to direct with
        void compile();

        // records, submits, and presents the frame, acquire and present only happen when a surviving pass uses backBuffer()
        // a valid timestamps pool gets a begin/end pair per merge group at firstQuery + 2 * mergeGroup, host reset after acquire
        SubmitHandle execute(QueryPoolHandle timestamps = {}, uint32_t firstQuery = 0);

        void reset();

        // owned by the graph, created at compile with the usage its surviving passes need
        [[nodiscard]] GraphTexture createTexture(GraphTextureSpec spec);
        // owned by the graph and created now, contents stay across frames, code outside the graph needs exportTexture
        [[nodiscard]] GraphTexture createPersistentTexture(const PersistentTextureSpec& spec);
        // a persistent or imported texture, the graph keeps owning a persistent one
        [[nodiscard]] TextureHandle exportTexture(GraphTexture texture) const;
        // non-owning, the caller keeps the texture alive for the graph's lifetime, importing the same texture twice returns the same id
        [[nodiscard]] GraphTexture importTextureEXT(const Texture& texture);
        [[nodiscard]] GraphTexture importTextureEXT(const Texture& texture, const ExternalAccess& external);
        // whichever swapchain image is current when the graph records
        [[nodiscard]] GraphTexture backBuffer();
        // owned by the graph and created now, contents stay across frames, code outside the graph needs exportBuffer
        [[nodiscard]] GraphBuffer createBuffer(const GraphBufferSpec& spec);
        // the graph keeps owning the buffer, the handle is valid for the graph's lifetime
        [[nodiscard]] BufferHandle exportBuffer(GraphBuffer buffer) const;
        // non-owning, for a buffer something outside the graph creates or owns, importing it twice returns the same id
        [[nodiscard]] GraphBuffer importBufferEXT(const Buffer& buffer);
        [[nodiscard]] GraphBuffer importBufferEXT(const Buffer& buffer, const ExternalAccess& external);
        // non-owning like importBufferEXT, its storage and scratch buffers become graph buffers
        [[nodiscard]] GraphAccelerationStructure importAccelerationStructure(const AccelerationStructure& structure);

        void setOptions(const Options& options) { _options = options; }
        const Options& getOptions() const { return _options; }

        // the last compile in record order, then its culled passes, kept across reset()
        [[nodiscard]] std::span<const ScheduledPass> schedule() const { return _scheduleView; }
        // graphviz of the last compile with passes, versions, planned barriers and queues, valid until reset()
        [[nodiscard]] std::string dump() const;

        [[nodiscard]] GraphExtent createExtent(Dimensions dimensions);
        // textures following this extent resize at the next execute
        void setExtent(GraphExtent extent, Dimensions dimensions);
        // textures following this extent are allocated at least this large, passes and copies still cover only the set size
        void reserveExtent(GraphExtent extent, Dimensions capacity);
    private:
        template<typename Data, typename Cmd>
        struct BoundPass final : PassExecute {
            Data data{};
            void (*fn)(const Data&, Cmd&) = nullptr;
        };
        template<typename Data, typename Cmd>
        static void InvokePass(const PassExecute& self, CommandBuffer& cmd) {
            const auto& bound = static_cast<const BoundPass<Data, Cmd>&>(self);
            Cmd typed{ cmd };
            bound.fn(bound.data, typed);
        }
        template<typename Data, typename Cmd, typename Builder, typename Setup, typename Execute>
        void addPass(const char* pName, Setup& setup, Execute& execute) {
            static_assert(std::is_convertible_v<Execute, void (*)(const Data&, Cmd&)>, "execute must not capture and must take (const Data&, Cmd&), put what it needs in Data from setup");
            auto& bound = _arena.create<BoundPass<Data, Cmd>>();
            bound.invoke = &InvokePass<Data, Cmd>;
            bound.fn = execute;
            Builder builder{ *this, pName };
            setup(builder, bound.data);
            builder.base._passSource.execute = &bound;
            addPassDesc(std::move(builder.base._passSource));
        }
        uint32_t useVersion(GraphTexture texture, bool write);
        uint32_t useVersion(GraphBuffer buffer, bool write);
        BufferHandle handleOf(GraphBuffer buffer) const;
        GraphBuffer storageOf(GraphAccelerationStructure structure) const;
        const std::vector<uint32_t>& producersOf(uint32_t id) const;
        std::optional<uint32_t> producerOf(uint32_t id, uint32_t version) const;
        std::string_view nameOf(GraphTexture texture) const;
        uint32_t mipCountOf(GraphTexture texture) const;
        void addPassDesc(PassDesc&& desc);
#ifdef DEBUG
        void checkPushResources(const CTX& rCtx, const CompiledPass& pass, const PassMember& member, std::string_view pipeline, std::span<const PushResourceField> fields, const void* data, uint32_t size, uint32_t offset) const;
        void observeDispatch(const CompiledPass& pass, const PassMember& member) const;
        void reportObservedUses(const CompiledPass& pass, const PassMember& member) const;
        void reportDepthBlockedMerges(size_t passIdx) const;
        void reportDeclarations(CTX& rCtx, const std::vector<uint32_t>& culled_order, const std::vector<PassUses>& passUses, std::unordered_set<std::string>& findings) const;
#endif
        void addTransferDesc(PassDesc&& desc);

        TextureArea areaOf(const CTX& rCtx, const GraphTextureSpec& spec) const;
        ResolvedTexture resolve(const CTX& rCtx, const CompiledPass& pass, const PassMember& member, GraphTexture texture) const;
        TextureArea resolveArea(const CTX& rCtx, const CompiledPass& pass, const PassMember& member, GraphTexture texture) const;
        void PerformBarrierTransitions(CommandBuffer& cmd, std::span<const CompiledImageBarrier> imageBarriers, std::span<const CompiledBufferBarrier> bufferBarriers);
        void realizeDeclared(CTX& rCtx, const std::vector<uint32_t>& culledOrder, const std::vector<bool>& confined);
        void RecordTransferOps(CommandBuffer& cmd, const CompiledPass& pass) const;
        void RecordReadback(CommandBuffer& cmd, const CompiledPass& pass, const ReadbackOp& op) const;
        void RecordImageUpload(CommandBuffer& cmd, const CompiledPass& pass, const ImageUploadOp& op) const;
        static void RecordGenerateMips(VkCommandBuffer cmd, const CompiledPass& pass, const detail::AllocatedTexture& tex, Dimensions used);
        TextureShape shapeOf(const CTX& rCtx, GraphTexture texture) const;
        void planResourceAccess(const CTX& rCtx, const TextureDesc& texDesc, uint32_t version, VkImageLayout desiredLayout, const StageAccess& dstMask, CompiledPass& outPass, const PassDesc& pass, bool keepsContents) const;
        static const ImmediateCommands& ImmOf(const CTX& rCtx, QueueAffinity queue);
        // stages a barrier source may name on a queue outside the graphics family, a source from another queue is already covered by its semaphore
        static StageAccess ClampToQueue(const CTX& rCtx, QueueAffinity queue, StageAccess mask);
        // true when it made a graph texture concurrent, the caller realizes and plans again
        bool planOwnership(const CTX& rCtx);
        void planExternal(const CTX& rCtx);
        void recordExternalEntry(CommandBuffer& cmd, ImmediateCommands& imm, const ExternalUse& use);
        void recordExternalExit(CommandBuffer& cmd, ImmediateCommands& imm, const ExternalUse& use) const;
        void recordRelease(CommandBuffer& cmd, OwnershipTransfer& transfer);
        void recordAcquire(CommandBuffer& cmd, const OwnershipTransfer& transfer);
        void planPassResources(const CTX& rCtx, const PassDesc& passDesc, CompiledPass& outPass) const;
        void planAttachments(const CTX& rCtx, const PassDesc& pass_desc, CompiledPass& outPass) const;
        void bindPass(CTX& rCtx, CompiledPass& pass) const;
        std::unordered_map<TextureHandle, TextureAccessCache> _resourceTrackers;
        std::unordered_map<BufferHandle, vkutil::BufferAccessTracker> _bufferTrackers;
        std::vector<GraphResource> _textures;
        std::vector<GraphBufferResource> _buffers;
        // producers[id][v - 1] is the pass that produced version v this frame
        std::vector<std::vector<uint32_t>> _textureProducers;
        std::vector<std::vector<uint32_t>> _bufferProducers;
        CTX* _pCtx;
        Options _options;
        struct ExtentState {
            // nullopt follows the swapchain
            std::optional<Dimensions> size;
            std::optional<Dimensions> capacity;
            bool operator==(const ExtentState&) const = default;
        };
        std::vector<ExtentState> _extents{ ExtentState{} };
        // transfers and passes read the extents again while recording, so they must still match what compile allocated
        std::vector<ExtentState> _compiledExtents;
        std::vector<PassDesc> _passDescriptions;
        std::vector<CompiledPass> _compiledPasses;

        bool _hasCompiled = false;

        std::vector<ScheduledPass> _scheduleView;
        std::vector<OwnershipTransfer> _transfers;
        std::vector<uint32_t> _frameStartReleases;
        std::vector<uint32_t> _frameEndAcquires;
        std::vector<ExternalUse> _externals;

        TransientPool _transientPool;
        PassArena _arena;
        // only DEBUG builds of the library create it, the layout stays the same whatever the consumer defines
        struct DebugState;
        std::unique_ptr<DebugState> _debug;

        friend struct BasePassBuilder;
        friend class TransferBuilder;
        friend class CommandBuffer;
        friend class PassCmd;
    };
}
