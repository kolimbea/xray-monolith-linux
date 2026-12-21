#include "stdafx.h"
#include "svp_rtset.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"

namespace
{
    // Targets the scope pass must share with the main view, not mirror.
bool shared_target(const char* name)
{
    static const char* const shared[] = {
        r2_RT_secondVP, // the scope pass writes its result here for the lens shaders
        r2_RT_ui, "$user$ui_3d", "smap", "$user$tonemap", "$user$lum", "$user$luminance",
        // effects the scope view skips (the !IsSVPFrame() passes) but still samples: like the stock
        // scope frame it reads the main view's last result; an unwritten twin read black (dark lens)
        "$user$ssfx_bloom", "$user$blur_",
    };
    static const char* const skipped_exact[] = {
        r2_RT_ssfx_temp, r2_RT_ssfx_temp2, r2_RT_ssfx_ssr, r2_RT_ssfx_water, r2_RT_ssfx_ao, r2_RT_ssfx_il,
        r2_RT_ssfx_sss, r2_RT_ssfx_sss_tmp,
    };
    for (const char* s : shared)
        if (strstr(name, s))
            return true;
    for (const char* s : skipped_exact)
        if (!strcmp(name, s))
            return true;
    return strstr(name, "$svp") != nullptr;
}

// 0 when the size is not main/k for a power-of-two k (fixed-size LUTs, atlases, shadow maps)
    u32 screen_divisor(u32 w, u32 h, u32 main_w, u32 main_h)
    {
        for (u32 k = 1; k <= 64; k <<= 1)
            if (w == main_w / k && h == main_h / k)
                return k;
        return 0;
    }
}

bool SvpRtSet::Build(const void* owner, u32 main_w, u32 main_h, float scale)
{
    Destroy();
    clamp(scale, 0.1f, 2.f); // r__scope_native: up to the display size with an upscaler
    width = _max(u32(main_w * scale), 16u);
    height = _max(u32(main_h * scale), 16u);

    // snapshot first: creating twins inserts into the same map
    xr_vector<CRT *> stock;
    for (const auto &it : DEV->RenderTargets())
    {
        CRT *rt = it.second;
        if (!rt || !rt->pSurface || shared_target(it.first))
            continue;
        if (screen_divisor(rt->dwWidth, rt->dwHeight, main_w, main_h))
            stock.push_back(rt);
    }

    for (CRT *rt : stock)
    {
        const u32 k = screen_divisor(rt->dwWidth, rt->dwHeight, main_w, main_h);
        D3D_TEXTURE2D_DESC desc;
        rt->pSurface->GetDesc(&desc);
        string256 name;
        xr_sprintf(name, "%s$svp", rt->cName.c_str());
        Pair p;
        p.stock = rt;
        p.twin.create(name, _max(width / k, 1u), _max(height / k, 1u), rt->fmt, desc.SampleDesc.Count,
                      rt->pUAView != nullptr, desc.MipLevels > 1);
        if (!p.twin || !p.twin->pSurface)
        {
            // a half-built set would leave a stock target unmirrored and the scope pass drawing over the main view
            Msg("! [SVP] scope target %s could not be created (out of VRAM?), scope pass disabled", name);
            pairs.push_back(p);
            Destroy();
            return false;
        }
        pairs.push_back(p);
    }
    // XR_PIP_SCALE: the scene depth is no render target of the set (HW.pBaseZB or the upscaler's), so a
    // scaled scope pass gets a depth buffer of its own size (dlss::BeginSecondView hands it to SceneDepth())
    if (width != main_w || height != main_h)
    {
        depth.create("$user$scene_depth$svp", width, height, D3DFMT_D24S8);
        if (!depth || !depth->pZRT)
        {
            Msg("! [SVP] scope depth %ux%u could not be created (out of VRAM?), scope pass disabled", width, height);
            Destroy();
            return false;
        }
    }
    // collect first: creating the partners inserts into the same map
    xr_vector<std::pair<CTexture*, u32>> found;
    CTexture* scene_depth_texture = nullptr;
    for (const auto& it : DEV->Textures())
    {
        // only render-target placeholders: surface_peek() on a streamed game texture loads it, and
        // walking all of them loaded every texture of the game at once (8 GB more, out of memory)
        CTexture* t = it.second;
        if (!t || strncmp(it.first, "$user$", 6) != 0)
            continue;
        // the upscaler's scene depth as a texture (dlss_ui_depth after the scope pass's EndScene)
        if (depth && !strcmp(it.first, "$user$dlss_scene_depth"))
        {
            scene_depth_texture = t;
            continue;
        }
        ID3DBaseTexture* surface = t->surface_peek();
        if (!surface)
            continue;
        for (u32 i = 0; i < pairs.size(); ++i)
            if (surface == pairs[i].stock->pSurface && t != pairs[i].stock->pTexture._get())
                found.push_back({t, i});
    }
    for (const auto& f : found)
    {
        Alias a;
        a.texture = f.first;
        string64 name;
        xr_sprintf(name, "$user$svp_alias_%u", u32(aliases.size()));
        a.partner.create(name);
        a.partner->surface_set(pairs[f.second].twin->pSurface);
        aliases.push_back(a);
    }
    if (scene_depth_texture)
    {
        Alias a;
        a.texture = scene_depth_texture;
        a.partner.create("$user$svp_alias_depth");
        a.partner->surface_set(depth->pSurface);
        aliases.push_back(a);
    }

    built_w = main_w;
    built_h = main_h;
    built_scale = scale;
    built_owner = owner;
    Msg("* [SVP] %u scope targets, %u aliases, at %ux%u (main %ux%u)", u32(pairs.size()), u32(aliases.size()), width, height, main_w, main_h);
    return !pairs.empty();
}

void SvpRtSet::Destroy()
{
    if (swapped)
        Swap();
    pairs.clear();
    aliases.clear();
    depth.destroy();
    built_w = built_h = 0;
    built_scale = 0.f;
    built_owner = nullptr;
}

void SvpRtSet::Swap()
{
    for (Pair &p : pairs)
        if (p.twin)
            p.stock->swap_storage(*p.twin);
    for (Alias& a : aliases)
        a.texture->surface_swap(*a.partner);
    swapped = !swapped;
}
