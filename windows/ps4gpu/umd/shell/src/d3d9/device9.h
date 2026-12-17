// SPDX-License-Identifier: MIT
// PS4 D3D9 user-mode driver (docs/d3d9-ddi.md): the D3D9 DDI of the D3D11.1 shell, on DXVK's D3D9 device as an
// engine (IBc250DxvkDevice9, engine ABI 1.5). One translation layer: D3D9 DDI -> IDirect3DDevice9Ex -> hosted RADV.
#pragma once
#include <d3d9.h>
#include "runtime-bridge.h"
#include "hosted-instance.h"
#include "engine-modules.h"
#include "runtime-surface.h"
#include <d3dumddi.h>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace bc250::umd::d3d9 {

void log(const char *format, ...) noexcept;

// One D3D9 DDI resource (the driver handle the runtime keeps).
struct Resource9 {
    enum class Kind { surface, texture, cube, volume, vertex, index } kind = Kind::surface;
    IDirect3DResource9 *object = nullptr;      // engine object, one reference
    std::vector<IDirect3DSurface9 *> surfaces; // Kind::surface: [0]; textures: per subresource, lazily
    RuntimeSurface *runtime = nullptr;         // back buffers and primaries: a runtime allocation (pfnPresentCb)
    D3DFORMAT format = D3DFMT_UNKNOWN;
    D3DDDI_POOL pool = D3DDDIPOOL_VIDEOMEMORY;
    UINT levels = 1, width = 0, height = 0, depth = 0, bytes = 0;
    D3DDDI_RESOURCEFLAGS flags{};
    // system-memory resources: the runtime's own memory (D3DDDI_SURFACEINFO::pSysMem) per subresource; the engine's
    // copy is synchronized with it around every GPU access (ddi9-device.cpp sync_*)
    struct UserMemory { void *data; UINT pitch, slice_pitch, width, height, depth; };
    std::vector<UserMemory> user;
};

class Device9 final {
public:
    Device9() : instance_(runtime_.domain) { bridge_.device = &runtime_; }
    Device9(const Device9 &) = delete;
    Device9 &operator=(const Device9 &) = delete;
    ~Device9();

    HRESULT initialize(const D3DDDIARG_CREATEDEVICE &args, UINT64 luid, const EngineModules &modules);
    HRESULT close();

    RuntimeDomain &domain() { return runtime_.domain; }
    RuntimeDevice &runtime() { return runtime_; }
    HostBridge &bridge() { return bridge_; }
    IBc250DxvkDevice9 *engine() const { return engine_; }
    IDirect3DDevice9 *d3d() const { return device_; }

    // A render target surface on a runtime allocation (the back buffers the runtime presents).
    HRESULT create_runtime_surface(Resource9 &resource, D3DDDI_VIDEO_PRESENT_SOURCE_ID source, HANDLE runtime_resource);
    // A surface another device created and the runtime opened for this one (pfnOpenResource): the window's GDI
    // surface a windowed present blits into on the GPU. Imported by its GPU address like a back buffer.
    HRESULT open_runtime_surface(Resource9 &resource, HANDLE runtime_resource, D3DKMT_HANDLE allocation,
                                 D3DKMT_HANDLE kernel_resource, const BC250_WDDM_ALLOCATION_PRIVATE &metadata);
    HRESULT close_runtime_surface(Resource9 &resource);
    HRESULT present(Resource9 &source, Resource9 *destination);

    // DDI state the engine does not keep the DDI's way: user-memory streams and indices (the API's *UP draws
    // unbind stream 0 and the indices, the DDI's do not), the viewport the DDI sends in two halves.
    struct Stream { Resource9 *buffer = nullptr; UINT offset = 0, stride = 0; const void *um = nullptr; UINT um_stride = 0; };
    struct State {
        Stream streams[16];
        Resource9 *indices = nullptr;
        const void *um_indices = nullptr;
        UINT um_index_size = 0;
        D3DVIEWPORT9 viewport{0, 0, 0, 0, 0.0f, 1.0f};
        IDirect3DIndexBuffer9 *scratch_indices = nullptr;   // DrawIndexedPrimitive2's indices on a vertex buffer
        UINT scratch_bytes = 0, scratch_used = 0;
    } state;

private:
    HRESULT open_engine(const EngineModules &modules);
    HRESULT prepare_surface_import();

    RuntimeDevice runtime_;
    HostBridge bridge_{};
    HostedInstance instance_;
    BC250_DXVK_ENGINE_FUNCS funcs_{};
    BC250_DXVK_DEVICE_REQUIREMENTS requirements_{};
    BC250_DXVK_VULKAN_DEVICE vkdevice_{};
    BC250_DXVK_SHELL_SERVICES services_{};
    PFN_vkDestroyDevice destroy_device_ = nullptr;
    bool have_requirements_ = false;
    IBc250DxvkDevice9 *engine_ = nullptr;
    IDirect3DDevice9 *device_ = nullptr;
    SurfacePagingQueue surface_queue_{};
    RuntimeImageDispatch surface_vk_{};
    VkPhysicalDeviceMemoryProperties surface_memory_{};
    std::vector<std::unique_ptr<RuntimeSurface>> surfaces_;
    HMODULE modules_[3]{};
};

// ddi9-device.cpp
void fill_device_funcs(D3DDDI_DEVICEFUNCS &funcs);
// ddi9-caps.cpp
HRESULT get_caps(const D3DDDIARG_GETCAPS &args);

} // namespace bc250::umd::d3d9
