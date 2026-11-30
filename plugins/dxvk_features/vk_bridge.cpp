#include "vk_bridge.hpp"
#include <windows.h>

namespace vk_bridge {

void Image::release() {
    if (interop) { interop->Release(); interop = nullptr; }
    if (texture) { texture->Release(); texture = nullptr; }
    image = VK_NULL_HANDLE;
    layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool Bridge::init(IDirect3DDevice9* device) {
    shutdown();
    if (!device || FAILED(device->QueryInterface(__uuidof(ID3D9VkInteropDevice), reinterpret_cast<void**>(&m_interop))) ||
        !m_interop) {
        m_why = "not DXVK (no Vulkan interop on the device)";
        return false;
    }
    m_interop->GetVulkanHandles(&m_instance, &m_physical, &m_device);
    uint32_t index = 0;
    m_interop->GetSubmissionQueue(&m_queue, &index, &m_family);
    // DXVK loads the Vulkan loader; the device's functions come through it
    HMODULE loader = GetModuleHandleA("vulkan-1.dll");
    auto gipa = loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr")) : nullptr;
    m_fn.GetDeviceProcAddr = gipa ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(m_instance, "vkGetDeviceProcAddr")) : nullptr;
    if (!m_device || !m_queue || !m_fn.GetDeviceProcAddr) {
        m_why = "DXVK, but no Vulkan device / queue / vkGetDeviceProcAddr";
        shutdown();
        return false;
    }
    bool all = true;
    auto load = [&](auto& slot, const char* name) {
        slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(m_fn.GetDeviceProcAddr(m_device, name));
        if (!slot) { all = false; m_why = std::string("no ") + name; }
    };
    load(m_fn.CreateCommandPool, "vkCreateCommandPool");
    load(m_fn.DestroyCommandPool, "vkDestroyCommandPool");
    load(m_fn.AllocateCommandBuffers, "vkAllocateCommandBuffers");
    load(m_fn.ResetCommandBuffer, "vkResetCommandBuffer");
    load(m_fn.BeginCommandBuffer, "vkBeginCommandBuffer");
    load(m_fn.EndCommandBuffer, "vkEndCommandBuffer");
    load(m_fn.CreateFence, "vkCreateFence");
    load(m_fn.DestroyFence, "vkDestroyFence");
    load(m_fn.WaitForFences, "vkWaitForFences");
    load(m_fn.ResetFences, "vkResetFences");
    load(m_fn.QueueSubmit, "vkQueueSubmit");
    load(m_fn.CmdPipelineBarrier, "vkCmdPipelineBarrier");
    load(m_fn.CmdClearColorImage, "vkCmdClearColorImage");
    if (!all) { shutdown(); return false; }

    VkCommandPoolCreateInfo pi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = m_family;
    if (m_fn.CreateCommandPool(m_device, &pi, nullptr, &m_pool) != VK_SUCCESS) { m_why = "vkCreateCommandPool failed"; shutdown(); return false; }
    VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    ai.commandPool = m_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = kFrames;
    if (m_fn.AllocateCommandBuffers(m_device, &ai, m_cmd) != VK_SUCCESS) { m_why = "vkAllocateCommandBuffers failed"; shutdown(); return false; }
    VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (VkFence& f : m_fence)
        if (m_fn.CreateFence(m_device, &fi, nullptr, &f) != VK_SUCCESS) { m_why = "vkCreateFence failed"; shutdown(); return false; }
    m_ready = true;
    m_why.clear();
    return true;
}

void Bridge::shutdown() {
    if (m_device && m_fn.WaitForFences) {
        for (VkFence& f : m_fence)
            if (f) { m_fn.WaitForFences(m_device, 1, &f, VK_TRUE, UINT64_MAX); m_fn.DestroyFence(m_device, f, nullptr); f = VK_NULL_HANDLE; }
        if (m_pool) { m_fn.DestroyCommandPool(m_device, m_pool, nullptr); m_pool = VK_NULL_HANDLE; }
    }
    for (VkCommandBuffer& c : m_cmd) c = VK_NULL_HANDLE;
    if (m_interop) { m_interop->Release(); m_interop = nullptr; }
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_ready = false;
}

bool Bridge::create_image(UINT width, UINT height, D3DFORMAT format, VkImageUsageFlags usage, Image& out) {
    out.release();
    if (!m_ready) return false;
    D3D9VkExtImageDesc d{};
    d.Type = D3DRTYPE_TEXTURE;
    d.Width = width;
    d.Height = height;
    d.Depth = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.Pool = D3DPOOL_DEFAULT;
    d.MultiSample = D3DMULTISAMPLE_NONE;
    d.IsAttachmentOnly = false;
    d.ImageUsage = usage;
    IDirect3DResource9* res = nullptr;
    if (FAILED(m_interop->CreateImage(&d, &res)) || !res) return false;
    if (FAILED(res->QueryInterface(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&out.texture))) ||
        FAILED(res->QueryInterface(__uuidof(ID3D9VkInteropTexture), reinterpret_cast<void**>(&out.interop)))) {
        res->Release();
        out.release();
        return false;
    }
    res->Release();
    VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    if (FAILED(out.interop->GetVulkanImageInfo(&out.image, &out.layout, &ci)) || !out.image) { out.release(); return false; }
    out.format = ci.format;
    out.width = width;
    out.height = height;
    return true;
}

bool Bridge::run(const std::vector<Image*>& images, const std::function<void(VkCommandBuffer)>& record) {
    if (!m_ready) return false;
    const VkImageSubresourceRange all{ VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    const int slot = m_next;
    m_next = (m_next + 1) % kFrames;
    VkCommandBuffer cmd = m_cmd[slot];
    m_fn.WaitForFences(m_device, 1, &m_fence[slot], VK_TRUE, UINT64_MAX);   // (two frames back: normally done)
    m_fn.ResetFences(m_device, 1, &m_fence[slot]);
    m_fn.ResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    m_fn.BeginCommandBuffer(cmd, &bi);
    // everything DXVK did before (in submission order) is done and visible before ours
    VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    m_fn.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    record(cmd);
    // ours is done and visible before DXVK's later work
    m_fn.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    m_fn.EndCommandBuffer(cmd);

    for (Image* im : images) m_interop->TransitionTextureLayout(im->interop, &all, im->layout, VK_IMAGE_LAYOUT_GENERAL);
    m_interop->FlushRenderingCommands();
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    m_interop->LockSubmissionQueue();
    const VkResult r = m_fn.QueueSubmit(m_queue, 1, &si, m_fence[slot]);
    m_interop->ReleaseSubmissionQueue();
    for (Image* im : images) m_interop->TransitionTextureLayout(im->interop, &all, VK_IMAGE_LAYOUT_GENERAL, im->layout);
    if (r != VK_SUCCESS) {   // (its fence will never signal: stop rather than wait on it)
        m_why = "vkQueueSubmit failed (" + std::to_string(static_cast<int>(r)) + ")";
        m_ready = false;
        return false;
    }
    return true;
}

} // namespace vk_bridge
