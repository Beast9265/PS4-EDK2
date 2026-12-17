// SPDX-License-Identifier: MIT
// D3DDDI_DEVICEFUNCS of the D3D9 DDI: each entry translates to the engine's IDirect3DDevice9 (docs/d3d9-ddi.md).
// The runtime has validated the arguments; this layer translates and keeps the few pieces of state the DDI and the
// API disagree on (Device9::State).
#include "device9.h"
#include <cstring>
#include <algorithm>
#include <cstdio>

namespace bc250::umd::d3d9 {
namespace {

Device9 *dev(HANDLE h) { return static_cast<Device9 *>(h); }
Resource9 *res(HANDLE h) { return static_cast<Resource9 *>(h); }

// Every entry runs inside the device's RuntimeDomain: hosted RADV calls runtime callbacks from inside engine calls.
// PS4_D3D9_TRACE=1: every entry logged by name.
bool tracing() {
    static int on = -1;
    if (on < 0) { char v[4]; on = GetEnvironmentVariableA("PS4_D3D9_TRACE", v, sizeof(v)) ? 1 : 0; }
    return on == 1;
}
#define ENTER(h) if (tracing() && (std::strncmp(__func__, "set_", 4) || !std::strcmp(__func__, "set_render_target") || \
                       !std::strcmp(__func__, "set_depth_stencil"))) log("%s", __func__); \
    Device9 *d = dev(h); if (!d || !d->d3d()) return E_INVALIDARG; RuntimeDomain::Scope scope_(d->domain()); \
    IDirect3DDevice9 *api = d->d3d(); (void)api

DWORD usage_of(const D3DDDI_RESOURCEFLAGS &f) {
    DWORD u = 0;
    if (f.RenderTarget) u |= D3DUSAGE_RENDERTARGET;
    if (f.ZBuffer) u |= D3DUSAGE_DEPTHSTENCIL;
    if (f.Dynamic) u |= D3DUSAGE_DYNAMIC;
    if (f.AutogenMipmap) u |= D3DUSAGE_AUTOGENMIPMAP;
    if (f.Points) u |= D3DUSAGE_POINTS;
    if (f.NPatches) u |= D3DUSAGE_NPATCHES;
    if (f.RtPatches) u |= D3DUSAGE_RTPATCHES;
    if (f.DMap) u |= D3DUSAGE_DMAP;
    return u;
}

// The engine pool of a DDI resource. The runtime fills video-memory resources through Lock (it keeps the API's
// MANAGED copies itself), so those that are not attachments are lockable engine resources: MANAGED, or DEFAULT
// with DYNAMIC for dynamic ones.
D3DPOOL pool_of(const D3DDDIARG_CREATERESOURCE &a, DWORD &usage) {
    if (a.Pool == D3DDDIPOOL_SYSTEMMEM) return D3DPOOL_SYSTEMMEM;
    if (a.Flags.RenderTarget || a.Flags.ZBuffer) return D3DPOOL_DEFAULT;
    if (a.Flags.Dynamic) return D3DPOOL_DEFAULT;
    usage &= ~DWORD(D3DUSAGE_DYNAMIC);
    return D3DPOOL_MANAGED;
}

IDirect3DSurface9 *surface_of(Resource9 &r, UINT sub) {
    if (r.kind == Resource9::Kind::surface) return r.surfaces.empty() ? nullptr : r.surfaces[0];
    if (r.kind != Resource9::Kind::texture && r.kind != Resource9::Kind::cube) return nullptr;
    if (r.surfaces.size() <= sub) r.surfaces.resize(sub + 1, nullptr);
    if (!r.surfaces[sub]) {
        IDirect3DSurface9 *s = nullptr;
        if (r.kind == Resource9::Kind::texture)
            static_cast<IDirect3DTexture9 *>(r.object)->GetSurfaceLevel(sub, &s);
        else
            static_cast<IDirect3DCubeTexture9 *>(r.object)->GetCubeMapSurface(D3DCUBEMAP_FACES(sub / r.levels), sub % r.levels, &s);
        r.surfaces[sub] = s;
    }
    return r.surfaces[sub];
}

DWORD lock_flags(const D3DDDI_LOCKFLAGS &f) {
    DWORD flags = 0;
    if (f.ReadOnly) flags |= D3DLOCK_READONLY;
    if (f.NoOverwrite) flags |= D3DLOCK_NOOVERWRITE;
    if (f.Discard) flags |= D3DLOCK_DISCARD;
    if (f.DoNotWait) flags |= D3DLOCK_DONOTWAIT;
    return flags;
}

HRESULT write_initial(Resource9 &r, const D3DDDIARG_CREATERESOURCE &a) {
    for (UINT i = 0; i < a.SurfCount; ++i) {
        const auto &s = a.pSurfList[i];
        if (!s.pSysMem) continue;
        if (r.kind == Resource9::Kind::vertex || r.kind == Resource9::Kind::index) {
            void *p = nullptr;
            HRESULT hr = r.kind == Resource9::Kind::vertex
                ? static_cast<IDirect3DVertexBuffer9 *>(r.object)->Lock(0, 0, &p, 0)
                : static_cast<IDirect3DIndexBuffer9 *>(r.object)->Lock(0, 0, &p, 0);
            if (FAILED(hr)) return hr;
            std::memcpy(p, s.pSysMem, s.Width);
            r.kind == Resource9::Kind::vertex ? static_cast<IDirect3DVertexBuffer9 *>(r.object)->Unlock()
                                              : static_cast<IDirect3DIndexBuffer9 *>(r.object)->Unlock();
            continue;
        }
        if (r.kind == Resource9::Kind::volume) {
            D3DLOCKED_BOX box{};
            auto *v = static_cast<IDirect3DVolumeTexture9 *>(r.object);
            if (FAILED(v->LockBox(i, &box, nullptr, 0))) continue;
            for (UINT z = 0; z < s.Depth; ++z)
                for (UINT y = 0; y < s.Height; ++y)
                    std::memcpy(static_cast<BYTE *>(box.pBits) + z * box.SlicePitch + y * box.RowPitch,
                        static_cast<const BYTE *>(s.pSysMem) + z * s.SysMemSlicePitch + y * s.SysMemPitch,
                        std::min<UINT>(box.RowPitch, s.SysMemPitch));
            v->UnlockBox(i);
            continue;
        }
        IDirect3DSurface9 *surface = surface_of(r, i);
        if (!surface) continue;
        D3DLOCKED_RECT lr{};
        if (FAILED(surface->LockRect(&lr, nullptr, 0))) continue;
        D3DSURFACE_DESC desc{};
        surface->GetDesc(&desc);
        // block-compressed rows: the runtime's pitch covers a row of blocks
        const bool bc = desc.Format == D3DFMT_DXT1 || desc.Format == D3DFMT_DXT2 || desc.Format == D3DFMT_DXT3 ||
                        desc.Format == D3DFMT_DXT4 || desc.Format == D3DFMT_DXT5;
        const UINT rows = bc ? (s.Height + 3) / 4 : s.Height;
        for (UINT y = 0; y < rows; ++y)
            std::memcpy(static_cast<BYTE *>(lr.pBits) + y * lr.Pitch, static_cast<const BYTE *>(s.pSysMem) + y * s.SysMemPitch,
                        std::min<UINT>(UINT(lr.Pitch), s.SysMemPitch));
        surface->UnlockRect();
    }
    return S_OK;
}

HRESULT create_resource_common(Device9 &d, IDirect3DDevice9 *api, D3DDDIARG_CREATERESOURCE &a) {
    if (!a.pSurfList || !a.SurfCount) return E_INVALIDARG;
    auto r = std::make_unique<Resource9>();
    r->format = D3DFORMAT(a.Format);
    r->pool = a.Pool;
    r->flags = a.Flags;
    r->width = a.pSurfList[0].Width; r->height = a.pSurfList[0].Height; r->depth = a.pSurfList[0].Depth;
    r->levels = a.MipLevels ? a.MipLevels : 1;
    DWORD usage = usage_of(a.Flags);
    const D3DPOOL pool = pool_of(a, usage);
    HRESULT hr = S_OK;
    // A primary (fullscreen: the runtime's flip chain, created with the Texture flag too) lives on a runtime allocation,
    // the one SetDisplayMode and pfnPresentCb name.
    if (a.Flags.Primary && a.Pool != D3DDDIPOOL_SYSTEMMEM && a.MultisampleType == D3DDDIMULTISAMPLE_NONE) {
        r->kind = Resource9::Kind::surface;
        r->levels = 1;
        hr = d.create_runtime_surface(*r, a.VidPnSourceId, a.hResource);
        if (FAILED(hr)) log("primary %ux%u format %u on a runtime allocation: 0x%08lX", r->width, r->height,
                            unsigned(a.Format), hr);
    } else if (a.Flags.VertexBuffer) {
        r->kind = Resource9::Kind::vertex; r->bytes = r->width;
        IDirect3DVertexBuffer9 *vb = nullptr;
        hr = api->CreateVertexBuffer(r->bytes, usage & ~DWORD(D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL), 0, pool, &vb, nullptr);
        r->object = vb;
    } else if (a.Flags.IndexBuffer) {
        r->kind = Resource9::Kind::index; r->bytes = r->width;
        IDirect3DIndexBuffer9 *ib = nullptr;
        hr = api->CreateIndexBuffer(r->bytes, usage & ~DWORD(D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL),
            a.Format == D3DDDIFMT_INDEX32 ? D3DFMT_INDEX32 : D3DFMT_INDEX16, pool, &ib, nullptr);
        r->object = ib;
    } else if (a.Flags.Texture && a.Flags.CubeMap) {
        r->kind = Resource9::Kind::cube;
        r->levels = std::max(1u, a.SurfCount / 6);
        IDirect3DCubeTexture9 *t = nullptr;
        hr = api->CreateCubeTexture(r->width, r->levels, usage, r->format, pool, &t, nullptr);
        r->object = t;
    } else if (a.Flags.Texture && a.Flags.Volume) {
        r->kind = Resource9::Kind::volume;
        r->levels = a.SurfCount;
        IDirect3DVolumeTexture9 *t = nullptr;
        hr = api->CreateVolumeTexture(r->width, r->height, r->depth, r->levels, usage, r->format, pool, &t, nullptr);
        r->object = t;
    } else if (a.Flags.Texture) {
        r->kind = Resource9::Kind::texture;
        r->levels = a.SurfCount;
        IDirect3DTexture9 *t = nullptr;
        hr = api->CreateTexture(r->width, r->height, r->levels, usage, r->format, pool, &t, nullptr);
        r->object = t;
    } else {
        r->kind = Resource9::Kind::surface;
        IDirect3DSurface9 *s = nullptr;
        const bool presentable = (a.Flags.Primary || a.Flags.RenderTarget) && a.Pool != D3DDDIPOOL_SYSTEMMEM &&
                                 a.MultisampleType == D3DDDIMULTISAMPLE_NONE && !a.Flags.ZBuffer;
        if (presentable && SUCCEEDED(d.create_runtime_surface(*r, a.VidPnSourceId, a.hResource))) {
            // a runtime allocation: pfnPresentCb can name it
        } else if (a.Flags.ZBuffer) {
            hr = api->CreateDepthStencilSurface(r->width, r->height, r->format, D3DMULTISAMPLE_TYPE(a.MultisampleType),
                a.MultisampleQuality, FALSE, &s, nullptr);
        } else if (a.Flags.RenderTarget || a.Flags.Primary) {
            hr = api->CreateRenderTarget(r->width, r->height, r->format, D3DMULTISAMPLE_TYPE(a.MultisampleType),
                a.MultisampleQuality, !a.Flags.NotLockable, &s, nullptr);
        } else {
            hr = api->CreateOffscreenPlainSurface(r->width, r->height, r->format,
                a.Pool == D3DDDIPOOL_SYSTEMMEM ? D3DPOOL_SYSTEMMEM : D3DPOOL_DEFAULT, &s, nullptr);
        }
        if (s) { r->object = s; s->AddRef(); r->surfaces.assign(1, s); }
    }
    if (tracing()) log("CreateResource surfaces %u (runtime handle %p)", a.SurfCount, a.hResource);
    if (FAILED(hr) || !r->object) {
        log("CreateResource failed 0x%08lX: format %u pool %u flags 0x%08X %ux%ux%u levels %u surfaces %u", hr,
            unsigned(a.Format), unsigned(a.Pool), a.Flags.Value, r->width, r->height, r->depth, a.MipLevels, a.SurfCount);
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }
    if (a.Pool == D3DDDIPOOL_SYSTEMMEM)
        for (UINT i = 0; i < a.SurfCount; ++i)
            r->user.push_back({const_cast<void *>(a.pSurfList[i].pSysMem), a.pSurfList[i].SysMemPitch,
                               a.pSurfList[i].SysMemSlicePitch, a.pSurfList[i].Width, a.pSurfList[i].Height,
                               a.pSurfList[i].Depth});
    write_initial(*r, a);
    if (tracing()) log("CreateResource: kind %d format %u pool %u flags 0x%08X %ux%u levels %u runtime %d", int(r->kind),
                       unsigned(a.Format), unsigned(a.Pool), a.Flags.Value, r->width, r->height, r->levels, r->runtime ? 1 : 0);
    a.hResource = r.release();
    return S_OK;
}

void release_resource(Device9 &d, Resource9 *r) {
    if (!r) return;
    if (r->runtime) d.close_runtime_surface(*r);
    for (auto *s : r->surfaces) if (s) s->Release();
    r->surfaces.clear();
    if (r->object) r->object->Release();
    delete r;
}

// System-memory resources live in the runtime's memory; the engine keeps a copy. Before the GPU reads one the copy
// takes the runtime's bytes (sync_in), after the GPU wrote one the runtime's memory takes the copy (sync_out).
void sync_surface(Resource9 &r, UINT sub, bool in) {
    if (sub >= r.user.size() || !r.user[sub].data) return;
    const auto &u = r.user[sub];
    if (r.kind == Resource9::Kind::vertex || r.kind == Resource9::Kind::index) {
        void *p = nullptr;
        HRESULT hr = r.kind == Resource9::Kind::vertex
            ? static_cast<IDirect3DVertexBuffer9 *>(r.object)->Lock(0, 0, &p, in ? 0 : D3DLOCK_READONLY)
            : static_cast<IDirect3DIndexBuffer9 *>(r.object)->Lock(0, 0, &p, in ? 0 : D3DLOCK_READONLY);
        if (FAILED(hr)) return;
        in ? std::memcpy(p, u.data, r.bytes) : std::memcpy(u.data, p, r.bytes);
        r.kind == Resource9::Kind::vertex ? static_cast<IDirect3DVertexBuffer9 *>(r.object)->Unlock()
                                          : static_cast<IDirect3DIndexBuffer9 *>(r.object)->Unlock();
        return;
    }
    if (r.kind == Resource9::Kind::volume) return;
    IDirect3DSurface9 *s = surface_of(r, sub);
    if (!s) return;
    D3DSURFACE_DESC desc{};
    s->GetDesc(&desc);
    D3DLOCKED_RECT lr{};
    if (FAILED(s->LockRect(&lr, nullptr, in ? 0 : D3DLOCK_READONLY))) return;
    const bool bc = desc.Format == D3DFMT_DXT1 || desc.Format == D3DFMT_DXT2 || desc.Format == D3DFMT_DXT3 ||
                    desc.Format == D3DFMT_DXT4 || desc.Format == D3DFMT_DXT5;
    const UINT rows = bc ? (desc.Height + 3) / 4 : desc.Height;
    const UINT bytes = std::min<UINT>(UINT(lr.Pitch), u.pitch);
    for (UINT y = 0; y < rows; ++y) {
        BYTE *e = static_cast<BYTE *>(lr.pBits) + y * lr.Pitch, *m = static_cast<BYTE *>(u.data) + y * u.pitch;
        in ? std::memcpy(e, m, bytes) : std::memcpy(m, e, bytes);
    }
    s->UnlockRect();
}
void sync_in(Resource9 &r, UINT sub) { if (!r.user.empty()) sync_surface(r, sub, true); }
void sync_out(Resource9 &r, UINT sub) { if (!r.user.empty()) sync_surface(r, sub, false); }

// ---- resources ----

HRESULT APIENTRY create_resource(HANDLE h, D3DDDIARG_CREATERESOURCE *a) {
    ENTER(h);
    return a ? create_resource_common(*d, api, *a) : E_INVALIDARG;
}

// PS4_D3D9_TRACE: who in the runtime called us (module+offset of each return address)
void trace_stack(const char *tag) {
    void *frames[20];
    const USHORT n = RtlCaptureStackBackTrace(1, 20, frames, nullptr);
    char line[1024]; int at = 0;
    for (USHORT i = 0; i < n && at < 960; ++i) {
        HMODULE m = nullptr; char path[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(frames[i]), &m) && m) GetModuleFileNameA(m, path, sizeof(path));
        const char *base = std::strrchr(path, '\\');
        at += std::snprintf(line + at, sizeof(line) - at, " %s+0x%zX", base ? base + 1 : path,
                            size_t(static_cast<BYTE *>(frames[i]) - reinterpret_cast<BYTE *>(m)));
    }
    log("%s stack:%s", tag, line);
}

HRESULT APIENTRY create_resource2(HANDLE h, D3DDDIARG_CREATERESOURCE2 *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    D3DDDIARG_CREATERESOURCE base{};
    std::memcpy(&base, a, sizeof(base));   // CREATERESOURCE2 is CREATERESOURCE with Flags2 appended
    HRESULT hr = create_resource_common(*d, api, base);
    a->hResource = base.hResource;
    if (tracing() && base.Flags.Primary) trace_stack("CreateResource2 primary");
    return hr;
}

HRESULT APIENTRY destroy_resource(HANDLE h, HANDLE resource) {
    ENTER(h);
    Resource9 *r = res(resource);
    if (tracing() && r && r->flags.Primary) trace_stack("DestroyResource primary");
    // unbind what the runtime may still have bound in the engine
    for (auto &s : d->state.streams) if (s.buffer == r) s = {};
    if (d->state.indices == r) d->state.indices = nullptr;
    release_resource(*d, r);
    return S_OK;
}

HRESULT APIENTRY lock(HANDLE h, D3DDDIARG_LOCK *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    if (a->Flags.NotifyOnly) return S_OK;
    Resource9 *r = res(a->hResource);
    if (!r) return E_INVALIDARG;
    // A system-memory resource is the runtime's own memory: hand it back as it is, no engine lock, no GPU wait.
    if (!r->user.empty() && a->SubResourceIndex < r->user.size() && r->user[a->SubResourceIndex].data) {
        const auto &u = r->user[a->SubResourceIndex];
        BYTE *p = static_cast<BYTE *>(u.data);
        if ((r->kind == Resource9::Kind::vertex || r->kind == Resource9::Kind::index) && a->Flags.RangeValid)
            p += a->Range.Offset;
        else if (a->Flags.AreaValid && u.width)
            p += a->Area.top * u.pitch + a->Area.left * (u.pitch / u.width);
        else if (a->Flags.BoxValid && u.width)
            p += a->Box.Front * u.slice_pitch + a->Box.Top * u.pitch + a->Box.Left * (u.pitch / u.width);
        a->pSurfData = p; a->Pitch = u.pitch ? u.pitch : r->bytes; a->SlicePitch = u.slice_pitch;
        return S_OK;
    }
    const DWORD flags = lock_flags(a->Flags);
    HRESULT hr;
    switch (r->kind) {
    case Resource9::Kind::vertex:
    case Resource9::Kind::index: {
        void *p = nullptr;
        const UINT offset = a->Flags.RangeValid ? a->Range.Offset : 0, size = a->Flags.RangeValid ? a->Range.Size : 0;
        hr = r->kind == Resource9::Kind::vertex ? static_cast<IDirect3DVertexBuffer9 *>(r->object)->Lock(offset, size, &p, flags)
                                                : static_cast<IDirect3DIndexBuffer9 *>(r->object)->Lock(offset, size, &p, flags);
        a->pSurfData = p; a->Pitch = r->bytes; a->SlicePitch = r->bytes;
        break;
    }
    case Resource9::Kind::volume: {
        D3DLOCKED_BOX box{};
        D3DBOX b{a->Box.Left, a->Box.Top, a->Box.Right, a->Box.Bottom, a->Box.Front, a->Box.Back};
        hr = static_cast<IDirect3DVolumeTexture9 *>(r->object)->LockBox(a->SubResourceIndex, &box,
            a->Flags.BoxValid ? &b : nullptr, flags);
        a->pSurfData = box.pBits; a->Pitch = box.RowPitch; a->SlicePitch = box.SlicePitch;
        break;
    }
    default: {
        IDirect3DSurface9 *s = surface_of(*r, a->SubResourceIndex);
        if (!s) return E_INVALIDARG;
        D3DLOCKED_RECT lr{};
        hr = s->LockRect(&lr, a->Flags.AreaValid ? &a->Area : nullptr, flags);
        a->pSurfData = lr.pBits; a->Pitch = lr.Pitch; a->SlicePitch = 0;
        break;
    }
    }
    if (FAILED(hr) && hr != D3DERR_WASSTILLDRAWING)
        log("Lock failed 0x%08lX: kind %d format %u sub %u flags 0x%08X", hr, int(r->kind), unsigned(r->format),
            a->SubResourceIndex, a->Flags.Value);
    return hr;
}

HRESULT APIENTRY unlock(HANDLE h, const D3DDDIARG_UNLOCK *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    if (a->Flags.NotifyOnly) return S_OK;
    Resource9 *r = res(a->hResource);
    if (!r) return E_INVALIDARG;
    if (!r->user.empty() && a->SubResourceIndex < r->user.size() && r->user[a->SubResourceIndex].data) return S_OK;
    switch (r->kind) {
    case Resource9::Kind::vertex: return static_cast<IDirect3DVertexBuffer9 *>(r->object)->Unlock();
    case Resource9::Kind::index: return static_cast<IDirect3DIndexBuffer9 *>(r->object)->Unlock();
    case Resource9::Kind::volume: return static_cast<IDirect3DVolumeTexture9 *>(r->object)->UnlockBox(a->SubResourceIndex);
    default: {
        IDirect3DSurface9 *s = surface_of(*r, a->SubResourceIndex);
        return s ? s->UnlockRect() : E_INVALIDARG;
    }
    }
}

HRESULT APIENTRY generate_mips(HANDLE h, const D3DDDIARG_GENERATEMIPSUBLEVELS *a) {
    ENTER(h);
    Resource9 *r = a ? res(a->hResource) : nullptr;
    if (!r || r->kind == Resource9::Kind::surface || r->kind == Resource9::Kind::vertex || r->kind == Resource9::Kind::index)
        return E_INVALIDARG;
    auto *t = static_cast<IDirect3DBaseTexture9 *>(r->object);
    t->SetAutoGenFilterType(D3DTEXTUREFILTERTYPE(a->Filter));
    t->GenerateMipSubLevels();
    return S_OK;
}

// ---- copies ----

// One surface to another, whatever the pools: StretchRect between video surfaces, UpdateSurface from system to
// video memory, GetRenderTargetData back, and the CPU between lockable surfaces (MANAGED and SYSTEMMEM).
HRESULT copy_surface(IDirect3DDevice9 *api, IDirect3DSurface9 *src, const RECT *srcRect, IDirect3DSurface9 *dst,
                     const RECT *dstRect, D3DTEXTUREFILTERTYPE filter) {
    D3DSURFACE_DESC sd{}, dd{};
    src->GetDesc(&sd); dst->GetDesc(&dd);
    const bool srcSys = sd.Pool == D3DPOOL_SYSTEMMEM, dstSys = dd.Pool == D3DPOOL_SYSTEMMEM;
    const bool dstCpu = dd.Pool == D3DPOOL_MANAGED || dstSys;
    if (!srcSys && !dstCpu) return api->StretchRect(src, srcRect, dst, dstRect, filter);
    if (srcSys && dd.Pool == D3DPOOL_DEFAULT) {
        POINT p{dstRect ? dstRect->left : 0, dstRect ? dstRect->top : 0};
        return api->UpdateSurface(src, srcRect, dst, dstRect ? &p : nullptr);
    }
    auto whole = [](const RECT *r, const D3DSURFACE_DESC &d) {
        return !r || (r->left == 0 && r->top == 0 && UINT(r->right) == d.Width && UINT(r->bottom) == d.Height);
    };
    if (dstSys && sd.Pool == D3DPOOL_DEFAULT && whole(srcRect, sd) && whole(dstRect, dd) && sd.Width == dd.Width &&
        sd.Height == dd.Height)
        return api->GetRenderTargetData(src, dst);
    if (dstSys && sd.Pool == D3DPOOL_DEFAULT) {
        // a part of a video surface: the whole surface through a system-memory copy, then the part by the CPU
        IDirect3DSurface9 *staging = nullptr;
        HRESULT hr = api->CreateOffscreenPlainSurface(sd.Width, sd.Height, sd.Format, D3DPOOL_SYSTEMMEM, &staging, nullptr);
        if (FAILED(hr)) return hr;
        hr = api->GetRenderTargetData(src, staging);
        if (SUCCEEDED(hr)) hr = copy_surface(api, staging, srcRect, dst, dstRect, filter);
        staging->Release();
        return hr;
    }
    // CPU copy between lockable surfaces of the same format
    RECT s = srcRect ? *srcRect : RECT{0, 0, LONG(sd.Width), LONG(sd.Height)};
    POINT o{dstRect ? dstRect->left : 0, dstRect ? dstRect->top : 0};
    RECT dr{o.x, o.y, o.x + (s.right - s.left), o.y + (s.bottom - s.top)};
    D3DLOCKED_RECT ls{}, ld{};
    HRESULT hr = src->LockRect(&ls, &s, D3DLOCK_READONLY);
    if (FAILED(hr)) return hr;
    hr = dst->LockRect(&ld, &dr, 0);
    if (FAILED(hr)) { src->UnlockRect(); return hr; }
    const bool bc = sd.Format == D3DFMT_DXT1 || sd.Format == D3DFMT_DXT2 || sd.Format == D3DFMT_DXT3 ||
                    sd.Format == D3DFMT_DXT4 || sd.Format == D3DFMT_DXT5;
    const UINT rows = bc ? UINT((s.bottom - s.top + 3) / 4) : UINT(s.bottom - s.top);
    const UINT bytes = std::min<UINT>(UINT(ls.Pitch), UINT(ld.Pitch));
    for (UINT y = 0; y < rows; ++y)
        std::memcpy(static_cast<BYTE *>(ld.pBits) + y * ld.Pitch, static_cast<const BYTE *>(ls.pBits) + y * ls.Pitch, bytes);
    dst->UnlockRect(); src->UnlockRect();
    return S_OK;
}

HRESULT APIENTRY blt(HANDLE h, const D3DDDIARG_BLT *a) {
    ENTER(h);
    Resource9 *s = a ? res(a->hSrcResource) : nullptr, *t = a ? res(a->hDstResource) : nullptr;
    if (!s || !t) return E_INVALIDARG;
    IDirect3DSurface9 *src = surface_of(*s, a->SrcSubResourceIndex), *dst = surface_of(*t, a->DstSubResourceIndex);
    if (!src || !dst) return E_INVALIDARG;
    sync_in(*s, a->SrcSubResourceIndex);
    sync_in(*t, a->DstSubResourceIndex);   // a part of the destination keeps the runtime's other bytes
    HRESULT hr = copy_surface(api, src, &a->SrcRect, dst, &a->DstRect, a->Flags.Linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    if (FAILED(hr) || tracing()) {
        D3DSURFACE_DESC sd{}, dd{}; src->GetDesc(&sd); dst->GetDesc(&dd);
        log("Blt %ux%u pool %u fmt %u -> %ux%u pool %u fmt %u: 0x%08lX", sd.Width, sd.Height, sd.Pool, sd.Format,
            dd.Width, dd.Height, dd.Pool, dd.Format, hr);
    }
    if (SUCCEEDED(hr)) sync_out(*t, a->DstSubResourceIndex);
    return hr;
}

HRESULT APIENTRY tex_blt(HANDLE h, const D3DDDIARG_TEXBLT *a) {
    ENTER(h);
    Resource9 *s = a ? res(a->hSrcResource) : nullptr, *t = a ? res(a->hDstResource) : nullptr;
    if (!s || !t) return E_INVALIDARG;
    if (s->kind == Resource9::Kind::volume) return E_NOTIMPL;
    // every level from the source's: the rectangle scales with the level
    const UINT face = s->kind == Resource9::Kind::cube ? a->CubeMapFace : 0;
    const UINT levels = std::min(s->levels, t->levels);
    for (UINT level = 0; level < levels; ++level) {
        IDirect3DSurface9 *src = surface_of(*s, face * s->levels + level), *dst = surface_of(*t, face * t->levels + level);
        if (!src || !dst) break;
        RECT r{a->SrcRect.left >> level, a->SrcRect.top >> level, std::max(1L, a->SrcRect.right >> level),
               std::max(1L, a->SrcRect.bottom >> level)};
        RECT dr{a->DstPoint.x >> level, a->DstPoint.y >> level, 0, 0};
        dr.right = dr.left + (r.right - r.left); dr.bottom = dr.top + (r.bottom - r.top);
        sync_in(*s, face * s->levels + level);
        HRESULT hr = copy_surface(api, src, &r, dst, &dr, D3DTEXF_POINT);
        if (tracing()) log("TexBlt level %u kind %d->%d: 0x%08lX", level, int(s->kind), int(t->kind), hr);
        if (FAILED(hr)) { log("TexBlt level %u failed 0x%08lX", level, hr); return hr; }
        sync_out(*t, face * t->levels + level);
    }
    return S_OK;
}

HRESULT APIENTRY buf_blt(HANDLE h, const D3DDDIARG_BUFFERBLT *a) {
    ENTER(h);
    Resource9 *s = a ? res(a->hSrcResource) : nullptr, *t = a ? res(a->hDstResource) : nullptr;
    if (!s || !t) return E_INVALIDARG;
    auto lockb = [](Resource9 *r, UINT off, UINT size, void **p, DWORD f) {
        return r->kind == Resource9::Kind::vertex ? static_cast<IDirect3DVertexBuffer9 *>(r->object)->Lock(off, size, p, f)
                                                  : static_cast<IDirect3DIndexBuffer9 *>(r->object)->Lock(off, size, p, f);
    };
    auto unlockb = [](Resource9 *r) {
        return r->kind == Resource9::Kind::vertex ? static_cast<IDirect3DVertexBuffer9 *>(r->object)->Unlock()
                                                  : static_cast<IDirect3DIndexBuffer9 *>(r->object)->Unlock();
    };
    const UINT size = a->SrcRange.Size;
    void *ps = nullptr, *pd = nullptr;
    HRESULT hr = lockb(s, a->SrcRange.Offset, size, &ps, D3DLOCK_READONLY);
    if (FAILED(hr)) return hr;
    hr = lockb(t, a->Offset, size, &pd, 0);
    if (SUCCEEDED(hr)) { std::memcpy(pd, ps, size); unlockb(t); }
    unlockb(s);
    return hr;
}

HRESULT APIENTRY vol_blt(HANDLE h, const D3DDDIARG_VOLUMEBLT *a) {
    ENTER(h);
    Resource9 *s = a ? res(a->hSrcResource) : nullptr, *t = a ? res(a->hDstResource) : nullptr;
    if (!s || !t || s->kind != Resource9::Kind::volume || t->kind != Resource9::Kind::volume) return E_INVALIDARG;
    auto *sv = static_cast<IDirect3DVolumeTexture9 *>(s->object), *tv = static_cast<IDirect3DVolumeTexture9 *>(t->object);
    D3DBOX sb{a->SrcBox.Left, a->SrcBox.Top, a->SrcBox.Right, a->SrcBox.Bottom, a->SrcBox.Front, a->SrcBox.Back};
    D3DBOX db{a->DstX, a->DstY, a->DstX + (sb.Right - sb.Left), a->DstY + (sb.Bottom - sb.Top), a->DstZ,
              a->DstZ + (sb.Back - sb.Front)};
    D3DLOCKED_BOX ls{}, ld{};
    HRESULT hr = sv->LockBox(0, &ls, &sb, D3DLOCK_READONLY);
    if (FAILED(hr)) return hr;
    hr = tv->LockBox(0, &ld, &db, 0);
    if (SUCCEEDED(hr)) {
        const UINT row = std::min(ls.RowPitch, ld.RowPitch);
        for (UINT z = 0; z < sb.Back - sb.Front; ++z)
            for (UINT y = 0; y < sb.Bottom - sb.Top; ++y)
                std::memcpy(static_cast<BYTE *>(ld.pBits) + z * ld.SlicePitch + y * ld.RowPitch,
                            static_cast<const BYTE *>(ls.pBits) + z * ls.SlicePitch + y * ls.RowPitch, row);
        tv->UnlockBox(0);
    }
    sv->UnlockBox(0);
    return hr;
}

HRESULT APIENTRY color_fill(HANDLE h, const D3DDDIARG_COLORFILL *a) {
    ENTER(h);
    Resource9 *r = a ? res(a->hResource) : nullptr;
    IDirect3DSurface9 *s = r ? surface_of(*r, a->SubResourceIndex) : nullptr;
    return s ? api->ColorFill(s, &a->DstRect, a->Color) : E_INVALIDARG;
}

HRESULT APIENTRY depth_fill(HANDLE h, const D3DDDIARG_DEPTHFILL *a) {
    ENTER(h);
    Resource9 *r = a ? res(a->hResource) : nullptr;
    IDirect3DSurface9 *s = r ? surface_of(*r, a->SubResourceIndex) : nullptr;
    if (!s) return E_INVALIDARG;
    IDirect3DSurface9 *previous = nullptr;
    api->GetDepthStencilSurface(&previous);
    api->SetDepthStencilSurface(s);
    D3DSURFACE_DESC desc{};
    s->GetDesc(&desc);
    const float max = desc.Format == D3DFMT_D16 || desc.Format == D3DFMT_D16_LOCKABLE ? 65535.0f : 16777215.0f;
    D3DRECT rect{a->DstRect.left, a->DstRect.top, a->DstRect.right, a->DstRect.bottom};
    HRESULT hr = api->Clear(1, &rect, D3DCLEAR_ZBUFFER, 0, float(a->Depth) / max, 0);
    api->SetDepthStencilSurface(previous);
    if (previous) previous->Release();
    return hr;
}

// ---- state ----

HRESULT APIENTRY set_render_state(HANDLE h, const D3DDDIARG_RENDERSTATE *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    api->SetRenderState(D3DRENDERSTATETYPE(a->State), a->Value);
    return S_OK;
}

HRESULT APIENTRY set_texture_stage_state(HANDLE h, const D3DDDIARG_TEXTURESTAGESTATE *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    if (tracing() && a->Stage == 0) log("TSS 0 state %u value 0x%X", unsigned(a->State), a->Value);
    // the DDI carries the sampler states in the texture stage states of the D3D7 era
    D3DSAMPLERSTATETYPE sampler = D3DSAMPLERSTATETYPE(0);
    switch (a->State) {
    case D3DDDITSS_ADDRESSU: sampler = D3DSAMP_ADDRESSU; break;
    case D3DDDITSS_ADDRESSV: sampler = D3DSAMP_ADDRESSV; break;
    case D3DDDITSS_ADDRESSW: sampler = D3DSAMP_ADDRESSW; break;
    case D3DDDITSS_BORDERCOLOR: sampler = D3DSAMP_BORDERCOLOR; break;
    case D3DDDITSS_MAGFILTER: sampler = D3DSAMP_MAGFILTER; break;
    case D3DDDITSS_MINFILTER: sampler = D3DSAMP_MINFILTER; break;
    case D3DDDITSS_MIPFILTER: sampler = D3DSAMP_MIPFILTER; break;
    case D3DDDITSS_MIPMAPLODBIAS: sampler = D3DSAMP_MIPMAPLODBIAS; break;
    case D3DDDITSS_MAXMIPLEVEL: sampler = D3DSAMP_MAXMIPLEVEL; break;
    case D3DDDITSS_MAXANISOTROPY: sampler = D3DSAMP_MAXANISOTROPY; break;
    case D3DDDITSS_SRGBTEXTURE: sampler = D3DSAMP_SRGBTEXTURE; break;
    case D3DDDITSS_ELEMENTINDEX: sampler = D3DSAMP_ELEMENTINDEX; break;
    case D3DDDITSS_DMAPOFFSET: sampler = D3DSAMP_DMAPOFFSET; break;
    case D3DDDITSS_TEXTUREMAP: case D3DDDITSS_DISABLETEXTURECOLORKEY: case D3DDDITSS_TEXTURECOLORKEYVAL: return S_OK;
    default: break;
    }
    if (sampler) api->SetSamplerState(a->Stage, sampler, a->Value);
    else if (a->Stage < 8) api->SetTextureStageState(a->Stage, D3DTEXTURESTAGESTATETYPE(a->State), a->Value);
    return S_OK;
}

HRESULT APIENTRY set_texture(HANDLE h, UINT stage, HANDLE texture) {
    ENTER(h);
    Resource9 *r = res(texture);
    HRESULT hr = api->SetTexture(stage, r ? static_cast<IDirect3DBaseTexture9 *>(r->object) : nullptr);
    if (FAILED(hr) || (tracing() && r)) log("SetTexture %u kind %d: 0x%08lX", stage, r ? int(r->kind) : -1, hr);
    return hr;
}

HRESULT APIENTRY set_render_target(HANDLE h, const D3DDDIARG_SETRENDERTARGET *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    Resource9 *r = res(a->hRenderTarget);
    IDirect3DSurface9 *s = r ? surface_of(*r, a->SubResourceIndex) : nullptr;
    if (!s && a->RenderTargetIndex == 0) return S_OK;   // the API cannot unbind target 0; the next set replaces it
    // SetRenderTarget resets the viewport (an API rule); the DDI sends its own viewport afterwards
    HRESULT hr = api->SetRenderTarget(a->RenderTargetIndex, s);
    if (FAILED(hr) || tracing()) log("SetRenderTarget %u kind %d runtime %d: 0x%08lX", a->RenderTargetIndex,
                                     r ? int(r->kind) : -1, r && r->runtime ? 1 : 0, hr);
    return hr;
}

HRESULT APIENTRY set_depth_stencil(HANDLE h, const D3DDDIARG_SETDEPTHSTENCIL *a) {
    ENTER(h);
    Resource9 *r = a ? res(a->hZBuffer) : nullptr;
    return api->SetDepthStencilSurface(r ? surface_of(*r, 0) : nullptr);
}

HRESULT APIENTRY set_viewport(HANDLE h, const D3DDDIARG_VIEWPORTINFO *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    auto &vp = d->state.viewport;
    vp.X = a->X; vp.Y = a->Y; vp.Width = a->Width; vp.Height = a->Height;
    return api->SetViewport(&vp);
}

HRESULT APIENTRY set_zrange(HANDLE h, const D3DDDIARG_ZRANGE *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    auto &vp = d->state.viewport;
    vp.MinZ = a->MinZ; vp.MaxZ = a->MaxZ;
    if (!vp.Width || !vp.Height) return S_OK;
    return api->SetViewport(&vp);
}

HRESULT APIENTRY set_scissor(HANDLE h, const RECT *rect) {
    ENTER(h);
    return rect ? api->SetScissorRect(rect) : E_INVALIDARG;
}

HRESULT APIENTRY set_transform(HANDLE h, const D3DDDIARG_SETTRANSFORM *a) {
    ENTER(h);
    return a ? api->SetTransform(a->TransformType, &a->Matrix) : E_INVALIDARG;
}

HRESULT APIENTRY multiply_transform(HANDLE h, const D3DDDIARG_MULTIPLYTRANSFORM *a) {
    ENTER(h);
    return a ? api->MultiplyTransform(a->TransformType, &a->Matrix) : E_INVALIDARG;
}

HRESULT APIENTRY set_material(HANDLE h, const D3DDDIARG_SETMATERIAL *a) {
    ENTER(h);
    static_assert(sizeof(D3DDDIARG_SETMATERIAL) == sizeof(D3DMATERIAL9));
    return a ? api->SetMaterial(reinterpret_cast<const D3DMATERIAL9 *>(a)) : E_INVALIDARG;
}

HRESULT APIENTRY set_light(HANDLE h, const D3DDDIARG_SETLIGHT *a, const D3DDDI_LIGHT *light) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    static_assert(sizeof(D3DDDI_LIGHT) == sizeof(D3DLIGHT9));
    switch (a->DataType) {
    case D3DDDI_SETLIGHT_ENABLE: return api->LightEnable(a->Index, TRUE);
    case D3DDDI_SETLIGHT_DISABLE: return api->LightEnable(a->Index, FALSE);
    case D3DDDI_SETLIGHT_DATA: return light ? api->SetLight(a->Index, reinterpret_cast<const D3DLIGHT9 *>(light)) : E_INVALIDARG;
    default: return S_OK;
    }
}

HRESULT APIENTRY create_light(HANDLE, const D3DDDIARG_CREATELIGHT *) { return S_OK; }
HRESULT APIENTRY destroy_light(HANDLE, const D3DDDIARG_DESTROYLIGHT *) { return S_OK; }

HRESULT APIENTRY set_clip_plane(HANDLE h, const D3DDDIARG_SETCLIPPLANE *a) {
    ENTER(h);
    return a ? api->SetClipPlane(a->Index, a->Plane) : E_INVALIDARG;
}

HRESULT APIENTRY update_winfo(HANDLE, const D3DDDIARG_WINFO *) { return S_OK; }
HRESULT APIENTRY validate_device(HANDLE, D3DDDIARG_VALIDATETEXTURESTAGESTATE *a) { if (a) a->NumPasses = 1; return S_OK; }
HRESULT APIENTRY state_set(HANDLE, D3DDDIARG_STATESET *) { return S_OK; }
HRESULT APIENTRY set_priority(HANDLE, const D3DDDIARG_SETPRIORITY *) { return S_OK; }
HRESULT APIENTRY update_palette(HANDLE, const D3DDDIARG_UPDATEPALETTE *, const PALETTEENTRY *) { return S_OK; }
HRESULT APIENTRY set_palette(HANDLE, const D3DDDIARG_SETPALETTE *) { return S_OK; }
HRESULT APIENTRY set_convolution(HANDLE, const D3DDDIARG_SETCONVOLUTIONKERNELMONO *) { return S_OK; }
HRESULT APIENTRY get_info(HANDLE, UINT, VOID *data, UINT size) { if (data && size) std::memset(data, 0, size); return S_OK; }

// ---- shaders ----

HRESULT APIENTRY create_pixel_shader(HANDLE h, D3DDDIARG_CREATEPIXELSHADER *a, const UINT *code) {
    ENTER(h);
    if (!a || !code) return E_INVALIDARG;
    IDirect3DPixelShader9 *shader = nullptr;
    HRESULT hr = api->CreatePixelShader(reinterpret_cast<const DWORD *>(code), &shader);
    if (FAILED(hr)) { log("CreatePixelShader 0x%08lX (version 0x%08X)", hr, code[0]); return hr; }
    a->ShaderHandle = shader;
    if (tracing()) {
        char hex[400]; int n = 0;
        for (UINT i = 0; i < a->CodeSize / 4 && n < 380; ++i) n += std::snprintf(hex + n, sizeof(hex) - n, " %08X", code[i]);
        log("CreatePixelShader %p: %u bytes,%s", shader, a->CodeSize, hex);
    }
    return S_OK;
}

HRESULT APIENTRY delete_pixel_shader(HANDLE h, HANDLE shader) {
    ENTER(h);
    if (shader) static_cast<IDirect3DPixelShader9 *>(shader)->Release();
    return S_OK;
}

HRESULT APIENTRY set_pixel_shader(HANDLE h, HANDLE shader) {
    ENTER(h);
    if (tracing()) log("SetPixelShader %p", shader);
    return api->SetPixelShader(static_cast<IDirect3DPixelShader9 *>(shader));
}

HRESULT APIENTRY set_ps_const(HANDLE h, const D3DDDIARG_SETPIXELSHADERCONST *a, const FLOAT *data) {
    ENTER(h);
    return a ? api->SetPixelShaderConstantF(a->Register, data, a->Count) : E_INVALIDARG;
}

HRESULT APIENTRY set_ps_const_i(HANDLE h, const D3DDDIARG_SETPIXELSHADERCONSTI *a, const INT *data) {
    ENTER(h);
    return a ? api->SetPixelShaderConstantI(a->Register, data, a->Count) : E_INVALIDARG;
}

HRESULT APIENTRY set_ps_const_b(HANDLE h, const D3DDDIARG_SETPIXELSHADERCONSTB *a, const BOOL *data) {
    ENTER(h);
    return a ? api->SetPixelShaderConstantB(a->Register, data, a->Count) : E_INVALIDARG;
}

HRESULT APIENTRY create_vs_func(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERFUNC *a, const UINT *code) {
    ENTER(h);
    if (!a || !code) return E_INVALIDARG;
    IDirect3DVertexShader9 *shader = nullptr;
    HRESULT hr = api->CreateVertexShader(reinterpret_cast<const DWORD *>(code), &shader);
    if (FAILED(hr)) { log("CreateVertexShader 0x%08lX (version 0x%08X)", hr, code[0]); return hr; }
    a->ShaderHandle = shader;
    return S_OK;
}

HRESULT APIENTRY delete_vs_func(HANDLE h, HANDLE shader) {
    ENTER(h);
    if (shader) static_cast<IDirect3DVertexShader9 *>(shader)->Release();
    return S_OK;
}

HRESULT APIENTRY set_vs_func(HANDLE h, HANDLE shader) {
    ENTER(h);
    return api->SetVertexShader(static_cast<IDirect3DVertexShader9 *>(shader));
}

HRESULT APIENTRY create_vs_decl(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERDECL *a, const D3DDDIVERTEXELEMENT *elements) {
    ENTER(h);
    if (!a || (a->NumVertexElements && !elements)) return E_INVALIDARG;
    static_assert(sizeof(D3DDDIVERTEXELEMENT) == sizeof(D3DVERTEXELEMENT9));
    std::vector<D3DVERTEXELEMENT9> list(a->NumVertexElements + 1);
    std::memcpy(list.data(), elements, a->NumVertexElements * sizeof(D3DVERTEXELEMENT9));
    list[a->NumVertexElements] = D3DDECL_END();
    IDirect3DVertexDeclaration9 *decl = nullptr;
    HRESULT hr = api->CreateVertexDeclaration(list.data(), &decl);
    if (FAILED(hr)) { log("CreateVertexDeclaration 0x%08lX (%u elements)", hr, a->NumVertexElements); return hr; }
    a->ShaderHandle = decl;
    if (tracing())
        for (UINT i = 0; i < a->NumVertexElements; ++i)
            log("decl %p element %u: stream %u offset %u type %u method %u usage %u index %u", decl, i, list[i].Stream,
                list[i].Offset, list[i].Type, list[i].Method, list[i].Usage, list[i].UsageIndex);
    return S_OK;
}

HRESULT APIENTRY delete_vs_decl(HANDLE h, HANDLE decl) {
    ENTER(h);
    if (decl) static_cast<IDirect3DVertexDeclaration9 *>(decl)->Release();
    return S_OK;
}

HRESULT APIENTRY set_vs_decl(HANDLE h, HANDLE decl) {
    ENTER(h);
    if (tracing()) log("SetVertexDeclaration %p", decl);
    return api->SetVertexDeclaration(static_cast<IDirect3DVertexDeclaration9 *>(decl));
}

HRESULT APIENTRY set_vs_const(HANDLE h, const D3DDDIARG_SETVERTEXSHADERCONST *a, const VOID *data) {
    ENTER(h);
    return a ? api->SetVertexShaderConstantF(a->Register, static_cast<const float *>(data), a->Count) : E_INVALIDARG;
}

HRESULT APIENTRY set_vs_const_i(HANDLE h, const D3DDDIARG_SETVERTEXSHADERCONSTI *a, const INT *data) {
    ENTER(h);
    return a ? api->SetVertexShaderConstantI(a->Register, data, a->Count) : E_INVALIDARG;
}

HRESULT APIENTRY set_vs_const_b(HANDLE h, const D3DDDIARG_SETVERTEXSHADERCONSTB *a, const BOOL *data) {
    ENTER(h);
    return a ? api->SetVertexShaderConstantB(a->Register, data, a->Count) : E_INVALIDARG;
}

// ---- streams and draws ----

void bind_stream(IDirect3DDevice9 *api, UINT n, const Device9::Stream &s) {
    api->SetStreamSource(n, s.buffer ? static_cast<IDirect3DVertexBuffer9 *>(s.buffer->object) : nullptr, s.offset, s.stride);
}

// The API's *UP draws unbind stream 0 and the indices; the DDI's state keeps them.
void restore_after_up(Device9 &d, IDirect3DDevice9 *api) {
    bind_stream(api, 0, d.state.streams[0]);
    api->SetIndices(d.state.indices ? static_cast<IDirect3DIndexBuffer9 *>(d.state.indices->object) : nullptr);
}

HRESULT APIENTRY set_stream_source(HANDLE h, const D3DDDIARG_SETSTREAMSOURCE *a) {
    ENTER(h);
    if (!a || a->Stream >= 16) return E_INVALIDARG;
    auto &s = d->state.streams[a->Stream];
    s.buffer = res(a->hVertexBuffer); s.offset = a->Offset; s.stride = a->Stride; s.um = nullptr;
    bind_stream(api, a->Stream, s);
    return S_OK;
}

HRESULT APIENTRY set_stream_source_um(HANDLE h, const D3DDDIARG_SETSTREAMSOURCEUM *a, const VOID *data) {
    ENTER(h);
    if (tracing() && a) log("SetStreamSourceUm %u stride %u data %p", a->Stream, a->Stride, data);
    if (!a || a->Stream >= 16) return E_INVALIDARG;
    auto &s = d->state.streams[a->Stream];
    s.um = data; s.um_stride = a->Stride;
    return S_OK;
}

HRESULT APIENTRY set_stream_source_freq(HANDLE h, const D3DDDIARG_SETSTREAMSOURCEFREQ *a) {
    ENTER(h);
    return a ? api->SetStreamSourceFreq(a->Stream, a->Divider) : E_INVALIDARG;
}

HRESULT APIENTRY set_indices(HANDLE h, const D3DDDIARG_SETINDICES *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    d->state.indices = res(a->hIndexBuffer);
    d->state.um_indices = nullptr;
    return api->SetIndices(d->state.indices ? static_cast<IDirect3DIndexBuffer9 *>(d->state.indices->object) : nullptr);
}

HRESULT APIENTRY set_indices_um(HANDLE h, UINT size, const VOID *data) {
    ENTER(h);
    d->state.um_indices = data; d->state.um_index_size = size;
    return S_OK;
}

// System-memory vertex and index buffers (the runtime's own, for the API's *UP draws, among them) take the runtime's
// bytes before a draw reads them.
// Stream 0 and the indices, when they live in the runtime's memory (system-memory buffers, among them the runtime's
// own for the API's *UP draws), are drawn from that memory directly (the engine's *UP draws upload only what the
// draw reads). Other streams in system memory are rare and take the whole copy.
void sync_draw_inputs(Device9 &d) {
    for (UINT i = 1; i < 16; ++i) {
        auto &s = d.state.streams[i];
        if (s.buffer && !s.buffer->user.empty()) sync_in(*s.buffer, 0);
    }
}

bool user_stream0(const Device9 &d, const BYTE *&base, UINT &stride) {
    const auto &s0 = d.state.streams[0];
    if (s0.um) { base = static_cast<const BYTE *>(s0.um); stride = s0.um_stride; return true; }
    if (s0.buffer && !s0.buffer->user.empty() && s0.buffer->user[0].data) {
        base = static_cast<const BYTE *>(s0.buffer->user[0].data) + s0.offset; stride = s0.stride; return true;
    }
    return false;
}

bool user_indices(const Device9 &d, const BYTE *&base, UINT &size) {
    if (d.state.um_indices) { base = static_cast<const BYTE *>(d.state.um_indices); size = d.state.um_index_size; return true; }
    const Resource9 *ib = d.state.indices;
    if (ib && !ib->user.empty() && ib->user[0].data) {
        base = static_cast<const BYTE *>(ib->user[0].data);
        size = ib->format == D3DFMT_INDEX32 || ib->format == D3DFORMAT(D3DDDIFMT_INDEX32) ? 4 : 2;
        return true;
    }
    return false;
}

UINT vertex_count(D3DPRIMITIVETYPE type, UINT primitives) {
    switch (type) {
    case D3DPT_POINTLIST: return primitives;
    case D3DPT_LINELIST: return primitives * 2;
    case D3DPT_LINESTRIP: return primitives + 1;
    case D3DPT_TRIANGLELIST: return primitives * 3;
    case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return primitives + 2;
    default: return 0;
    }
}

HRESULT APIENTRY draw_primitive(HANDLE h, const D3DDDIARG_DRAWPRIMITIVE *a, const UINT *) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    if (tracing()) {
        const auto &t = d->state.streams[0];
        log("draw_primitive type %u start %u count %u: stream0 buffer %p offset %u stride %u um %p um_stride %u",
            unsigned(a->PrimitiveType), a->VStart, a->PrimitiveCount, t.buffer, t.offset, t.stride, t.um, t.um_stride);
    }
    sync_draw_inputs(*d);
    const BYTE *vb; UINT stride;
    if (user_stream0(*d, vb, stride)) {
        HRESULT hr = api->DrawPrimitiveUP(a->PrimitiveType, a->PrimitiveCount, vb + a->VStart * stride, stride);
        if (FAILED(hr) || tracing()) log("DrawPrimitiveUP: 0x%08lX", hr);
        restore_after_up(*d, api);
        return hr;
    }
    { HRESULT r_ = api->DrawPrimitive(a->PrimitiveType, a->VStart, a->PrimitiveCount); if (FAILED(r_) || tracing()) log("DrawPrimitive: 0x%08lX", r_); return r_; }
}

HRESULT APIENTRY draw_primitive2(HANDLE h, const D3DDDIARG_DRAWPRIMITIVE2 *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    sync_draw_inputs(*d);
    const auto &s0 = d->state.streams[0];
    const BYTE *vb; UINT stride;
    if (user_stream0(*d, vb, stride)) {
        // FirstVertexOffset is in bytes from the stream's start (its offset is already in vb)
        HRESULT hr = api->DrawPrimitiveUP(a->PrimitiveType, a->PrimitiveCount, vb + a->FirstVertexOffset, stride);
        restore_after_up(*d, api);
        return hr;
    }
    return s0.stride ? api->DrawPrimitive(a->PrimitiveType, a->FirstVertexOffset / s0.stride, a->PrimitiveCount) : E_INVALIDARG;
}

HRESULT APIENTRY draw_indexed_primitive(HANDLE h, const D3DDDIARG_DRAWINDEXEDPRIMITIVE *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    sync_draw_inputs(*d);
    const BYTE *vb, *ib; UINT stride, isz;
    const bool uvb = user_stream0(*d, vb, stride), uib = user_indices(*d, ib, isz);
    if (uib && !uvb && d->state.indices && !d->state.indices->user.empty()) sync_in(*d->state.indices, 0);
    if (uvb && !uib && d->state.streams[0].buffer && !d->state.streams[0].buffer->user.empty())
        sync_in(*d->state.streams[0].buffer, 0);   // vertices in memory, indices on the GPU: the vertex buffer path
    if (uvb && uib) {
        HRESULT hr = api->DrawIndexedPrimitiveUP(a->PrimitiveType, a->MinIndex, a->NumVertices, a->PrimitiveCount,
            ib + a->StartIndex * isz, isz == 4 ? D3DFMT_INDEX32 : D3DFMT_INDEX16, vb + a->BaseVertexIndex * INT(stride), stride);
        restore_after_up(*d, api);
        return hr;
    }
    { HRESULT r_ = api->DrawIndexedPrimitive(a->PrimitiveType, a->BaseVertexIndex, a->MinIndex, a->NumVertices, a->StartIndex,
                                     a->PrimitiveCount); if (FAILED(r_) || tracing()) log("DrawIndexedPrimitive: 0x%08lX", r_); return r_; }
}

HRESULT APIENTRY draw_indexed_primitive2(HANDLE h, const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *a, UINT index_size,
                                         const VOID *indices, const UINT *) {
    ENTER(h);
    if (!a || !indices || (index_size != 2 && index_size != 4)) return E_INVALIDARG;
    sync_draw_inputs(*d);
    const auto &s0 = d->state.streams[0];
    const BYTE *first = static_cast<const BYTE *>(indices) + a->StartIndexOffset;
    const D3DFORMAT format = index_size == 4 ? D3DFMT_INDEX32 : D3DFMT_INDEX16;
    const BYTE *vb; UINT stride;
    if (user_stream0(*d, vb, stride)) {
        HRESULT hr = api->DrawIndexedPrimitiveUP(a->PrimitiveType, a->MinIndex, a->NumVertices, a->PrimitiveCount, first,
            format, vb + a->BaseVertexOffset, stride);
        restore_after_up(*d, api);
        return hr;
    }
    // vertices in a vertex buffer, indices in user memory: through a scratch index buffer
    const UINT count = vertex_count(a->PrimitiveType, a->PrimitiveCount), bytes = count * index_size;
    auto &st = d->state;
    if (!st.scratch_indices || st.scratch_bytes < bytes) {
        if (st.scratch_indices) st.scratch_indices->Release();
        st.scratch_bytes = std::max(bytes, 1u << 20);
        st.scratch_indices = nullptr;
        HRESULT hr = api->CreateIndexBuffer(st.scratch_bytes, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX32,
                                            D3DPOOL_DEFAULT, &st.scratch_indices, nullptr);
        if (FAILED(hr)) return hr;
        st.scratch_used = 0;
    }
    // the scratch buffer's own format is INDEX32: 16-bit indices are widened
    const UINT need = count * 4;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    if (st.scratch_used + need > st.scratch_bytes) { st.scratch_used = 0; flags = D3DLOCK_DISCARD; }
    void *p = nullptr;
    HRESULT hr = st.scratch_indices->Lock(st.scratch_used, need, &p, flags);
    if (FAILED(hr)) return hr;
    if (index_size == 4) std::memcpy(p, first, need);
    else for (UINT i = 0; i < count; ++i) static_cast<UINT32 *>(p)[i] = reinterpret_cast<const UINT16 *>(first)[i];
    st.scratch_indices->Unlock();
    api->SetIndices(st.scratch_indices);
    hr = api->DrawIndexedPrimitive(a->PrimitiveType, s0.stride ? a->BaseVertexOffset / INT(s0.stride) : 0, a->MinIndex,
                                   a->NumVertices, st.scratch_used / 4, a->PrimitiveCount);
    st.scratch_used += need;
    api->SetIndices(st.indices ? static_cast<IDirect3DIndexBuffer9 *>(st.indices->object) : nullptr);
    return hr;
}

HRESULT APIENTRY draw_rect_patch(HANDLE, const D3DDDIARG_DRAWRECTPATCH *, const D3DDDIRECTPATCH_INFO *, const FLOAT *) { return S_OK; }
HRESULT APIENTRY draw_tri_patch(HANDLE, const D3DDDIARG_DRAWTRIPATCH *, const D3DDDITRIPATCH_INFO *, const FLOAT *) { return S_OK; }

HRESULT APIENTRY clear(HANDLE h, const D3DDDIARG_CLEAR *a, UINT count, const RECT *rects) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    std::vector<D3DRECT> list(count);
    for (UINT i = 0; i < count; ++i) list[i] = {rects[i].left, rects[i].top, rects[i].right, rects[i].bottom};
    HRESULT hr = api->Clear(count, count ? list.data() : nullptr, a->Flags & (D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL),
                            a->FillColor, a->FillDepth, a->FillStencil);
    if (FAILED(hr) || tracing()) log("Clear flags 0x%X color 0x%08X rects %u: 0x%08lX", a->Flags, a->FillColor, count, hr);
    return hr;
}

// ---- queries ----

HRESULT APIENTRY create_query(HANDLE h, D3DDDIARG_CREATEQUERY *a) {
    ENTER(h);
    if (!a) return E_INVALIDARG;
    IDirect3DQuery9 *q = nullptr;
    HRESULT hr = api->CreateQuery(D3DQUERYTYPE(a->QueryType), &q);
    a->hQuery = q;
    return hr;
}

HRESULT APIENTRY destroy_query(HANDLE h, const HANDLE q) {
    ENTER(h);
    if (q) static_cast<IDirect3DQuery9 *>(q)->Release();
    return S_OK;
}

HRESULT APIENTRY issue_query(HANDLE h, const D3DDDIARG_ISSUEQUERY *a) {
    ENTER(h);
    if (!a || !a->hQuery) return E_INVALIDARG;
    DWORD flags = 0;
    if (a->Flags.Begin) flags |= D3DISSUE_BEGIN;
    if (a->Flags.End) flags |= D3DISSUE_END;
    return static_cast<IDirect3DQuery9 *>(a->hQuery)->Issue(flags);
}

HRESULT APIENTRY get_query_data(HANDLE h, const D3DDDIARG_GETQUERYDATA *a) {
    ENTER(h);
    if (!a || !a->hQuery) return E_INVALIDARG;
    auto *q = static_cast<IDirect3DQuery9 *>(a->hQuery);
    HRESULT hr = q->GetData(a->pData, a->pData ? q->GetDataSize() : 0, D3DGETDATA_FLUSH);
    return hr == S_FALSE ? D3DERR_WASSTILLDRAWING : hr;
}

// ---- present and the rest ----

HRESULT APIENTRY present(HANDLE h, const D3DDDIARG_PRESENT *a) {
    ENTER(h);
    Resource9 *src = a ? res(a->hSrcResource) : nullptr;
    if (!src) return E_INVALIDARG;
    if (tracing()) {
        static unsigned logged = 0;
        if (logged < 12 && ++logged)
            log("Present: src %p sub %u dst %p sub %u flags 0x%X interval %u (src primary %d, dst primary %d)", a->hSrcResource,
                a->SrcSubResourceIndex, a->hDstResource, a->DstSubResourceIndex, a->Flags.Value, unsigned(a->FlipInterval),
                int(src->flags.Primary), res(a->hDstResource) ? int(res(a->hDstResource)->flags.Primary) : -1);
    }
    HRESULT hr = d->present(*src, res(a->hDstResource));
    if (FAILED(hr)) log("Present failed 0x%08lX", hr);
    return hr;
}

HRESULT APIENTRY present1(HANDLE h, D3DDDIARG_PRESENT1 *a) {
    ENTER(h);
    if (!a || !a->SrcResources || !a->phSrcResources) return E_INVALIDARG;
    Resource9 *src = res(a->phSrcResources[0].hResource);
    if (!src) return E_INVALIDARG;
    if (tracing()) {
        static unsigned logged = 0;
        if (logged < 12 && ++logged)
            log("Present1: %u sources, src %p sub %u dst %p sub %u flags 0x%X interval %u (src primary %d, dst primary %d)",
                a->SrcResources, a->phSrcResources[0].hResource, a->phSrcResources[0].SubResourceIndex, a->hDstResource,
                a->DstSubResourceIndex, a->Flags.Value, unsigned(a->FlipInterval), int(src->flags.Primary),
                res(a->hDstResource) ? int(res(a->hDstResource)->flags.Primary) : -1);
    }
    return d->present(*src, res(a->hDstResource));
}

HRESULT APIENTRY set_display_mode(HANDLE h, const D3DDDIARG_SETDISPLAYMODE *a) {
    ENTER(h);
    if (tracing()) log("SetDisplayMode resource %p runtime %d", a ? a->hResource : nullptr,
                       a && a->hResource && res(a->hResource)->runtime ? 1 : 0);
    Resource9 *r = a ? res(a->hResource) : nullptr;
    if (!r || !r->runtime || !d->runtime().KTCallbacks.pfnSetDisplayModeCb) return E_INVALIDARG;
    D3DDDICB_SETDISPLAYMODE mode{};
    mode.hPrimaryAllocation = r->runtime->allocation.allocation;
    return d->runtime().KTCallbacks.pfnSetDisplayModeCb(d->runtime().hDevice, &mode);
}

HRESULT APIENTRY flush(HANDLE h) {
    ENTER(h);
    return d->engine()->SubmitForPresent(nullptr);
}

HRESULT APIENTRY flush1(HANDLE h, UINT) { return flush(h); }

HRESULT APIENTRY destroy_device(HANDLE h) {
    Device9 *d = dev(h);
    if (!d) return E_INVALIDARG;
    {
        RuntimeDomain::Scope scope(d->domain());
        if (d->state.scratch_indices) { d->state.scratch_indices->Release(); d->state.scratch_indices = nullptr; }
        HRESULT hr = d->close();
        if (FAILED(hr)) { log("DestroyDevice: close 0x%08lX, device kept", hr); return S_OK; }
    }
    delete d;
    return S_OK;
}

HRESULT APIENTRY query_residency(HANDLE, const D3DDDIARG_QUERYRESOURCERESIDENCY *) { return S_OK; }
// The runtime opens another device's resource for this one. With GDI hardware acceleration the window's GDI surface
// is a GPU surface (the kernel driver's standard allocation, described by its LB7A record), and a windowed present
// is a GPU blit of the back buffer into it: no CPU copy anywhere.
HRESULT APIENTRY open_resource(HANDLE h, D3DDDIARG_OPENRESOURCE *a) {
    ENTER(h);
    if (!a || a->NumAllocations != 1 || !a->pOpenAllocationInfo) {
        log("OpenResource: %u allocations refused", a ? a->NumAllocations : 0u);
        return E_NOTIMPL;
    }
    const auto &o = a->pOpenAllocationInfo[0];
    BC250_WDDM_ALLOCATION_PRIVATE metadata{};
    if (!o.pPrivateDriverData || o.PrivateDriverDataSize < sizeof(metadata)) return E_INVALIDARG;
    std::memcpy(&metadata, o.pPrivateDriverData, sizeof(metadata));
    if (metadata.Magic != BC250_WDDM_ALLOCATION_PRIVATE_MAGIC) {
        log("OpenResource: private data of %u bytes is not a surface record (0x%08lX)", o.PrivateDriverDataSize, metadata.Magic);
        return E_NOTIMPL;
    }
    auto r = std::make_unique<Resource9>();
    r->kind = Resource9::Kind::surface;
    r->format = D3DFORMAT(metadata.Format);
    r->pool = D3DDDIPOOL_VIDEOMEMORY;
    r->flags.RenderTarget = 1;
    r->width = metadata.Width; r->height = metadata.Height; r->levels = 1;
    const HRESULT hr = d->open_runtime_surface(*r, a->hResource, o.hAllocation, a->hKMResource, metadata);
    if (FAILED(hr) || tracing())
        log("OpenResource: %lux%lu pitch %lu format %lu, allocation 0x%X: 0x%08lX", metadata.Width, metadata.Height,
            metadata.Pitch, metadata.Format, unsigned(o.hAllocation), hr);
    if (FAILED(hr)) return hr;
    a->hResource = r.release();
    return S_OK;
}
HRESULT APIENTRY compose_rects(HANDLE, const D3DDDIARG_COMPOSERECTS *) { return E_NOTIMPL; }
HRESULT APIENTRY discard(HANDLE, const D3DDDIARG_DISCARD *) { return S_OK; }
HRESULT APIENTRY offer_resources(HANDLE, const D3DDDIARG_OFFERRESOURCES *) { return S_OK; }
HRESULT APIENTRY reclaim_resources(HANDLE, const D3DDDIARG_RECLAIMRESOURCES *a) {
    if (a && a->pDiscarded) for (UINT i = 0; i < a->Resources; ++i) a->pDiscarded[i] = FALSE;
    return S_OK;
}
HRESULT APIENTRY check_direct_flip(HANDLE, D3DDDIARG_CHECKDIRECTFLIPSUPPORT *a) { if (a) a->Supported = FALSE; return S_OK; }
HRESULT APIENTRY check_mpo(HANDLE, D3DDDIARG_CHECKMULTIPLANEOVERLAYSUPPORT *a) { if (a) a->Supported = FALSE; return S_OK; }
HRESULT APIENTRY check_present_duration(HANDLE, D3DDDIARG_CHECKPRESENTDURATIONSUPPORT *a) {
    if (a) { a->ClosestSmallerDuration = 0; a->ClosestLargerDuration = 0; }
    return S_OK;
}
HRESULT APIENTRY set_marker_mode(HANDLE, D3DDDI_MARKERTYPE, UINT) { return S_OK; }
HRESULT APIENTRY set_marker(HANDLE) { return S_OK; }
HRESULT APIENTRY trim_residency(HANDLE, D3DDDIARG_TRIMRESIDENCYSET *) { return S_OK; }

// Entries this driver does not implement (video, overlay, content protection, ...): typed stubs that answer
// E_NOTIMPL. The runtime refuses a device whose table has NULL entries (CreateDevice answered NOTAVAILABLE), and on
// x86 a stub of another signature would unbalance the stdcall stack, hence one per entry type.
template <typename T, const char *Name> struct NotImplemented;
template <typename R, typename... A, const char *Name> struct NotImplemented<R(APIENTRY *)(A...), Name> {
    static R APIENTRY entry(A...) { log("unimplemented DDI entry %s", Name); return R(E_NOTIMPL); }
};
#define STUB(member) do { static constexpr char name_[] = #member; \
    if (!f.member) f.member = NotImplemented<decltype(f.member), name_>::entry; } while (0)

} // namespace

void fill_device_funcs(D3DDDI_DEVICEFUNCS &f) {
    f = {};
    f.pfnSetRenderState = set_render_state;
    f.pfnUpdateWInfo = update_winfo;
    f.pfnValidateDevice = validate_device;
    f.pfnSetTextureStageState = set_texture_stage_state;
    f.pfnSetTexture = set_texture;
    f.pfnSetPixelShader = set_pixel_shader;
    f.pfnSetPixelShaderConst = set_ps_const;
    f.pfnSetStreamSourceUm = set_stream_source_um;
    f.pfnSetIndices = set_indices;
    f.pfnSetIndicesUm = set_indices_um;
    f.pfnDrawPrimitive = draw_primitive;
    f.pfnDrawIndexedPrimitive = draw_indexed_primitive;
    f.pfnDrawRectPatch = draw_rect_patch;
    f.pfnDrawTriPatch = draw_tri_patch;
    f.pfnDrawPrimitive2 = draw_primitive2;
    f.pfnDrawIndexedPrimitive2 = draw_indexed_primitive2;
    f.pfnVolBlt = vol_blt;
    f.pfnBufBlt = buf_blt;
    f.pfnTexBlt = tex_blt;
    f.pfnStateSet = state_set;
    f.pfnSetPriority = set_priority;
    f.pfnClear = clear;
    f.pfnUpdatePalette = update_palette;
    f.pfnSetPalette = set_palette;
    f.pfnSetVertexShaderConst = set_vs_const;
    f.pfnMultiplyTransform = multiply_transform;
    f.pfnSetTransform = set_transform;
    f.pfnSetViewport = set_viewport;
    f.pfnSetZRange = set_zrange;
    f.pfnSetMaterial = set_material;
    f.pfnSetLight = set_light;
    f.pfnCreateLight = create_light;
    f.pfnDestroyLight = destroy_light;
    f.pfnSetClipPlane = set_clip_plane;
    f.pfnGetInfo = get_info;
    f.pfnLock = lock;
    f.pfnUnlock = unlock;
    f.pfnCreateResource = create_resource;
    f.pfnDestroyResource = destroy_resource;
    f.pfnSetDisplayMode = set_display_mode;
    f.pfnPresent = present;
    f.pfnFlush = flush;
    f.pfnCreateVertexShaderFunc = create_vs_func;
    f.pfnDeleteVertexShaderFunc = delete_vs_func;
    f.pfnSetVertexShaderFunc = set_vs_func;
    f.pfnCreateVertexShaderDecl = create_vs_decl;
    f.pfnDeleteVertexShaderDecl = delete_vs_decl;
    f.pfnSetVertexShaderDecl = set_vs_decl;
    f.pfnSetVertexShaderConstI = set_vs_const_i;
    f.pfnSetVertexShaderConstB = set_vs_const_b;
    f.pfnSetScissorRect = set_scissor;
    f.pfnSetStreamSource = set_stream_source;
    f.pfnSetStreamSourceFreq = set_stream_source_freq;
    f.pfnSetConvolutionKernelMono = set_convolution;
    f.pfnComposeRects = compose_rects;
    f.pfnBlt = blt;
    f.pfnColorFill = color_fill;
    f.pfnDepthFill = depth_fill;
    f.pfnCreateQuery = create_query;
    f.pfnDestroyQuery = destroy_query;
    f.pfnIssueQuery = issue_query;
    f.pfnGetQueryData = get_query_data;
    f.pfnSetRenderTarget = set_render_target;
    f.pfnSetDepthStencil = set_depth_stencil;
    f.pfnGenerateMipSubLevels = generate_mips;
    f.pfnSetPixelShaderConstI = set_ps_const_i;
    f.pfnSetPixelShaderConstB = set_ps_const_b;
    f.pfnCreatePixelShader = create_pixel_shader;
    f.pfnDeletePixelShader = delete_pixel_shader;
    f.pfnDestroyDevice = destroy_device;
    f.pfnQueryResourceResidency = query_residency;
    f.pfnOpenResource = open_resource;
    f.pfnDiscard = discard;
    f.pfnOfferResources = offer_resources;
    f.pfnReclaimResources = reclaim_resources;
    f.pfnCheckDirectFlipSupport = check_direct_flip;
    f.pfnCreateResource2 = create_resource2;
    f.pfnCheckMultiPlaneOverlaySupport = check_mpo;
    f.pfnFlush1 = flush1;
    f.pfnPresent1 = present1;
    f.pfnCheckPresentDurationSupport = check_present_duration;
    f.pfnSetMarkerMode = set_marker_mode;
    f.pfnSetMarker = set_marker;
    f.pfnTrimResidencySet = trim_residency;
    STUB(pfnSetRenderState);
    STUB(pfnUpdateWInfo);
    STUB(pfnValidateDevice);
    STUB(pfnSetTextureStageState);
    STUB(pfnSetTexture);
    STUB(pfnSetPixelShader);
    STUB(pfnSetPixelShaderConst);
    STUB(pfnSetStreamSourceUm);
    STUB(pfnSetIndices);
    STUB(pfnSetIndicesUm);
    STUB(pfnDrawPrimitive);
    STUB(pfnDrawIndexedPrimitive);
    STUB(pfnDrawRectPatch);
    STUB(pfnDrawTriPatch);
    STUB(pfnDrawPrimitive2);
    STUB(pfnDrawIndexedPrimitive2);
    STUB(pfnVolBlt);
    STUB(pfnBufBlt);
    STUB(pfnTexBlt);
    STUB(pfnStateSet);
    STUB(pfnSetPriority);
    STUB(pfnClear);
    STUB(pfnUpdatePalette);
    STUB(pfnSetPalette);
    STUB(pfnSetVertexShaderConst);
    STUB(pfnMultiplyTransform);
    STUB(pfnSetTransform);
    STUB(pfnSetViewport);
    STUB(pfnSetZRange);
    STUB(pfnSetMaterial);
    STUB(pfnSetLight);
    STUB(pfnCreateLight);
    STUB(pfnDestroyLight);
    STUB(pfnSetClipPlane);
    STUB(pfnGetInfo);
    STUB(pfnLock);
    STUB(pfnUnlock);
    STUB(pfnCreateResource);
    STUB(pfnDestroyResource);
    STUB(pfnSetDisplayMode);
    STUB(pfnPresent);
    STUB(pfnFlush);
    STUB(pfnCreateVertexShaderFunc);
    STUB(pfnDeleteVertexShaderFunc);
    STUB(pfnSetVertexShaderFunc);
    STUB(pfnCreateVertexShaderDecl);
    STUB(pfnDeleteVertexShaderDecl);
    STUB(pfnSetVertexShaderDecl);
    STUB(pfnSetVertexShaderConstI);
    STUB(pfnSetVertexShaderConstB);
    STUB(pfnSetScissorRect);
    STUB(pfnSetStreamSource);
    STUB(pfnSetStreamSourceFreq);
    STUB(pfnSetConvolutionKernelMono);
    STUB(pfnComposeRects);
    STUB(pfnBlt);
    STUB(pfnColorFill);
    STUB(pfnDepthFill);
    STUB(pfnCreateQuery);
    STUB(pfnDestroyQuery);
    STUB(pfnIssueQuery);
    STUB(pfnGetQueryData);
    STUB(pfnSetRenderTarget);
    STUB(pfnSetDepthStencil);
    STUB(pfnGenerateMipSubLevels);
    STUB(pfnSetPixelShaderConstI);
    STUB(pfnSetPixelShaderConstB);
    STUB(pfnCreatePixelShader);
    STUB(pfnDeletePixelShader);
    STUB(pfnCreateDecodeDevice);
    STUB(pfnDestroyDecodeDevice);
    STUB(pfnSetDecodeRenderTarget);
    STUB(pfnDecodeBeginFrame);
    STUB(pfnDecodeEndFrame);
    STUB(pfnDecodeExecute);
    STUB(pfnDecodeExtensionExecute);
    STUB(pfnCreateVideoProcessDevice);
    STUB(pfnDestroyVideoProcessDevice);
    STUB(pfnVideoProcessBeginFrame);
    STUB(pfnVideoProcessEndFrame);
    STUB(pfnSetVideoProcessRenderTarget);
    STUB(pfnVideoProcessBlt);
    STUB(pfnCreateExtensionDevice);
    STUB(pfnDestroyExtensionDevice);
    STUB(pfnExtensionExecute);
    STUB(pfnCreateOverlay);
    STUB(pfnUpdateOverlay);
    STUB(pfnFlipOverlay);
    STUB(pfnGetOverlayColorControls);
    STUB(pfnSetOverlayColorControls);
    STUB(pfnDestroyOverlay);
    STUB(pfnDestroyDevice);
    STUB(pfnQueryResourceResidency);
    STUB(pfnOpenResource);
    STUB(pfnGetCaptureAllocationHandle);
    STUB(pfnCaptureToSysMem);
    STUB(pfnCreateVideoProcessor);
    STUB(pfnSetVideoProcessBltState);
    STUB(pfnGetVideoProcessBltStatePrivate);
    STUB(pfnSetVideoProcessStreamState);
    STUB(pfnGetVideoProcessStreamStatePrivate);
    STUB(pfnVideoProcessBltHD);
    STUB(pfnDestroyVideoProcessor);
    STUB(pfnCreateAuthenticatedChannel);
    STUB(pfnAuthenticatedChannelKeyExchange);
    STUB(pfnQueryAuthenticatedChannel);
    STUB(pfnConfigureAuthenticatedChannel);
    STUB(pfnDestroyAuthenticatedChannel);
    STUB(pfnCreateCryptoSession);
    STUB(pfnCryptoSessionKeyExchange);
    STUB(pfnDestroyCryptoSession);
    STUB(pfnEncryptionBlt);
    STUB(pfnGetPitch);
    STUB(pfnStartSessionKeyRefresh);
    STUB(pfnFinishSessionKeyRefresh);
    STUB(pfnGetEncryptionBltKey);
    STUB(pfnDecryptionBlt);
    STUB(pfnResolveSharedResource);
    STUB(pfnVolBlt1);
    STUB(pfnBufBlt1);
    STUB(pfnTexBlt1);
    STUB(pfnDiscard);
    STUB(pfnOfferResources);
    STUB(pfnReclaimResources);
    STUB(pfnCheckDirectFlipSupport);
    STUB(pfnCreateResource2);
    STUB(pfnCheckMultiPlaneOverlaySupport);
    STUB(pfnPresentMultiPlaneOverlay);
    STUB(pfnFlush1);
    STUB(pfnCheckCounterInfo);
    STUB(pfnCheckCounter);
    STUB(pfnUpdateSubresourceUP);
    STUB(pfnPresent1);
    STUB(pfnCheckPresentDurationSupport);
    STUB(pfnSetMarker);
    STUB(pfnSetMarkerMode);
    STUB(pfnTrimResidencySet);
    STUB(pfnAcquireResource);
    STUB(pfnReleaseResource);
}

} // namespace bc250::umd::d3d9
