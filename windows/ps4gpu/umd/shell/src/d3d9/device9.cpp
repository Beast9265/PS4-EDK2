// SPDX-License-Identifier: MIT
// The D3D9 device owner: runtime callbacks, hosted RADV, the engine's D3D9 device, runtime surfaces, present.
// The same pieces as the D3D11 DeviceOwner (device-owner.cpp), with CreateDevice9 in place of CreateDevice and
// the D3D9 present callback in place of DXGI's.
#include "device9.h"
#include "engine-abi.h"
#include "runtime-surface-format.h"
#include "diagnostics.h"
#include "../../contract/amdgpu_wddm_surface_format.h"
#include <cstdarg>
#include <cstdio>
#include <algorithm>

namespace bc250::umd::d3d9 {

void log(const char *format, ...) noexcept {
    char text[600];
    va_list args;
    va_start(args, format);
    int n = std::vsnprintf(text, sizeof(text) - 2, format, args);
    va_end(args);
    if (n < 0) return;
    if (n > int(sizeof(text) - 2)) n = int(sizeof(text) - 2);
    text[n] = '\n'; text[n + 1] = 0;
    OutputDebugStringA("ps4 d3d9: ");
    OutputDebugStringA(text);
    // PS4_D3D9_LOG=<file>: the same lines appended to a file (a test without a debugger)
    char path[MAX_PATH];
    if (GetEnvironmentVariableA("PS4_D3D9_LOG", path, sizeof(path))) {
        HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, text, DWORD(n + 1), &w, nullptr); CloseHandle(f); }
    }
}

namespace {
void module_anchor() {}

HRESULT vk_error(VkResult r) {
    if (r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY) return E_OUTOFMEMORY;
    if (r == VK_ERROR_DEVICE_LOST) return D3DERR_DEVICELOST;
    return E_FAIL;
}

// The D3D9 formats a back buffer or primary may have, as the runtime-surface table (DXGI) names them.
DXGI_FORMAT surface_dxgi(D3DFORMAT format) {
    switch (format) {
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case D3DFMT_A2B10G10R10: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case D3DFMT_A16B16G16R16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// TextureImportDispatch over the D3D9 engine. The dispatch is typed on ID3D11Texture2D, which the runtime
// surface code only stores, waits on and releases; here it carries an IDirect3DSurface9 (both are IUnknown).
struct ImportContext { IBc250DxvkDevice9 *engine; D3DFORMAT format; };

TextureImportDispatch import_dispatch(ImportContext &context) {
    return {&context,
        [](void *c, const D3D11_TEXTURE2D_DESC1 *d, VkImageCreateInfo *info) {
            auto *ctx = static_cast<ImportContext *>(c);
            return ctx->engine->GetSurfaceImageCreateInfo(d->Width, d->Height, ctx->format, D3DUSAGE_RENDERTARGET, info);
        },
        [](void *c, const D3D11_TEXTURE2D_DESC1 *d, const VkImageCreateInfo *info, VkImage image, ID3D11Texture2D **out) {
            auto *ctx = static_cast<ImportContext *>(c);
            return ctx->engine->CreateSurfaceFromImage(d->Width, d->Height, ctx->format, D3DUSAGE_RENDERTARGET, image,
                info->tiling, reinterpret_cast<IDirect3DSurface9 **>(out));
        },
        [](void *c, ID3D11Texture2D *t) {
            return static_cast<ImportContext *>(c)->engine->WaitForResourceIdle(reinterpret_cast<IDirect3DSurface9 *>(t));
        },
        [](ID3D11Texture2D *t) { return reinterpret_cast<IUnknown *>(t)->Release(); }};
}
} // namespace

Device9::~Device9() = default;

HRESULT Device9::initialize(const D3DDDIARG_CREATEDEVICE &args, UINT64 luid, const EngineModules &modules) {
    if (!runtime_.domain.entered() || engine_) return E_UNEXPECTED;
    const D3DDDI_DEVICECALLBACKS *cb = args.pCallbacks;
    if (!cb || !args.hDevice || !cb->pfnCreateContextVirtualCb || !cb->pfnDestroyContextCb ||
        !cb->pfnDestroySynchronizationObjectCb || !cb->pfnPresentCb)
    {
        log("CreateDevice callbacks: device %p cb %p virtual %p destroy %p sync %p present %p", args.hDevice, cb,
            cb ? (void *)cb->pfnCreateContextVirtualCb : nullptr, cb ? (void *)cb->pfnDestroyContextCb : nullptr,
            cb ? (void *)cb->pfnDestroySynchronizationObjectCb : nullptr, cb ? (void *)cb->pfnPresentCb : nullptr);
        return E_NOTIMPL;
    }
    runtime_.hDevice = args.hDevice;
    runtime_.KTCallbacks = *cb;
    D3DDDICB_CREATECONTEXTVIRTUAL create{}; create.EngineAffinity = 1;
    HRESULT hr = runtime_.KTCallbacks.pfnCreateContextVirtualCb(runtime_.hDevice, &create);
    if (FAILED(hr)) { log("CreateContextVirtualCb: 0x%08lX (interface %u version 0x%08X flags 0x%08X)", hr, args.Interface,
                          args.Version, args.Flags.Value); return hr; }
    runtime_.present_context = create.hContext;
    if (!runtime_.present_context) return E_FAIL;

    const void *entries[] = {reinterpret_cast<const void *>(&module_anchor),
        reinterpret_cast<const void *>(modules.functions().CreateDevice9),
        reinterpret_cast<const void *>(modules.get_instance_proc_addr())};
    for (unsigned i = 0; i < 3; ++i)
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(entries[i]), &modules_[i])) {
            log("module reference %u (%p, abi 0x%08X, table size %u): error %lu", i, entries[i],
                modules.functions().AbiVersion, modules.functions().Size, GetLastError());
            return HRESULT_FROM_WIN32(GetLastError());
        }

    auto host = host_descriptor(bridge_, luid);
    hr = instance_.open(modules.get_instance_proc_addr(), host, 0);
    if (FAILED(hr)) { log("hosted instance: 0x%08lX", hr); return hr; }
    hr = open_engine(modules);
    if (FAILED(hr)) { log("engine device: 0x%08lX", hr); return hr; }
    hr = engine_->GetD3D9Device(__uuidof(IDirect3DDevice9), reinterpret_cast<void **>(&device_));
    if (SUCCEEDED(hr) && !device_) hr = E_FAIL;
    return hr;
}

HRESULT Device9::open_engine(const EngineModules &modules) {
    funcs_ = modules.functions();
    const auto &instance = instance_.info();
    if (funcs_.Size < sizeof(funcs_) || !compatible_engine_abi(funcs_.AbiVersion, 0x00010005u) || !funcs_.CreateDevice9)
        return E_NOINTERFACE;
    auto get = instance.GetInstanceProcAddr;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(get(instance.Instance, "vkCreateDevice"));
    auto queue = reinterpret_cast<PFN_vkGetDeviceQueue>(get(instance.Instance, "vkGetDeviceQueue"));
    destroy_device_ = reinterpret_cast<PFN_vkDestroyDevice>(get(instance.Instance, "vkDestroyDevice"));
    if (!create || !queue || !destroy_device_) return E_NOINTERFACE;
    requirements_ = {}; requirements_.Size = sizeof(requirements_);
    HRESULT hr = funcs_.QueryDeviceRequirements(&instance, &requirements_);
    if (FAILED(hr)) return hr;
    have_requirements_ = true;
    if (!requirements_.Features || (requirements_.ExtensionCount && !requirements_.ExtensionNames)) return E_INVALIDARG;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = requirements_.QueueFamily; q.queueCount = 1; q.pQueuePriorities = &priority;
    VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    ci.pNext = requirements_.Features; ci.queueCreateInfoCount = 1; ci.pQueueCreateInfos = &q;
    ci.enabledExtensionCount = requirements_.ExtensionCount; ci.ppEnabledExtensionNames = requirements_.ExtensionNames;
    VkResult result = create(instance.PhysicalDevice, &ci, nullptr, &vkdevice_.Device);
    if (result != VK_SUCCESS) { vkdevice_.Device = VK_NULL_HANDLE; return vk_error(result); }
    vkdevice_.Size = sizeof(vkdevice_); vkdevice_.QueueFamily = requirements_.QueueFamily;
    vkdevice_.ExtensionCount = requirements_.ExtensionCount; vkdevice_.ExtensionNames = requirements_.ExtensionNames;
    vkdevice_.Features = requirements_.Features;
    queue(vkdevice_.Device, vkdevice_.QueueFamily, 0, &vkdevice_.Queue);
    if (!vkdevice_.Queue) return E_FAIL;
    services_ = {}; services_.Size = sizeof(services_);
    // the engine's (DXVK's) log lines go where this driver's go
    services_.Log = [](void *, UINT32 level, const char *message) { log("dxvk[%u] %s", level, message ? message : ""); };
    BC250_DXVK_DEVICE_CREATE_INFO info{}; info.Size = sizeof(info); info.AbiVersion = 0x00010005u;
    info.Instance = &instance; info.Device = &vkdevice_; info.Services = &services_;
    info.FeatureLevel = D3D_FEATURE_LEVEL_9_3; info.Threading = BC250_DXVK_THREADING_INLINE;
    hr = funcs_.CreateDevice9(&info, &engine_);
    if (FAILED(hr) || !engine_) return FAILED(hr) ? hr : E_FAIL;
    return S_OK;
}

HRESULT Device9::prepare_surface_import() {
    if (!runtime_.domain.entered() || !engine_ || !vkdevice_.Device) return E_UNEXPECTED;
    if (!surface_vk_.create) {
        const auto &instance = instance_.info();
        auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(instance.GetInstanceProcAddr(instance.Instance, "vkGetDeviceProcAddr"));
        auto memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            instance.GetInstanceProcAddr(instance.Instance, "vkGetPhysicalDeviceMemoryProperties"));
        if (!gdpa || !memory) return E_NOTIMPL;
        RuntimeImageDispatch vk{};
#define LOAD(field, type, name) vk.field = reinterpret_cast<type>(gdpa(vkdevice_.Device, name)); if (!vk.field) return E_NOTIMPL
        LOAD(create, PFN_vkCreateImage, "vkCreateImage");
        LOAD(destroy, PFN_vkDestroyImage, "vkDestroyImage");
        LOAD(layout, PFN_vkGetImageSubresourceLayout, "vkGetImageSubresourceLayout");
        LOAD(memory.requirements, PFN_vkGetImageMemoryRequirements, "vkGetImageMemoryRequirements");
        LOAD(memory.allocate, PFN_vkAllocateMemory, "vkAllocateMemory");
        LOAD(memory.bind, PFN_vkBindImageMemory, "vkBindImageMemory");
        LOAD(memory.free, PFN_vkFreeMemory, "vkFreeMemory");
#undef LOAD
        memory(instance.PhysicalDevice, &surface_memory_);
        surface_vk_ = vk;
    }
    if (!surface_queue_.queue) return create_surface_paging_queue(runtime_, surface_queue_);
    return S_OK;
}

HRESULT Device9::create_runtime_surface(Resource9 &resource, D3DDDI_VIDEO_PRESENT_SOURCE_ID source, HANDLE runtime_resource) {
    const DXGI_FORMAT dxgi = surface_dxgi(resource.format);
    const auto *row = dxgi != DXGI_FORMAT_UNKNOWN ? runtime_surface_format(dxgi) : nullptr;
    if (!row) return E_NOTIMPL;
    HRESULT hr = prepare_surface_import();
    if (FAILED(hr)) return hr;
    RuntimeSurfaceRequest r{};
    // the runtime's resource handle ties the allocation to its resource: a primary has to be (SetDisplayMode, flips)
    r.runtime_resource = runtime_resource;
    r.primary = resource.flags.Primary != 0;
    r.vidpn_source = r.primary ? source : 0;
    // The D3D9 runtime creates a fullscreen primary as a shared resource (D3DKMT CreateShared). VidMm admits a
    // shareable allocation in the local segment only without a CPU view ("Shareable can only be used in combination
    // with CpuVisible if the supported segment set contains exclusively aperture segments"), and a primary is
    // rendered and flipped by the GPU alone: the scan-out record places it in VRAM, physically contiguous, with no
    // CPU mapping.
    r.scanout = r.primary;
    const UINT pitch = runtime_surface_pitch(resource.width, row->bytes_per_pixel);
    const UINT64 bytes = (UINT64(pitch) * ((resource.height + 3) & ~3u) + 4095) & ~UINT64(4095);
    r.surface = {BC250_WDDM_ALLOCATION_PRIVATE_MAGIC, 1, resource.width, resource.height, pitch, row->d3dddi, bytes};
    D3D11_TEXTURE2D_DESC1 desc{resource.width, resource.height, 1, 1, dxgi, {1, 0}, D3D11_USAGE_DEFAULT,
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0, D3D11_TEXTURE_LAYOUT_UNDEFINED};
    r.texture = {BC250_SURFACE_RESOURCE_MAGIC, BC250_SURFACE_RESOURCE_TEXTURE_VERSION, 0,
        r.primary ? BC250_SURFACE_RESOURCE_PRIMARY | BC250_SURFACE_RESOURCE_SCANOUT : 0u,
        desc.Width, desc.Height, 1, 1, UINT(desc.Format), 1, 0, UINT(desc.Usage), desc.BindFlags, 0, 0, 0};
    surfaces_.push_back(std::make_unique<RuntimeSurface>());
    RuntimeSurface &surface = *surfaces_.back();
    resource.runtime = &surface;
    hr = begin_runtime_surface(runtime_, surface_queue_, r, desc, surface);
    if (SUCCEEDED(hr)) hr = wait_surface_paging(runtime_, surface.queue, surface.mapping);
    if (hr == S_OK) {
        ImportContext context{engine_, resource.format};
        hr = finish_runtime_surface(vkdevice_.Device, surface_vk_, import_dispatch(context), surface_memory_, surface);
    }
    if (hr != S_OK) {
        log("runtime surface %ux%u format %u: 0x%08lX", resource.width, resource.height, unsigned(resource.format), hr);
        close_runtime_surface(resource);
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto *object = reinterpret_cast<IDirect3DSurface9 *>(surface.texture.texture);
    object->AddRef();
    resource.surfaces.assign(1, object);
    resource.object = object;
    object->AddRef();
    return S_OK;
}

HRESULT Device9::open_runtime_surface(Resource9 &resource, HANDLE runtime_resource, D3DKMT_HANDLE allocation,
                                      D3DKMT_HANDLE kernel_resource, const BC250_WDDM_ALLOCATION_PRIVATE &metadata) {
    const DXGI_FORMAT dxgi = surface_dxgi(resource.format);
    if (dxgi == DXGI_FORMAT_UNKNOWN) return E_NOTIMPL;
    HRESULT hr = prepare_surface_import();
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC1 desc{metadata.Width, metadata.Height, 1, 1, dxgi, {1, 0}, D3D11_USAGE_DEFAULT,
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0, D3D11_TEXTURE_LAYOUT_UNDEFINED};
    RuntimeSurfaceAllocation opened{runtime_resource, allocation, kernel_resource};
    surfaces_.push_back(std::make_unique<RuntimeSurface>());
    RuntimeSurface &surface = *surfaces_.back();
    // The kernel driver backs every allocation with whole pages (Size = ROUND_TO_PAGES of the record's), and the
    // import takes whole pages only: a GDI surface's record carries pitch times height as it is.
    BC250_WDDM_ALLOCATION_PRIVATE whole = metadata;
    whole.Size = (whole.Size + 4095) & ~0xFFFull;
    hr = adopt_runtime_surface(runtime_, surface_queue_, opened, whole, desc, surface);
    if (surface.phase == SurfacePhase::empty) {      // refused before the allocation changed hands
        surfaces_.pop_back();
        log("opened surface %lux%lu format %lu refused: 0x%08lX", metadata.Width, metadata.Height, metadata.Format, hr);
        return FAILED(hr) ? hr : E_FAIL;
    }
    resource.runtime = &surface;
    const char *stage = "map";
    if (SUCCEEDED(hr)) { stage = "paging"; hr = wait_surface_paging(runtime_, surface.queue, surface.mapping); }
    if (hr == S_OK) {
        stage = "import";
        ImportContext context{engine_, resource.format};
        hr = finish_runtime_surface(vkdevice_.Device, surface_vk_, import_dispatch(context), surface_memory_, surface);
    }
    if (hr != S_OK) {
        log("opened surface: %s failed (va 0x%llX, %llu bytes, fence %llu, resident %d)", stage,
            static_cast<unsigned long long>(surface.mapping.address), static_cast<unsigned long long>(surface.bytes),
            static_cast<unsigned long long>(surface.mapping.fence), int(surface.mapping.resident));
        log("opened surface %lux%lu format %lu: 0x%08lX", metadata.Width, metadata.Height, metadata.Format, hr);
        close_runtime_surface(resource);
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto *object = reinterpret_cast<IDirect3DSurface9 *>(surface.texture.texture);
    object->AddRef();
    resource.surfaces.assign(1, object);
    resource.object = object;
    object->AddRef();
    return S_OK;
}

HRESULT Device9::close_runtime_surface(Resource9 &resource) {
    if (!resource.runtime) return S_OK;
    auto position = std::find_if(surfaces_.begin(), surfaces_.end(), [&](const auto &p) { return p.get() == resource.runtime; });
    if (position == surfaces_.end()) return E_INVALIDARG;
    // the runtime surface keeps its own reference; ours (object, surfaces[0]) go first
    for (auto *s : resource.surfaces) if (s) s->Release();
    resource.surfaces.clear();
    if (resource.object) { resource.object->Release(); resource.object = nullptr; }
    ImportContext context{engine_, resource.format};
    HRESULT hr = bc250::umd::close_runtime_surface(bridge_, vkdevice_.Device, surface_vk_, import_dispatch(context), **position);
    if (hr == S_OK) surfaces_.erase(position);
    resource.runtime = nullptr;
    return hr;
}

HRESULT Device9::present(Resource9 &source, Resource9 *destination) {
    if (!source.runtime || !source.runtime->allocation.allocation) return E_INVALIDARG;
    if (bridge_.device_lost || bridge_.submission_failed) return D3DERR_DEVICELOST;
    // PS4_D3D9_TRACE: the stages' time, averaged over 120 presents
    static LARGE_INTEGER freq{};
    static double acc[4]{};
    static unsigned frames = 0;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t0, t1, t2, t3, t4;
    QueryPerformanceCounter(&t0);
    HRESULT hr = engine_->SubmitForPresent(source.surfaces.empty() ? nullptr : source.surfaces[0]);
    if (FAILED(hr)) return hr;
    QueryPerformanceCounter(&t1);
    hr = queue_present_wait(bridge_);
    if (FAILED(hr)) return hr;
    QueryPerformanceCounter(&t2);
    D3DDDICB_PRESENT present{};
    present.hSrcAllocation = source.runtime->allocation.allocation;
    present.hDstAllocation = destination && destination->runtime ? destination->runtime->allocation.allocation : 0;
    present.hContext = runtime_.present_context;
    hr = runtime_.KTCallbacks.pfnPresentCb(runtime_.hDevice, &present);
    if (FAILED(hr)) return hr;
    QueryPerformanceCounter(&t3);
    hr = signal_present(bridge_);
    QueryPerformanceCounter(&t4);
    const double ms = 1000.0 / double(freq.QuadPart);
    acc[0] += (t1.QuadPart - t0.QuadPart) * ms; acc[1] += (t2.QuadPart - t1.QuadPart) * ms;
    acc[2] += (t3.QuadPart - t2.QuadPart) * ms; acc[3] += (t4.QuadPart - t3.QuadPart) * ms;
    if (++frames == 120) {
        char v[4];
        if (GetEnvironmentVariableA("PS4_D3D9_TRACE", v, sizeof(v)))
            log("present ms avg: submit %.2f wait %.2f presentcb %.2f signal %.2f", acc[0] / 120, acc[1] / 120,
                acc[2] / 120, acc[3] / 120);
        frames = 0; acc[0] = acc[1] = acc[2] = acc[3] = 0;
    }
    return hr;
}

HRESULT Device9::close() {
    if (!runtime_.domain.entered()) return E_UNEXPECTED;
    HRESULT hr = S_OK;
    if (vkdevice_.Device) {
        hr = wait_present_idle(bridge_);
        if (FAILED(hr) && hr != D3DDDIERR_DEVICEREMOVED) return hr;
    }
    if (device_) { device_->Release(); device_ = nullptr; }
    surfaces_.clear();
    hr = destroy_surface_paging_queue(runtime_, surface_queue_);
    if (hr != S_OK) return hr;
    if (engine_) {
        const ULONG remaining = engine_->Release(); engine_ = nullptr;
        if (remaining) { log("engine device still referenced (%lu) at close", remaining); return E_UNEXPECTED; }
    }
    if (vkdevice_.Device) { destroy_device_(vkdevice_.Device, nullptr); vkdevice_ = {}; }
    if (have_requirements_) { funcs_.FreeDeviceRequirements(&requirements_); have_requirements_ = false; }
    for (auto &progress : bridge_.progress) progress = {};
    hr = instance_.close();
    if (FAILED(hr)) return hr;
    if (bridge_.present_sync) {
        D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy{}; destroy.hSyncObject = bridge_.present_sync;
        runtime_.KTCallbacks.pfnDestroySynchronizationObjectCb(runtime_.hDevice, &destroy);
        bridge_.present_sync = 0;
    }
    if (runtime_.present_context) {
        D3DDDICB_DESTROYCONTEXT destroy{}; destroy.hContext = runtime_.present_context;
        runtime_.KTCallbacks.pfnDestroyContextCb(runtime_.hDevice, &destroy);
        runtime_.present_context = nullptr;
    }
    for (int i = 2; i >= 0; --i)
        if (modules_[i]) { FreeLibrary(modules_[i]); modules_[i] = nullptr; }
    return S_OK;
}

} // namespace bc250::umd::d3d9
