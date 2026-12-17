// SPDX-License-Identifier: MIT
// PS4 (Liverpool): the H.264 decoder of the D3D11.1 video DDI on the UVD block. See ddi-uvd.h.
//
// One frame: BeginFrame names the output (a slice of an NV12 texture), SubmitBuffers hands over the DXVA buffers
// (picture parameters, inverse quantisation matrices, slice control, bitstream), EndFrame decodes:
//   1. the UVD message (ruvd_msg with ruvd_h264, the layout of Mesa's ac_uvd_dec.c / r600 radeon_uvd.c) is written
//      into a host buffer of this decoder;
//   2. the KMD runs the job in this process's GPU address space (LVP_UVD_JOB_PROCESS_VM): message, decoder DPB,
//      feedback, the bitstream where the application wrote it, and a linear NV12 target of this decoder;
//   3. a command buffer on the engine's queue copies both planes of that target into the application's texture.
// Nothing of the picture passes through the CPU.
#include "ddi-uvd.h"
#include "device-owner.h"
#include "ddi-resource.h"
#include <d3d11.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <dxva.h>
#include <vulkan/vulkan.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <thread>
#include <vector>
#include "../d3d12/stdio-log.h"
#include "ruvd.h"
#include "liverpool_uvd_job.h"

// DXVK's interop interfaces (dxgi_interfaces.h), declared here with the same layout: DXVK's own header and the WDK's
// do not go into one translation unit.
struct IDXGIVkInteropDeviceUvd;
MIDL_INTERFACE("5546cf8c-77e7-4341-b05d-8d4d5000e77d")
IDXGIVkInteropSurfaceUvd : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDevice(IDXGIVkInteropDeviceUvd **ppDevice) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanImageInfo(VkImage *pHandle, VkImageLayout *pLayout, VkImageCreateInfo *pInfo) = 0;
};
MIDL_INTERFACE("0493ad63-b9db-40d6-a5fa-33629de9d66b")
IDXGIVkInteropBufferUvd : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDevice(IDXGIVkInteropDeviceUvd **ppDevice) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanBufferInfo(VkDeviceAddress *pGpuAddress, VkBuffer *pHandle, VkDeviceSize *pOffset,
                                                          VkBufferCreateInfo *pInfo) = 0;
};
MIDL_INTERFACE("e2ef5fa5-dc21-4af7-90c4-f67ef6a09323")
IDXGIVkInteropDeviceUvd : public IUnknown {
    virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance *pInstance, VkPhysicalDevice *pPhysDev, VkDevice *pDevice) = 0;
    virtual void STDMETHODCALLTYPE GetSubmissionQueue(VkQueue *pQueue, uint32_t *pQueueFamilyIndex) = 0;
    virtual void STDMETHODCALLTYPE TransitionSurfaceLayout(IDXGIVkInteropSurfaceUvd *pSurface, const VkImageSubresourceRange *pSubresources,
                                                           VkImageLayout OldLayout, VkImageLayout NewLayout) = 0;
    virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
    virtual void STDMETHODCALLTYPE LockSubmissionQueue() = 0;
    virtual void STDMETHODCALLTYPE ReleaseSubmissionQueue() = 0;
};

namespace bc250::umd::uvd {
namespace {
// DXVA2_ModeH264_E = D3D11_DECODER_PROFILE_H264_VLD_NOFGT
const GUID kH264Vld = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
const GUID kNoEncrypt = {0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr UINT kMaxWidth = 4096, kMaxHeight = 2304;
constexpr UINT kFeedback = 0x1000, kFence = 0x1800, kIb = 0x1A00, kControlBytes = 0x2000;   // in a control range
constexpr UINT kUvdNode = 2;            // the KMD's video decode node on Liverpool (docs/uvd-video-node.md)
inline uint32_t uvd_pkt0(uint32_t reg) { return reg & 0xFFFFu; }
constexpr uint32_t kRegData0 = 0x3BC4, kRegData1 = 0x3BC5, kRegCmd = 0x3BC3, kRegEngineCntl = 0x3BC6, kRegNop = 0x3BFF;

std::atomic_uint g_notes{48};
void note(const char *format, ...) {
    unsigned count = g_notes.load(std::memory_order_relaxed);
    while (count && !g_notes.compare_exchange_weak(count, count - 1, std::memory_order_relaxed)) {}
    if (!count) return;
    char line[256];
    va_list a;
    va_start(a, format);
    int n = std::snprintf(line, sizeof(line), "PS4 uvd: ");
    std::vsnprintf(line + n, sizeof(line) - n, format, a);
    va_end(a);
    OutputDebugStringA(line);
    amdgpu_wddm_log::print("%s", line);
}

inline UINT align(UINT v, UINT a) { return (v + a - 1) & ~(a - 1); }

struct Vk {
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkMapMemory MapMemory;
    PFN_vkGetBufferDeviceAddress GetBufferDeviceAddress;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkSignalSemaphore SignalSemaphore;
    PFN_vkWaitSemaphores WaitSemaphores;
};

struct GpuBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *map = nullptr;
    VkDeviceAddress va = 0;
    VkDeviceSize size = 0;
    bool view = false;                   // a range of another buffer: not freed on its own
};

struct View {
    ID3D11Resource *texture = nullptr;   // a reference
    UINT slice = 0;
};

struct Target {                          // the linear NV12 picture UVD writes for one (image, slice)
    GpuBuffer buffer;
    uint64_t lastCopy = 0;               // the frame whose copy read it last (the `copied` timeline value)
    int lastSlot = -1;                   // the slot whose copy read it last, and that slot's use count then
    uint64_t lastSlotUse = 0;
};

// One frame in flight: its message and bitstream, and the command buffer that copies its picture out.
constexpr unsigned kSlots = 4;
struct Slot {
    GpuBuffer control;                   // message @0, feedback @kFeedback, fence dword @kFence
    GpuBuffer bitstream;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;      // the copy has run (and therefore the decode before it)
    bool pending = false;
    uint64_t uses = 0;
};

struct Pending {                         // a job for the decode thread
    LVP_UVD_JOB job;
    GpuBuffer *control;
    uint64_t value;                      // signals `decoded` to this when done
    uint64_t waitCopied;                 // the target may be overwritten once `copied` reaches this
};

struct Decoder {
    DeviceOwner *owner = nullptr;
    UINT width = 0, height = 0;          // the stream's size (DXVA desc)
    UINT pitch = 0, alignedHeight = 0;   // of the linear target
    uint32_t handle = 0;
    bool created = false;
    Vk vk{};
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    IDXGIVkInteropDeviceUvd *interop = nullptr;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool fencePending = false;
    GpuBuffer control;                   // message @0, feedback @kFeedback, fence dword @kFence
    GpuBuffer dpb;
    GpuBuffer bitstream;                 // only when the engine gives no GPU address for the application's buffer
    std::map<std::pair<VkImage, UINT>, std::unique_ptr<Target>> targets;
    // Asynchronous decoding: EndFrame queues the UVD job for the decode thread and submits the copy at once, waiting
    // on the GPU for `decoded`; the copy signals `copied`. The application's thread never waits for UVD.
    VkSemaphore decoded = VK_NULL_HANDLE, copied = VK_NULL_HANDLE;
    uint64_t value = 0;
    Slot slots[kSlots];
    unsigned slotNext = 0;
    std::thread worker;
    std::mutex lock;
    std::condition_variable wake;
    std::deque<Pending> queue_;
    bool stopping = false;
    // the video decode node: a context on it, and a monitored fence its jobs signal
    HANDLE uvdCtx = nullptr;
    D3DKMT_HANDLE uvdSync = 0;
    volatile const UINT64 *uvdSyncCpu = nullptr;
    UINT64 uvdValue = 0;
    uint32_t dpbSize = 0;
    // the frame being built
    View *view = nullptr;
    DXVA_PicParams_H264 pic{};
    DXVA_Qmatrix_H264 qm{};
    bool havePic = false, haveQm = false;
    VkDeviceAddress bsVa = 0;
    UINT bsSize = 0;
    std::vector<uint8_t> bsCopy;
    unsigned frames = 0;
};

uint32_t g_handleBase = 0x50340000u ^ GetTickCount(), g_handleCounter = 0;

HRESULT load(Decoder &d) {
    const BC250_DXVK_VULKAN_INSTANCE &inst = d.owner->vulkan_instance();
    VkInstance instance = VK_NULL_HANDLE;
    if (!inst.GetInstanceProcAddr) return E_FAIL;
    if (FAILED(d.owner->device()->QueryInterface(__uuidof(IDXGIVkInteropDeviceUvd), reinterpret_cast<void **>(&d.interop))) || !d.interop) {
        note("the engine device has no Vulkan interop\n");
        return E_NOINTERFACE;
    }
    note("step: interop %p\n", (void *)d.interop);
    d.interop->GetVulkanHandles(&instance, &d.physical, &d.device);
    note("step: handles instance %p physical %p device %p\n", (void *)instance, (void *)d.physical, (void *)d.device);
    d.interop->GetSubmissionQueue(&d.queue, &d.family);
    auto gi = inst.GetInstanceProcAddr;
    d.vk.GetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)gi(instance, "vkGetDeviceProcAddr");
    d.vk.GetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)gi(instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!d.vk.GetDeviceProcAddr || !d.vk.GetPhysicalDeviceMemoryProperties || !d.device || !d.queue) return E_FAIL;
#define DEV(name) d.vk.name = (PFN_vk##name)d.vk.GetDeviceProcAddr(d.device, "vk" #name); if (!d.vk.name) { note("no vk" #name "\n"); return E_FAIL; }
    DEV(CreateBuffer) DEV(DestroyBuffer) DEV(GetBufferMemoryRequirements) DEV(AllocateMemory) DEV(FreeMemory)
    DEV(BindBufferMemory) DEV(MapMemory) DEV(GetBufferDeviceAddress) DEV(CreateCommandPool) DEV(DestroyCommandPool)
    DEV(AllocateCommandBuffers) DEV(BeginCommandBuffer) DEV(EndCommandBuffer) DEV(ResetCommandBuffer)
    DEV(CmdPipelineBarrier) DEV(CmdCopyBufferToImage) DEV(CreateFence) DEV(DestroyFence) DEV(WaitForFences)
    DEV(ResetFences) DEV(QueueSubmit) DEV(CreateSemaphore) DEV(DestroySemaphore) DEV(SignalSemaphore) DEV(WaitSemaphores)
#undef DEV
    d.vk.GetPhysicalDeviceMemoryProperties(d.physical, &d.memory);
    note("step: functions loaded, %u memory types\n", d.memory.memoryTypeCount);
    return S_OK;
}

HRESULT make_buffer(Decoder &d, VkDeviceSize size, bool host, GpuBuffer &out) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d.vk.CreateBuffer(d.device, &bi, nullptr, &out.buffer) != VK_SUCCESS) return E_OUTOFMEMORY;
    VkMemoryRequirements req{};
    d.vk.GetBufferMemoryRequirements(d.device, out.buffer, &req);
    const VkMemoryPropertyFlags want = host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                            : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < d.memory.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (d.memory.memoryTypes[i].propertyFlags & want) == want) type = i;
    if (type == UINT32_MAX) return E_OUTOFMEMORY;
    VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (d.vk.AllocateMemory(d.device, &ai, nullptr, &out.memory) != VK_SUCCESS) return E_OUTOFMEMORY;
    if (d.vk.BindBufferMemory(d.device, out.buffer, out.memory, 0) != VK_SUCCESS) return E_FAIL;
    if (host && d.vk.MapMemory(d.device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.map) != VK_SUCCESS) return E_FAIL;
    VkBufferDeviceAddressInfo ad{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    ad.buffer = out.buffer;
    out.va = d.vk.GetBufferDeviceAddress(d.device, &ad);
    out.size = size;
    if (host && out.map) std::memset(out.map, 0, size_t(size));
    return out.va ? S_OK : E_FAIL;
}

// New memory is mapped into the process's page tables by the paging queue, asynchronously. UVD runs outside the
// scheduler and must not see an address before its mapping lands: one empty submission on the engine's queue, waited
// for, orders after every paging operation issued so far (RADV makes each submission wait for the paging fence).
void wait_paging(Decoder &d) {
    if (d.fencePending) {
        d.vk.WaitForFences(d.device, 1, &d.fence, VK_TRUE, UINT64_MAX);
        d.vk.ResetFences(d.device, 1, &d.fence);
        d.fencePending = false;
    }
    d.vk.ResetCommandBuffer(d.cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    d.vk.BeginCommandBuffer(d.cmd, &bi);
    d.vk.EndCommandBuffer(d.cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &d.cmd;
    d.interop->LockSubmissionQueue();
    VkResult vr = d.vk.QueueSubmit(d.queue, 1, &si, d.fence);
    d.interop->ReleaseSubmissionQueue();
    if (vr == VK_SUCCESS) {
        d.vk.WaitForFences(d.device, 1, &d.fence, VK_TRUE, UINT64_MAX);
        d.vk.ResetFences(d.device, 1, &d.fence);
    }
}

void free_buffer(Decoder &d, GpuBuffer &b) {
    if (b.view) { b = GpuBuffer{}; return; }
    if (b.buffer) d.vk.DestroyBuffer(d.device, b.buffer, nullptr);
    if (b.memory) d.vk.FreeMemory(d.device, b.memory, nullptr);   // unmaps too
    b = GpuBuffer{};
}

// The adapter's kernel handle for D3DKMTEscape: the first adapter that answers the UVD escape (a job with no
// command). The runtime's escape callback is not used: it faulted in d3d11.dll with this job. The KMD finds this
// process's root page table itself (WddmProcessRoot: the escape runs in the calling process).
D3DKMT_HANDLE g_kmtAdapter = 0;
std::mutex g_kmtLock;

D3DKMT_HANDLE kmt_adapter() {
    std::lock_guard<std::mutex> lock(g_kmtLock);
    if (g_kmtAdapter) return g_kmtAdapter;
    D3DKMT_ENUMADAPTERS2 e{};
    if (D3DKMTEnumAdapters2(&e) || !e.NumAdapters) return 0;
    std::vector<D3DKMT_ADAPTERINFO> info(e.NumAdapters);
    e.pAdapters = info.data();
    if (D3DKMTEnumAdapters2(&e)) return 0;
    for (ULONG i = 0; i < e.NumAdapters && !g_kmtAdapter; i++) {
        LVP_UVD_JOB j{};
        j.Magic = LVP_UVD_ESCAPE_MAGIC;
        j.Version = LVP_UVD_JOB_VERSION;
        j.Status = -1;
        D3DKMT_ESCAPE esc{};
        esc.hAdapter = info[i].hAdapter;
        esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
        esc.pPrivateDriverData = &j;
        esc.PrivateDriverDataSize = sizeof(j);
        if (D3DKMTEscape(&esc) == 0) g_kmtAdapter = info[i].hAdapter;
    }
    for (ULONG i = 0; i < e.NumAdapters; i++)
        if (info[i].hAdapter != g_kmtAdapter) {
            D3DKMT_CLOSEADAPTER c{info[i].hAdapter};
            D3DKMTCloseAdapter(&c);
        }
    return g_kmtAdapter;
}

HRESULT run_job(Decoder &d, LVP_UVD_JOB &job, GpuBuffer &control) {
    job.Magic = LVP_UVD_ESCAPE_MAGIC;
    job.Version = LVP_UVD_JOB_VERSION;
    job.Flags |= LVP_UVD_JOB_PROCESS_VM;
    job.FenceVa = control.va + kFence;
    job.FenceCpu = reinterpret_cast<ULONG_PTR>(static_cast<uint8_t *>(control.map) + kFence);
    if (!job.TimeoutMs) job.TimeoutMs = 500;
    D3DKMT_ESCAPE esc{};
    esc.hAdapter = kmt_adapter();
    if (!esc.hAdapter) {
        note("no adapter answers the UVD escape\n");
        return E_FAIL;
    }
    esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    esc.pPrivateDriverData = &job;
    esc.PrivateDriverDataSize = sizeof(job);
    const NTSTATUS st = D3DKMTEscape(&esc);
    if (st != 0 || job.Status != 0) {
        note("job failed: escape 0x%08lx, job status 0x%08x, fence %u, %u us\n", (unsigned long)st, job.Status, job.Fence,
             job.Microseconds);
        return E_FAIL;
    }
    return S_OK;
}

void add_buffer(LVP_UVD_JOB &job, VkDeviceAddress va, UINT bytes) {
    job.Buffer[job.BufferCount].Address = va;
    job.Buffer[job.BufferCount].Bytes = bytes;
    job.BufferCount++;
}
void add_cmd(LVP_UVD_JOB &job, UINT cmd, UINT buffer, UINT offset = 0) {
    job.Command[job.CommandCount].Cmd = cmd;
    job.Command[job.CommandCount].Buffer = buffer;
    job.Command[job.CommandCount].Offset = offset;
    job.CommandCount++;
}

// ac_uvd_dec_dpb_size for a chip before Polaris (DPB alignment 16), with the reference count of the level the
// message names: Liverpool's firmware sizes its DPB from the level, as the kernel's amdgpu_uvd_cs_msg_decode checks.
uint32_t dpb_size(UINT w, UINT h, UINT refs) {
    const UINT width = align(w, 16), height = align(h, 16);
    UINT image = align(width * height * 3 / 2, 1024);
    const UINT wmb = width / 16, hmb = align(height / 16, 2);
    return image * refs + refs * align(wmb * hmb * 192, 64) + align(wmb * hmb * 32, 64);
}

// ---- the video decode node ----
HRESULT node_open(Decoder &d) {
    auto &rt = d.owner->runtime();
    auto &cb = rt.KTCallbacks;
    if (!cb.pfnCreateContextVirtualCb || !cb.pfnSubmitCommandCb || !cb.pfnCreateSynchronizationObject2Cb ||
        !cb.pfnSignalSynchronizationObjectFromGpu2Cb || !cb.pfnWaitForSynchronizationObjectFromGpuCb ||
        !cb.pfnWaitForSynchronizationObjectFromCpuCb)
        return E_NOTIMPL;
    D3DDDICB_CREATECONTEXTVIRTUAL create{};
    create.NodeOrdinal = kUvdNode;
    create.EngineAffinity = 1;
    HRESULT hr = cb.pfnCreateContextVirtualCb(rt.hDevice, &create);
    if (FAILED(hr) || !create.hContext) {
        note("no context on the video decode node: 0x%08lx\n", (unsigned long)hr);
        return FAILED(hr) ? hr : E_FAIL;
    }
    d.uvdCtx = create.hContext;
    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 sync{};
    sync.Info.Type = D3DDDI_MONITORED_FENCE;
    sync.Info.MonitoredFence.EngineAffinity = 1;
    hr = cb.pfnCreateSynchronizationObject2Cb(rt.hDevice, &sync);
    if (FAILED(hr)) return hr;
    d.uvdSync = sync.hSyncObject;
    d.uvdSyncCpu = static_cast<volatile const UINT64 *>(sync.Info.MonitoredFence.FenceValueCPUVirtualAddress);
    return S_OK;
}

void node_close(Decoder &d) {
    auto &rt = d.owner->runtime();
    if (d.uvdCtx && rt.KTCallbacks.pfnDestroyContextCb) {
        D3DDDICB_DESTROYCONTEXT dc{};
        dc.hContext = d.uvdCtx;
        rt.KTCallbacks.pfnDestroyContextCb(rt.hDevice, &dc);
    }
    if (d.uvdSync && rt.KTCallbacks.pfnDestroySynchronizationObjectCb) {
        D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT ds{};
        ds.hSyncObject = d.uvdSync;
        rt.KTCallbacks.pfnDestroySynchronizationObjectCb(rt.hDevice, &ds);
    }
    d.uvdCtx = nullptr;
    d.uvdSync = 0;
}

// The job as a UVD IB in its control range (GPCOM DATA0/DATA1/CMD per command, ENGINE_CNTL for the kick, NO_OP pairs
// to 16 dwords), submitted on the video decode node; the node's monitored fence takes the next value after it.
HRESULT node_submit(Decoder &d, GpuBuffer &control, const LVP_UVD_JOB &job, UINT64 &value) {
    auto &rt = d.owner->runtime();
    uint32_t *ib = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(control.map) + kIb);
    UINT n = 0;
    for (UINT i = 0; i < job.CommandCount; i++) {
        const LVP_UVD_COMMAND &c = job.Command[i];
        if (c.Cmd == LVP_UVD_CMD_ENGINE_KICK) { ib[n++] = uvd_pkt0(kRegEngineCntl); ib[n++] = 1; continue; }
        const uint64_t a = job.Buffer[c.Buffer].Address + c.Offset;
        ib[n++] = uvd_pkt0(kRegData0); ib[n++] = uint32_t(a);
        ib[n++] = uvd_pkt0(kRegData1); ib[n++] = uint32_t(a >> 32);
        ib[n++] = uvd_pkt0(kRegCmd);   ib[n++] = c.Cmd << 1;
    }
    while (n & 15u) { ib[n++] = uvd_pkt0(kRegNop); ib[n++] = 0; }
    D3DDDICB_SUBMITCOMMAND sc{};
    sc.Commands = control.va + kIb;
    sc.CommandLength = n * 4;
    sc.BroadcastContextCount = 1;
    sc.BroadcastContext[0] = d.uvdCtx;
    HRESULT hr = rt.KTCallbacks.pfnSubmitCommandCb(rt.hDevice, &sc);
    if (FAILED(hr)) {
        note("video node submit failed 0x%08lx\n", (unsigned long)hr);
        return hr;
    }
    value = ++d.uvdValue;
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 sig{};
    sig.ObjectCount = 1;
    sig.ObjectHandleArray = &d.uvdSync;
    sig.BroadcastContextCount = 1;
    sig.BroadcastContextArray = &d.uvdCtx;
    sig.MonitoredFenceValueArray = &value;
    return rt.KTCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb(rt.hDevice, &sig);
}

HRESULT node_wait_cpu(Decoder &d, UINT64 value) {
    auto &rt = d.owner->runtime();
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w{};
    w.ObjectCount = 1;
    w.ObjectHandleArray = &d.uvdSync;
    w.FenceValueArray = &value;
    return rt.KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb(rt.hDevice, &w);
}

// The engine's queues wait for the decode on the GPU (the scheduler holds them): the copy submitted after this runs
// once UVD is done. Nothing waits on the CPU.
HRESULT node_order_engine(Decoder &d, UINT64 value) {
    auto &rt = d.owner->runtime();
    HANDLE contexts[16];
    const unsigned count = d.owner->engine_contexts(contexts, 16);
    HRESULT hr = S_OK;
    for (unsigned i = 0; i < count && SUCCEEDED(hr); i++) {
        D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU w{};
        w.hContext = contexts[i];
        w.ObjectCount = 1;
        w.ObjectHandleArray = &d.uvdSync;
        w.MonitoredFenceValueArray = &value;
        hr = rt.KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb(rt.hDevice, &w);
    }
    return count ? hr : E_FAIL;
}

HRESULT create_session(Decoder &d) {
    auto *msg = static_cast<ruvd_msg *>(d.control.map);
    std::memset(d.control.map, 0, kFeedback);
    // uvd_build_create_cmd before Polaris: a destroy of the handle, then the create
    msg->size = sizeof(*msg);
    msg->msg_type = RUVD_MSG_DESTROY;
    msg->stream_handle = d.handle;
    auto *create = reinterpret_cast<ruvd_msg *>(static_cast<uint8_t *>(d.control.map) + align(sizeof(ruvd_msg), 256));
    create->size = sizeof(*create);
    create->msg_type = RUVD_MSG_CREATE;
    create->stream_handle = d.handle;
    create->body.create.stream_type = RUVD_CODEC_H264;
    create->body.create.width_in_samples = d.width;
    create->body.create.height_in_samples = d.height;
    LVP_UVD_JOB job{};
    add_buffer(job, d.control.va, kControlBytes);
    add_cmd(job, RUVD_CMD_MSG_BUFFER, 0, 0);
    add_cmd(job, RUVD_CMD_MSG_BUFFER, 0, align(sizeof(ruvd_msg), 256));
    UINT64 v = 0;
    HRESULT hr = node_submit(d, d.control, job, v);
    if (SUCCEEDED(hr)) hr = node_wait_cpu(d, v);
    if (SUCCEEDED(hr)) d.created = true;
    return hr;
}

void destroy_session(Decoder &d) {
    if (!d.created) return;
    auto *msg = static_cast<ruvd_msg *>(d.control.map);
    std::memset(d.control.map, 0, kFeedback);
    msg->size = sizeof(*msg);
    msg->msg_type = RUVD_MSG_DESTROY;
    msg->stream_handle = d.handle;
    LVP_UVD_JOB job{};
    add_buffer(job, d.control.va, kControlBytes);
    add_cmd(job, RUVD_CMD_MSG_BUFFER, 0, 0);
    UINT64 v = 0;
    if (SUCCEEDED(node_submit(d, d.control, job, v))) node_wait_cpu(d, v);
    d.created = false;
}

// The application's DXVA buffer as bytes the CPU can read (picture parameters and matrices are small) through the
// engine's context.
bool read_buffer(DeviceOwner &owner, D3D10DDI_HRESOURCE h, UINT offset, UINT size, void *out, size_t outSize) {
    auto *r = static_cast<DdiResource *>(h.pDrvPrivate);
    if (!r || !r->object || !owner.context()) return false;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(owner.context()->Map(r->object, 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return false;
    std::memset(out, 0, outSize);
    std::memcpy(out, static_cast<const uint8_t *>(m.pData) + offset, size < outSize ? size : outSize);
    owner.context()->Unmap(r->object, 0);
    return true;
}

Target *target_for(Decoder &d, VkImage image, UINT slice) {
    auto key = std::make_pair(image, slice);
    auto it = d.targets.find(key);
    if (it != d.targets.end()) return it->second.get();
    auto t = std::make_unique<Target>();
    if (FAILED(make_buffer(d, VkDeviceSize(d.pitch) * d.alignedHeight * 3 / 2, getenv("PS4_UVD_SYSMEM") != nullptr, t->buffer))) {
        free_buffer(d, t->buffer);
        return nullptr;
    }
    Target *raw = t.get();
    d.targets.emplace(key, std::move(t));
    wait_paging(d);
    return raw;
}

// The decoded picture into the application's texture: two buffer-to-image copies on the engine's queue, the image
// returned to the layout the engine keeps it in.
HRESULT copy_out(Decoder &d, Slot &slot, Target &t, VkImage image, VkImageLayout layout, const VkImageCreateInfo &info,
                 UINT slice, uint64_t value) {
    VkCommandBuffer cmd = slot.cmd;
    d.vk.ResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    d.vk.BeginCommandBuffer(cmd, &bi);
    const bool planar = info.format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = layout;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {planar ? VkImageAspectFlags(VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT)
                                 : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, slice, 1};
    d.vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &b);
    VkBufferImageCopy r[2]{};
    r[0].bufferOffset = 0;
    r[0].bufferRowLength = d.pitch;
    r[0].bufferImageHeight = d.alignedHeight;
    r[0].imageSubresource = {planar ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, slice, 1};
    r[0].imageExtent = {info.extent.width < d.width ? info.extent.width : d.width,
                        info.extent.height < d.height ? info.extent.height : d.height, 1};
    r[1] = r[0];
    r[1].bufferOffset = VkDeviceSize(d.pitch) * d.alignedHeight;
    r[1].bufferRowLength = d.pitch / 2;        // in texels of the R8G8 plane
    r[1].bufferImageHeight = d.alignedHeight / 2;
    r[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    r[1].imageExtent = {r[0].imageExtent.width / 2, r[0].imageExtent.height / 2, 1};
    d.vk.CmdCopyBufferToImage(cmd, t.buffer.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, planar ? 2 : 1, r);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = layout;
    d.vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &b);
    d.vk.EndCommandBuffer(cmd);
    // Whatever the engine recorded for this image before goes to the queue first.
    d.owner->context()->Flush();
    d.interop->FlushRenderingCommands();
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (!value) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        d.interop->LockSubmissionQueue();
        VkResult vr = d.vk.QueueSubmit(d.queue, 1, &si, slot.fence);
        d.interop->ReleaseSubmissionQueue();
        if (vr != VK_SUCCESS) {
            note("copy submit failed %d\n", int(vr));
            return E_FAIL;
        }
        slot.pending = true;
        return S_OK;
    }
    VkTimelineSemaphoreSubmitInfo tl{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    tl.waitSemaphoreValueCount = 1;
    tl.pWaitSemaphoreValues = &value;
    tl.signalSemaphoreValueCount = 1;
    tl.pSignalSemaphoreValues = &value;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, &tl};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &d.decoded;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &d.copied;
    d.interop->LockSubmissionQueue();
    VkResult vr = d.vk.QueueSubmit(d.queue, 1, &si, slot.fence);
    d.interop->ReleaseSubmissionQueue();
    if (vr != VK_SUCCESS) {
        note("copy submit failed %d\n", int(vr));
        return E_FAIL;
    }
    slot.pending = true;
    t.lastCopy = value;
    return S_OK;
}

// The decode thread: one UVD job after another, in submission order; each signals `decoded` (also after a failure,
// so that the GPU never waits forever; the picture is then left as it was).
void decode_thread(Decoder *d) {
    for (;;) {
        Pending p;
        {
            std::unique_lock<std::mutex> l(d->lock);
            d->wake.wait(l, [&] { return d->stopping || !d->queue_.empty(); });
            if (d->queue_.empty()) return;
            p = d->queue_.front();
            d->queue_.pop_front();
        }
        if (p.waitCopied) {
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wi.semaphoreCount = 1;
            wi.pSemaphores = &d->copied;
            wi.pValues = &p.waitCopied;
            if (d->vk.WaitSemaphores(d->device, &wi, 2000000000ull) != VK_SUCCESS)
                note("frame %llu: the previous copy of its target did not retire in 2 s\n", (unsigned long long)p.value);
        }
        LARGE_INTEGER q0, q1, qf;
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0);
        HRESULT hr = run_job(*d, p.job, *p.control);
        QueryPerformanceCounter(&q1);
        if (p.value % 120 == 0 || FAILED(hr))
            note("frame %llu: %s, %u us (UVD %u us in the KMD)\n", (unsigned long long)p.value, SUCCEEDED(hr) ? "decoded" : "FAILED",
                 unsigned((q1.QuadPart - q0.QuadPart) * 1000000 / qf.QuadPart), p.job.Microseconds);
        VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        si.semaphore = d->decoded;
        si.value = p.value;
        d->vk.SignalSemaphore(d->device, &si);
    }
}

void stop_worker(Decoder &d) {
    if (!d.worker.joinable()) return;
    {
        std::lock_guard<std::mutex> l(d.lock);
        d.stopping = true;
    }
    d.wake.notify_all();
    d.worker.join();
    if (d.value && d.copied) {
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &d.copied;
        wi.pValues = &d.value;
        d.vk.WaitSemaphores(d.device, &wi, 2000000000ull);
    }
}

void free_decoder(Decoder *d) {
    if (!d) return;
    stop_worker(*d);
    if (d->device) {
        if (d->fencePending) d->vk.WaitForFences(d->device, 1, &d->fence, VK_TRUE, UINT64_MAX);
        for (auto &sl : d->slots) {
            if (sl.pending) d->vk.WaitForFences(d->device, 1, &sl.fence, VK_TRUE, 2000000000ull);
            free_buffer(*d, sl.control);
            free_buffer(*d, sl.bitstream);
            if (sl.fence) d->vk.DestroyFence(d->device, sl.fence, nullptr);
        }
        if (d->decoded) d->vk.DestroySemaphore(d->device, d->decoded, nullptr);
        if (d->copied) d->vk.DestroySemaphore(d->device, d->copied, nullptr);
        for (auto &t : d->targets) free_buffer(*d, t.second->buffer);
        free_buffer(*d, d->control);
        free_buffer(*d, d->dpb);
        free_buffer(*d, d->bitstream);
        if (d->fence) d->vk.DestroyFence(d->device, d->fence, nullptr);
        if (d->pool) d->vk.DestroyCommandPool(d->device, d->pool, nullptr);
    }
    if (d->interop) d->interop->Release();
    delete d;
}
}   // namespace

UINT profile_count() { return 1; }
void profile(UINT index, GUID *guid) { if (guid) *guid = index == 0 ? kH264Vld : GUID{}; }
BOOL format_supported(const GUID *guid, DXGI_FORMAT format) {
    return guid && *guid == kH264Vld && format == DXGI_FORMAT_NV12;
}
UINT config_count(const D3D11_1DDI_VIDEO_DECODER_DESC *desc) {
    return desc && desc->Guid == kH264Vld && desc->OutputFormat == DXGI_FORMAT_NV12 && desc->SampleWidth <= kMaxWidth &&
           desc->SampleHeight <= kMaxHeight ? 1 : 0;
}
void config(const D3D11_1DDI_VIDEO_DECODER_DESC *, UINT, D3D11_1DDI_VIDEO_DECODER_CONFIG *out) {
    if (!out) return;
    note("config asked\n");
    *out = D3D11_1DDI_VIDEO_DECODER_CONFIG{};
    out->guidConfigBitstreamEncryption = kNoEncrypt;
    out->guidConfigMBcontrolEncryption = kNoEncrypt;
    out->guidConfigResidDiffEncryption = kNoEncrypt;
    out->ConfigBitstreamRaw = 2;       // short slice format: UVD parses the slices itself
    out->ConfigResidDiffAccelerator = 1;
    out->ConfigMinRenderTargetBuffCount = 3;
}
UINT buffer_type_count(const D3D11_1DDI_VIDEO_DECODER_DESC *) { return 4; }
void buffer_info(const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index, D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *out) {
    if (!out) return;
    const UINT w = desc ? desc->SampleWidth : 1920, h = desc ? desc->SampleHeight : 1088;
    static const D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE types[4] = {
        D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
        D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL, D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM};
    const UINT sizes[4] = {4096, 4096, 65536, align(w * h, 4096) < 1u << 20 ? 1u << 20 : align(w * h, 4096)};
    *out = D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO{};
    if (index < 4) {
        out->Type = types[index];
        out->Size = sizes[index];
        out->Usage = 2;        // D3D10_DDI_USAGE_DYNAMIC: the application writes the buffers through a map
    }
    note("buffer info %u: type %u, %u bytes\n", index, unsigned(out->Type), out->Size);
}

SIZE_T object_size() { return sizeof(void *); }

HRESULT create_decoder(DeviceOwner &owner, const D3D11_1DDIARG_CREATEVIDEODECODER *args, void *storage) {
    note("CreateVideoDecoder %ux%u format %d raw %u\n", args ? args->Desc.SampleWidth : 0, args ? args->Desc.SampleHeight : 0,
         args ? int(args->Desc.OutputFormat) : -1, args ? args->Config.ConfigBitstreamRaw : 0);
    if (!args || !storage || !config_count(&args->Desc)) return E_INVALIDARG;
    auto *d = new (std::nothrow) Decoder;
    if (!d) return E_OUTOFMEMORY;
    *static_cast<Decoder **>(storage) = nullptr;
    d->owner = &owner;
    d->width = args->Desc.SampleWidth;
    d->height = args->Desc.SampleHeight;
    d->pitch = align(d->width, 256);
    d->alignedHeight = align(d->height, 16);
    d->handle = g_handleBase ^ ++g_handleCounter;
    HRESULT hr = load(*d);
    if (SUCCEEDED(hr)) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = d->family;
        hr = d->vk.CreateCommandPool(d->device, &pi, nullptr, &d->pool) == VK_SUCCESS ? S_OK : E_FAIL;
    }
    if (SUCCEEDED(hr)) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = d->pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        hr = d->vk.AllocateCommandBuffers(d->device, &ai, &d->cmd) == VK_SUCCESS ? S_OK : E_FAIL;
    }
    if (SUCCEEDED(hr)) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        hr = d->vk.CreateFence(d->device, &fi, nullptr, &d->fence) == VK_SUCCESS ? S_OK : E_FAIL;
    }
    // Level 5.1's reference count for this size (at most 16 + 1), as the kernel sizes its minimum DPB.
    if (SUCCEEDED(hr)) {
        const UINT mbs = (align(d->width, 16) / 16) * (align(d->height, 16) / 16);
        UINT refs = mbs ? 184320u / mbs : 17;
        refs = refs > 16 ? 17 : refs + 1;
        d->dpbSize = dpb_size(d->width, d->height, refs);
        // One allocation each for every message and every bitstream, the slots ranges of it: with a separate
        // allocation per slot the first decode stalled UVD (cause not found; the single allocations decode).
        hr = make_buffer(*d, kControlBytes * (kSlots + 1), true, d->control);
        if (SUCCEEDED(hr)) hr = make_buffer(*d, d->dpbSize, getenv("PS4_UVD_SYSMEM") != nullptr, d->dpb);
        if (SUCCEEDED(hr)) {
            const UINT wh = align(d->width * d->height, 4096);
            hr = make_buffer(*d, VkDeviceSize(wh < (2u << 20) ? (2u << 20) : wh) * kSlots, true, d->bitstream);
        }
        // the frames in flight: message, bitstream, copy command buffer and its fence each
        for (unsigned i = 0; i < kSlots && SUCCEEDED(hr); i++) {
            Slot &sl = d->slots[i];
            const UINT wh = align(d->width * d->height, 4096);
            const VkDeviceSize bsEach = wh < (2u << 20) ? (2u << 20) : wh;
            if (SUCCEEDED(hr)) {
                sl.control = d->control;
                sl.control.view = true;
                sl.control.map = static_cast<uint8_t *>(d->control.map) + kControlBytes * (i + 1);
                sl.control.va = d->control.va + kControlBytes * (i + 1);
                sl.control.size = kControlBytes;
                sl.bitstream = d->bitstream;
                sl.bitstream.view = true;
                sl.bitstream.map = static_cast<uint8_t *>(d->bitstream.map) + bsEach * i;
                sl.bitstream.va = d->bitstream.va + bsEach * i;
                sl.bitstream.size = bsEach;
            }
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = d->pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            if (SUCCEEDED(hr)) hr = d->vk.AllocateCommandBuffers(d->device, &ai, &sl.cmd) == VK_SUCCESS ? S_OK : E_FAIL;
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (SUCCEEDED(hr)) hr = d->vk.CreateFence(d->device, &fi, nullptr, &sl.fence) == VK_SUCCESS ? S_OK : E_FAIL;
        }
        for (VkSemaphore *sem : {&d->decoded, &d->copied}) {
            VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            ti.initialValue = 0;
            VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
            if (SUCCEEDED(hr)) hr = d->vk.CreateSemaphore(d->device, &ci, nullptr, sem) == VK_SUCCESS ? S_OK : E_FAIL;
        }
    }
    note("step: buffers %08lx control va 0x%llx dpb va 0x%llx\n", (unsigned long)hr, (unsigned long long)d->control.va,
         (unsigned long long)d->dpb.va);
    // VidMm gives a process its root page table when the process first runs work on the GPU; until then the KMD has
    // no root to run the UVD job under. One empty submission on the engine's queue, waited for, makes sure of it.
    if (SUCCEEDED(hr)) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        d->vk.BeginCommandBuffer(d->cmd, &bi);
        d->vk.EndCommandBuffer(d->cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &d->cmd;
        d->interop->LockSubmissionQueue();
        VkResult vr = d->vk.QueueSubmit(d->queue, 1, &si, d->fence);
        d->interop->ReleaseSubmissionQueue();
        if (vr == VK_SUCCESS) {
            d->vk.WaitForFences(d->device, 1, &d->fence, VK_TRUE, UINT64_MAX);
            d->vk.ResetFences(d->device, 1, &d->fence);
        }
    }
    if (SUCCEEDED(hr)) hr = node_open(*d);
    if (SUCCEEDED(hr)) hr = create_session(*d);
    note("decoder %ux%u: %s (DPB %u bytes, handle 0x%08x)\n", d->width, d->height, SUCCEEDED(hr) ? "ready" : "FAILED",
         d->dpbSize, d->handle);
    if (FAILED(hr)) {
        node_close(*d);
        free_decoder(d);
        return hr;
    }
    *static_cast<Decoder **>(storage) = d;
    return S_OK;
}

void destroy_decoder(DeviceOwner &, void *storage) {
    if (!storage) return;
    Decoder *d = *static_cast<Decoder **>(storage);
    if (!d) return;
    stop_worker(*d);
    destroy_session(*d);       // waits for its own job, which comes after every decode on the node
    node_close(*d);
    free_decoder(d);
    *static_cast<Decoder **>(storage) = nullptr;
}

HRESULT create_view(DeviceOwner &, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *args, void *storage) {
    if (!args || !storage) return E_INVALIDARG;
    auto *r = static_cast<DdiResource *>(args->hDrvResource.pDrvPrivate);
    if (!r || !r->object || args->DecodeProfile != kH264Vld || args->MipSlice != 0) return E_INVALIDARG;
    auto *v = new (std::nothrow) View;
    if (!v) return E_OUTOFMEMORY;
    v->texture = r->object;
    v->texture->AddRef();
    v->slice = args->FirstArraySlice;
    *static_cast<View **>(storage) = v;
    return S_OK;
}

void destroy_view(void *storage) {
    if (!storage) return;
    View *v = *static_cast<View **>(storage);
    if (!v) return;
    if (v->texture) v->texture->Release();
    delete v;
    *static_cast<View **>(storage) = nullptr;
}

HRESULT begin_frame(DeviceOwner &, void *decoder, void *view) {
    Decoder *d = decoder ? *static_cast<Decoder **>(decoder) : nullptr;
    View *v = view ? *static_cast<View **>(view) : nullptr;
    if (!d || !v) return E_INVALIDARG;
    d->view = v;
    d->havePic = d->haveQm = false;
    d->bsVa = 0;
    d->bsSize = 0;
    d->bsCopy.clear();
    return S_OK;
}

HRESULT submit(DeviceOwner &owner, void *decoder, UINT count, const Buffer *buffers) {
    Decoder *d = decoder ? *static_cast<Decoder **>(decoder) : nullptr;
    if (!d || !buffers) return E_INVALIDARG;
    for (UINT i = 0; i < count; i++) {
        const Buffer &b = buffers[i];
        switch (b.type) {
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS:
            d->havePic = read_buffer(owner, b.resource, b.offset, b.size, &d->pic, sizeof(d->pic));
            break;
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX:
            d->haveQm = read_buffer(owner, b.resource, b.offset, b.size, &d->qm, sizeof(d->qm));
            break;
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM:
            // Copied now: the decode runs after EndFrame returns, when the application is already writing the next
            // frame into the same buffer. Compressed bytes only (tens of KB a frame).
            d->bsSize = b.size;
            d->bsCopy.resize(b.size);
            if (!read_buffer(owner, b.resource, b.offset, b.size, d->bsCopy.data(), d->bsCopy.size())) return E_INVALIDARG;
            break;
        default:
            break;   // slice control: UVD finds the slices in the bitstream itself
        }
    }
    return S_OK;
}

HRESULT end_frame(DeviceOwner &owner, void *decoder) {
    Decoder *d = decoder ? *static_cast<Decoder **>(decoder) : nullptr;
    if (!d || !d->view || !d->havePic || !d->bsSize) return E_INVALIDARG;
    // the output texture's image
    IDXGIVkInteropSurfaceUvd *surface = nullptr;
    if (FAILED(d->view->texture->QueryInterface(__uuidof(IDXGIVkInteropSurfaceUvd), reinterpret_cast<void **>(&surface))) || !surface)
        return E_NOINTERFACE;
    VkImage image = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    HRESULT hr = surface->GetVulkanImageInfo(&image, &layout, &info);
    Target *t = SUCCEEDED(hr) ? target_for(*d, image, d->view->slice) : nullptr;
    if (!t) {
        surface->Release();
        return E_OUTOFMEMORY;
    }
    // this frame's slot: its previous frame has been decoded and copied out
    Slot &slot = d->slots[d->slotNext++ % kSlots];
    if (slot.pending) {
        d->vk.WaitForFences(d->device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
        d->vk.ResetFences(d->device, 1, &slot.fence);
        slot.pending = false;
    }
    // bitstream: zero padded to 128 bytes, as the firmware reads whole blocks
    UINT bsBytes = align(d->bsSize, 128);
    if (slot.bitstream.size < bsBytes) {
        note("frame %u: bitstream %u bytes is larger than a slot (%llu)\n", d->frames, bsBytes, (unsigned long long)slot.bitstream.size);
        surface->Release();
        return E_OUTOFMEMORY;
    }
    GpuBuffer &ctl = slot.control;
    GpuBuffer &bsb = slot.bitstream;
    std::memcpy(bsb.map, d->bsCopy.data(), d->bsSize);
    std::memset(static_cast<uint8_t *>(bsb.map) + d->bsSize, 0, bsBytes - d->bsSize);
    const VkDeviceAddress bsVa = bsb.va;
    // the message (uvd_build_decode_cmd + build_avc_msg)
    const DXVA_PicParams_H264 &p = d->pic;
    auto *msg = static_cast<ruvd_msg *>(ctl.map);
    std::memset(ctl.map, 0, kFence);
    msg->size = sizeof(*msg);
    msg->msg_type = RUVD_MSG_DECODE;
    msg->stream_handle = d->handle;
    msg->body.decode.stream_type = RUVD_CODEC_H264;
    msg->body.decode.decode_flags = 1;
    msg->body.decode.width_in_samples = d->width;
    msg->body.decode.height_in_samples = d->height;
    msg->body.decode.bsd_size = bsBytes;
    msg->body.decode.dpb_size = d->dpbSize;
    msg->body.decode.db_pitch = align(d->width, 16);
    msg->body.decode.extension_support = 1;
    msg->body.decode.dt_pitch = d->pitch;
    msg->body.decode.dt_luma_top_offset = 0;
    msg->body.decode.dt_chroma_top_offset = d->pitch * d->alignedHeight;
    ruvd_h264 &c = msg->body.decode.codec.h264;
    c.profile = RUVD_H264_PROFILE_HIGH;
    c.level = 51;
    c.sps_info_flags = (p.direct_8x8_inference_flag << 0) | (p.MbaffFrameFlag << 1) | (p.frame_mbs_only_flag << 2) |
                       (p.delta_pic_order_always_zero_flag << 3);
    c.pps_info_flags = (p.transform_8x8_mode_flag << 0) | (p.redundant_pic_cnt_present_flag << 1) |
                       (p.constrained_intra_pred_flag << 2) | (p.deblocking_filter_control_present_flag << 3) |
                       (p.weighted_bipred_idc << 4) | (p.weighted_pred_flag << 6) | (p.pic_order_present_flag << 7) |
                       (p.entropy_coding_mode_flag << 8);
    c.chroma_format = p.chroma_format_idc;
    c.bit_depth_luma_minus8 = p.bit_depth_luma_minus8;
    c.bit_depth_chroma_minus8 = p.bit_depth_chroma_minus8;
    c.log2_max_frame_num_minus4 = p.log2_max_frame_num_minus4;
    c.pic_order_cnt_type = p.pic_order_cnt_type;
    c.log2_max_pic_order_cnt_lsb_minus4 = p.log2_max_pic_order_cnt_lsb_minus4;
    c.num_ref_frames = p.num_ref_frames;
    c.pic_init_qp_minus26 = p.pic_init_qp_minus26;
    c.pic_init_qs_minus26 = p.pic_init_qs_minus26;
    c.chroma_qp_index_offset = p.chroma_qp_index_offset;
    c.second_chroma_qp_index_offset = p.second_chroma_qp_index_offset;
    c.num_slice_groups_minus1 = p.num_slice_groups_minus1;
    c.slice_group_map_type = p.slice_group_map_type;
    c.num_ref_idx_l0_active_minus1 = p.num_ref_idx_l0_active_minus1;
    c.num_ref_idx_l1_active_minus1 = p.num_ref_idx_l1_active_minus1;
    c.slice_group_change_rate_minus1 = p.slice_group_change_rate_minus1;
    if (d->haveQm) {
        std::memcpy(c.scaling_list_4x4, d->qm.bScalingLists4x4, sizeof(c.scaling_list_4x4));
        std::memcpy(c.scaling_list_8x8, d->qm.bScalingLists8x8, sizeof(c.scaling_list_8x8));
    } else {
        std::memset(c.scaling_list_4x4, 16, sizeof(c.scaling_list_4x4));
        std::memset(c.scaling_list_8x8, 16, sizeof(c.scaling_list_8x8));
    }
    c.frame_num = p.frame_num;
    for (int i = 0; i < 16; i++) {
        if (p.RefFrameList[i].bPicEntry == 0xFF) continue;
        c.frame_num_list[i] = p.FrameNumList[i];
        c.field_order_cnt_list[i][0] = p.FieldOrderCntList[i][0];
        c.field_order_cnt_list[i][1] = p.FieldOrderCntList[i][1];
    }
    c.curr_field_order_cnt_list[0] = p.CurrFieldOrderCnt[0];
    c.curr_field_order_cnt_list[1] = p.CurrFieldOrderCnt[1];
    c.decoded_pic_idx = p.frame_num;   // as r600's get_h264_msg
    uint32_t *feedback = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ctl.map) + kFeedback);
    feedback[0] = 2048;
    // the job: 0 control (message, feedback), 1 DPB, 2 bitstream, 3 target
    LVP_UVD_JOB job{};
    add_buffer(job, ctl.va, kControlBytes);
    add_buffer(job, d->dpb.va, d->dpbSize);
    add_buffer(job, bsVa, bsBytes);
    add_buffer(job, t->buffer.va, UINT(t->buffer.size));
    add_cmd(job, RUVD_CMD_MSG_BUFFER, 0, 0);
    add_cmd(job, RUVD_CMD_DPB_BUFFER, 1);
    add_cmd(job, RUVD_CMD_FEEDBACK_BUFFER, 0, kFeedback);
    add_cmd(job, RUVD_CMD_BITSTREAM_BUFFER, 2);
    add_cmd(job, RUVD_CMD_DECODING_TARGET_BUFFER, 3);
    add_cmd(job, LVP_UVD_CMD_ENGINE_KICK, 0);
    // The target's previous copy must have run before UVD overwrites it (rarely still pending: the application
    // cycles its surfaces).
    if (t->lastSlot >= 0) {
        Slot &prev = d->slots[t->lastSlot];
        if (prev.pending && prev.uses == t->lastSlotUse) {
            d->vk.WaitForFences(d->device, 1, &prev.fence, VK_TRUE, UINT64_MAX);
            d->vk.ResetFences(d->device, 1, &prev.fence);
            prev.pending = false;
        }
    }
    // The decode on the video decode node, the engine's queues held by the scheduler until it is done, then the copy.
    UINT64 v = 0;
    hr = node_submit(*d, ctl, job, v);
    if (SUCCEEDED(hr)) hr = node_order_engine(*d, v);
    if (SUCCEEDED(hr)) hr = copy_out(*d, slot, *t, image, layout, info, d->view->slice, 0);
    slot.uses++;
    t->lastSlot = int((d->slotNext - 1) % kSlots);
    t->lastSlotUse = slot.uses;
    if (d->frames++ < 3 || FAILED(hr))
        note("frame %u: %ux%u frame_num %u, bitstream %u bytes, %s, image format %d\n", d->frames, d->width, d->height,
             unsigned(p.frame_num), d->bsSize, SUCCEEDED(hr) ? "queued" : "copy submit FAILED", int(info.format));
    surface->Release();
    (void)owner;
    return hr;
}
}   // namespace bc250::umd::uvd
