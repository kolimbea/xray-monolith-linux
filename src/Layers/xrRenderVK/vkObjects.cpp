// Base-interface methods, textures and views of the Vulkan backend (see vkObjects.h).
#include "vkObjects.h"

#include <cstring>

#include <vk_mem_alloc.h>

#include "vkFormat.h"

namespace xrvk
{
    bool iid_in(REFIID riid, std::initializer_list<GUID> ids)
    {
        for (const GUID &g : ids)
            if (riid == g)
                return true;
        return false;
    }

    HRESULT ComBase::QueryInterface(REFIID riid, void **out)
    {
        if (!out)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || has_interface(riid))
        {
            AddRef();
            *out = static_cast<IUnknown *>(this); // single inheritance: every interface shares this address
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

} // namespace xrvk

using namespace xrvk;

void ID3D11DeviceChild::GetDevice(ID3D11Device **ppDevice)
{
    if (xrvk_device)
        xrvk_device->AddRef();
    *ppDevice = xrvk_device;
}

// The engine attaches debug names (WKPDID_D3DDebugObjectName, dx10DebugName.h) to its render targets; the
// frame capture (vkCapture.cpp) reports targets by them. Other private data is accepted and dropped.
HRESULT ID3D11DeviceChild::SetPrivateData(REFGUID guid, UINT size, const void *data)
{
    // WKPDID_D3DDebugObjectName, spelled out: DEFINE_GUID only declares it here
    static const GUID debug_name = {0x429b8c22, 0x9188, 0x4b0c, {0x87, 0x42, 0xac, 0xb0, 0xbf, 0x85, 0xc2, 0x00}};
    if (!memcmp(&guid, &debug_name, sizeof(GUID)) && data && size)
        if (auto *r = dynamic_cast<ID3D11Resource *>(this))
            if (xrvk::Image *img = xrvk::image_of(r))
                img->name.assign(static_cast<const char *>(data), size);
    return S_OK;
}

void ID3D11Resource::GetType(D3D11_RESOURCE_DIMENSION *pResourceDimension)
{
    *pResourceDimension = xrvk_dimension;
}

void ID3D11View::GetResource(ID3D11Resource **ppResource)
{
    if (xrvk_resource)
        xrvk_resource->AddRef();
    *ppResource = xrvk_resource;
}
