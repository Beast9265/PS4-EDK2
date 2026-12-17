// SPDX-License-Identifier: MIT
// OpenAdapter: the D3D9 runtime's entry into this driver (the first entry of UserModeDriverName and
// UserModeDriverNameWow, docs/d3d9-ddi.md).
#include "device9.h"
#include "adapter-config.h"
#include "adapter-identity.h"
#include "../../contract/amdgpu_driver_package.h"
#include <new>
#include <cstdlib>

namespace bc250::umd::d3d9 {
namespace {

struct Adapter9 {
    HANDLE runtime = nullptr;
    UINT64 luid = 0;
    std::wstring engine_path, icd_path;
    unsigned char engine_sha256[32]{}, icd_sha256[32]{};
    bool authenticode = false;
    EngineModules modules;
    std::mutex mutex;
};

struct DeviceHandle9 { Device9 *device; };

void module_anchor() {}

HRESULT module_directory(std::wstring &directory) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&module_anchor), &module))
        return HRESULT_FROM_WIN32(GetLastError());
    std::vector<wchar_t> path(32768);
    DWORD count = GetModuleFileNameW(module, path.data(), DWORD(path.size()));
    if (!count || count >= path.size()) return E_FAIL;
    directory.assign(path.data(), count);
    const auto slash = directory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return E_FAIL;
    directory.resize(slash + 1);
    return S_OK;
}

HRESULT read_config(const std::wstring &path, AdapterConfiguration &config) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    AdapterConfigRecord2 record{};
    DWORD count = 0;
    LARGE_INTEGER size{};
    BOOL ok = GetFileSizeEx(file, &size) && size.QuadPart <= LONGLONG(sizeof(record)) &&
              ReadFile(file, &record, DWORD(size.QuadPart), &count, nullptr);
    CloseHandle(file);
    if (!ok || count != size.QuadPart) return E_FAIL;
    return decode_adapter_config(&record, count, config);
}

HRESULT APIENTRY adapter_get_caps(HANDLE, const D3DDDIARG_GETCAPS *args) {
    HRESULT hr = args ? bc250::umd::d3d9::get_caps(*args) : E_INVALIDARG;
    {
        static int trace = -1;
        if (trace < 0) { char v[4]; trace = GetEnvironmentVariableA("PS4_D3D9_TRACE", v, sizeof(v)) ? 1 : 0; }
        if (trace && args) log("GetCaps type %u size %u: 0x%08lX", unsigned(args->Type), args->DataSize, hr);
    }
    if (FAILED(hr)) log("GetCaps type %u size %u: 0x%08lX", args ? unsigned(args->Type) : 0u, args ? args->DataSize : 0u, hr);
    return hr;
}

HRESULT APIENTRY create_device(HANDLE handle, D3DDDIARG_CREATEDEVICE *args) {
    auto *a = static_cast<Adapter9 *>(handle);
    if (!a || !args || !args->pDeviceFuncs || !args->pCallbacks) {
        log("CreateDevice: arguments adapter %p args %p funcs %p callbacks %p", a, args, args ? args->pDeviceFuncs : nullptr,
            args ? args->pCallbacks : nullptr);
        return E_INVALIDARG;
    }
    try {
        std::lock_guard<std::mutex> lock(a->mutex);
        if (!a->modules.loaded()) {
            HRESULT hr = a->modules.open(a->engine_path.c_str(), a->icd_path.c_str(), a->engine_sha256, a->icd_sha256,
                                         a->authenticode);
            if (FAILED(hr)) { log("engine modules: 0x%08lX", hr); return hr; }
        }
        auto device = std::make_unique<Device9>();
        HRESULT hr;
        {
            RuntimeDomain::Scope scope(device->domain());
            hr = device->initialize(*args, a->luid, a->modules);
            if (FAILED(hr)) device->close();
        }
        if (FAILED(hr)) { log("CreateDevice: 0x%08lX", hr); return hr; }
        fill_device_funcs(*args->pDeviceFuncs);
        // GPU-VA submission: no runtime command buffer, allocation list or patch list (as D3D9On12 answers)
        args->pAllocationList = nullptr; args->pPatchLocationList = nullptr; args->CommandBuffer = 0;
        args->hDevice = device.release();
        log("CreateDevice: interface %u version 0x%08X", args->Interface, args->Version);
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
}

HRESULT APIENTRY close_adapter(HANDLE handle) {
    delete static_cast<Adapter9 *>(handle);
    return S_OK;
}

} // namespace
} // namespace bc250::umd::d3d9

extern "C" HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *args) {
    using namespace bc250::umd;
    using namespace bc250::umd::d3d9;
    if (!args || !args->pAdapterFuncs || !args->pAdapterCallbacks) return E_INVALIDARG;
    log("OpenAdapter: entry, interface %u version 0x%08X", args->Interface, args->Version);
    try {
        auto a = std::make_unique<Adapter9>();
        std::wstring directory;
        HRESULT hr = module_directory(directory);
        if (FAILED(hr)) return hr;
        AdapterConfiguration config{};
        hr = read_config(directory + AMDGPU_D3D11_CONFIG_FILE, config);
        if (FAILED(hr)) { log("OpenAdapter: configuration 0x%08lX", hr); return hr; }
        a->engine_path = directory + AMDGPU_DXVK_FILE;
        a->icd_path = directory + AMDGPU_D3D11_ICD_FILE;
        std::memcpy(a->engine_sha256, config.engine_sha256, sizeof(a->engine_sha256));
        std::memcpy(a->icd_sha256, config.icd_sha256, sizeof(a->icd_sha256));
        a->authenticode = config.authenticode;
        a->runtime = args->hAdapter;
        hr = query_adapter_identity(args->hAdapter, args->pAdapterCallbacks->pfnQueryAdapterInfoCb, a->luid);
        if (FAILED(hr)) { log("OpenAdapter: adapter identity 0x%08lX", hr); return hr; }
        D3DDDI_ADAPTERFUNCS funcs{};
        funcs.pfnGetCaps = adapter_get_caps;
        funcs.pfnCreateDevice = create_device;
        funcs.pfnCloseAdapter = close_adapter;
        *args->pAdapterFuncs = funcs;
        // The Windows 8 interface (WDDM 1.2 device entries). Measured on 26100: with WDDM 2.0 or later the runtime
        // refused the device after CreateDevice returned (D3DERR_NOTAVAILABLE, no further DDI call); with WIN8 and
        // WIN7 it runs. The runtime callbacks still include the GPU-VA ones this driver uses (pfnCreateContextVirtualCb).
        // PS4_D3D9_DDIVERSION=0x.... overrides it.
        args->DriverVersion = D3D_UMD_INTERFACE_VERSION_WIN8;
        {
            char v[16];
            if (GetEnvironmentVariableA("PS4_D3D9_DDIVERSION", v, sizeof(v))) args->DriverVersion = UINT(strtoul(v, nullptr, 0));
        }
        args->hAdapter = a.release();
        log("OpenAdapter: interface %u version 0x%08X", args->Interface, args->Version);
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
}
