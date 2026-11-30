// vk_bridge: the plugin's Vulkan work on DXVK's own device and queue (Vibed\DXVK\README.md, step 0).
//
// DXVK's interop (dxvk_interop.h) gives the VkDevice, the queue DXVK submits to and the VkImage behind any D3D9
// texture. A frame's Vulkan work goes like this (render thread, inside one of the plugin API's render callbacks):
//   1. the textures it touches are moved to the layout it needs (TransitionTextureLayout, recorded in DXVK's stream),
//   2. DXVK's recorded work is submitted (FlushRenderingCommands), so ours lands after the game's draws so far,
//   3. our command buffer goes to the same queue under DXVK's queue lock,
//   4. the textures go back to DXVK's layout (recorded in DXVK's stream: its later draws see our results).
// Command buffers are reused in a ring of kFrames with a fence each.
#pragma once
#include "dxvk_interop.h"
#include <functional>
#include <string>
#include <vector>

namespace vk_bridge {

// device functions the plugin uses (loaded from DXVK's device through vkGetDeviceProcAddr)
struct Fn {
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
    PFN_vkCreateCommandPool CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
    PFN_vkCreateFence CreateFence = nullptr;
    PFN_vkDestroyFence DestroyFence = nullptr;
    PFN_vkWaitForFences WaitForFences = nullptr;
    PFN_vkResetFences ResetFences = nullptr;
    PFN_vkQueueSubmit QueueSubmit = nullptr;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
    PFN_vkCmdClearColorImage CmdClearColorImage = nullptr;
};

// a D3D9 texture made through the interop, with its VkImage
struct Image {
    IDirect3DTexture9*     texture = nullptr;
    ID3D9VkInteropTexture* interop = nullptr;
    VkImage                image = VK_NULL_HANDLE;
    VkImageLayout          layout = VK_IMAGE_LAYOUT_UNDEFINED;   // DXVK's layout for it between our passes
    VkFormat               format = VK_FORMAT_UNDEFINED;
    UINT                   width = 0, height = 0;
    void release();
};

class Bridge {
public:
    // false = no DXVK (plain D3D9 or another d3d9.dll); why() says what failed
    bool init(IDirect3DDevice9* device);
    void shutdown();
    bool ready() const { return m_ready; }
    const std::string& why() const { return m_why; }
    const Fn& fn() const { return m_fn; }
    VkDevice device() const { return m_device; }

    // a texture DXVK makes for D3D9 with extra Vulkan usage (D3DPOOL_DEFAULT: release it on reset)
    bool create_image(UINT width, UINT height, D3DFORMAT format, VkImageUsageFlags usage, Image& out);
    // records one command buffer with `record` and submits it in DXVK's stream; `images` are put in GENERAL for it
    // (the barriers around the recorded commands are added here)
    bool run(const std::vector<Image*>& images, const std::function<void(VkCommandBuffer)>& record);

private:
    static constexpr int kFrames = 3;
    bool                  m_ready = false;
    std::string           m_why;
    ID3D9VkInteropDevice* m_interop = nullptr;
    VkInstance            m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice      m_physical = VK_NULL_HANDLE;
    VkDevice              m_device = VK_NULL_HANDLE;
    VkQueue               m_queue = VK_NULL_HANDLE;
    uint32_t              m_family = 0;
    Fn                    m_fn;
    VkCommandPool         m_pool = VK_NULL_HANDLE;
    VkCommandBuffer       m_cmd[kFrames] = {};
    VkFence               m_fence[kFrames] = {};
    int                   m_next = 0;
};

} // namespace vk_bridge
