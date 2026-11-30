//
// Created by Hayden Rivas on 10/1/25.
//

#pragma once

#include "mythril/ObjectHandles.h"
#include "mythril/SwapchainSpec.h"

#include <volk.h>

namespace mythril {
    class CTX;
    namespace detail {
        class AllocatedTexture;
    }

    class Swapchain final {
    public:
        explicit Swapchain(CTX& ctx, SwapchainSpec args);
        ~Swapchain();

    public:
        // VK_NULL_HANDLE when out of date, no image was acquired
        VkSemaphore acquire();
        // the frame's submit signals this, present waits on it
        VkSemaphore presentSemaphore() const { return _vkPresentSemaphores[_imageIndex]; }
        void present();

    public:
        uint32_t getNumOfSwapchainImages() const { return _numSwapchainImages; }
        bool isDirty() const { return _isDirty; }
        uint32_t getCurrentImageIndex() const { return _imageIndex; }
        uint32_t getCurrentFrameIndex() const { return _frameIndex; }
        const TextureHandle& getCurrentSwapchainTextureHandle() const { return _swapchainTextures[_imageIndex]; }
        const TextureHandle& getSwapchainTextureHandle(uint32_t index) const { return _swapchainTextures[index]; }
        VkExtent2D getSwapchainExtent() const { return _vkExtent2D; }

        // cause why not
        VkPresentModeKHR getPresentMode() const { return _vkPresentMode; }
        VkColorSpaceKHR getColorSpace() const { return _vkColorSpace; }
        VkFormat getFormat() const { return _vkImageFormat; }
    private:
        VkSwapchainKHR _vkSwapchain = VK_NULL_HANDLE;
        VkExtent2D _vkExtent2D = {};
        VkFormat _vkImageFormat = VK_FORMAT_UNDEFINED;
        // just for reading
        VkColorSpaceKHR _vkColorSpace;
        VkPresentModeKHR _vkPresentMode;

        // we will index by either the index of the swapchain image or the frame index,
        // these can be different
        // indexed by _imageIndex
        TextureHandle _swapchainTextures[kMAX_SWAPCHAIN_IMAGES] = {};
        VkSemaphore _vkPresentSemaphores[kMAX_SWAPCHAIN_IMAGES] = {};

        // indexed by _frameIndex
        VkSemaphore _vkAcquireSemaphores[kNUM_FRAMES_IN_FLIGHT] = {};
        VkFence _vkAcquireFences[kNUM_FRAMES_IN_FLIGHT] = {}; // totally optional

        uint32_t _imageIndex = 0; // not directly altered, from vkAcquireNextImage
        uint8_t _frameIndex = 0; // 0 .. kNumFramesInFlight-1
        uint32_t _numSwapchainImages = 0; // set once and never changes!!
        bool _isDirty = false;
        bool _getNextImage = true;

        CTX& _ctx; // injection, todo remove this requirement
        friend class CTX;
        friend class CommandBuffer;
    };
} // namespace mythril
