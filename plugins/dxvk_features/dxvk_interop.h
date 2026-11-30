// DXVK's D3D9 interop interfaces (DXVK src/d3d9/d3d9_interfaces.h, zlib licence), as much of them as the plugin uses.
// The vtable order and the structs must match DXVK's exactly.
#pragma once
#include <d3d9.h>
#include <vulkan/vulkan.h>

struct __declspec(uuid("d56344f5-8d35-46fd-806d-94c351b472c1")) ID3D9VkInteropTexture : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetVulkanImageInfo(VkImage* pHandle, VkImageLayout* pLayout, VkImageCreateInfo* pInfo) = 0;
};

struct D3D9VkExtImageDesc {
    D3DRESOURCETYPE     Type;           // SURFACE, TEXTURE, CUBETEXTURE, VOLUMETEXTURE
    UINT                Width;
    UINT                Height;
    UINT                Depth;
    UINT                MipLevels;
    DWORD               Usage;
    D3DFORMAT           Format;
    D3DPOOL             Pool;
    D3DMULTISAMPLE_TYPE MultiSample;
    DWORD               MultiSampleQuality;
    bool                Discard;
    bool                IsAttachmentOnly;   // false: VK_IMAGE_USAGE_SAMPLED_BIT is added
    bool                IsLockable;
    VkImageUsageFlags   ImageUsage;         // extra usage
};

struct __declspec(uuid("2eaa4b89-0107-4bdb-87f7-0f541c493ce0")) ID3D9VkInteropDevice : public IUnknown {
    virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance* pInstance, VkPhysicalDevice* pPhysDev, VkDevice* pDevice) = 0;
    virtual void STDMETHODCALLTYPE GetSubmissionQueue(VkQueue* pQueue, uint32_t* pQueueIndex, uint32_t* pQueueFamilyIndex) = 0;
    virtual void STDMETHODCALLTYPE TransitionTextureLayout(ID3D9VkInteropTexture* pTexture, const VkImageSubresourceRange* pSubresources,
                                                           VkImageLayout OldLayout, VkImageLayout NewLayout) = 0;
    virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
    virtual void STDMETHODCALLTYPE LockSubmissionQueue() = 0;
    virtual void STDMETHODCALLTYPE ReleaseSubmissionQueue() = 0;
    virtual void STDMETHODCALLTYPE LockDevice() = 0;
    virtual void STDMETHODCALLTYPE UnlockDevice() = 0;
    virtual bool STDMETHODCALLTYPE WaitForResource(IDirect3DResource9* pResource, DWORD MapFlags) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateImage(const D3D9VkExtImageDesc* desc, IDirect3DResource9** ppResult) = 0;
};
