// SPDX-License-Identifier: MIT
// PS4 (Liverpool): the hardware H.264 decoder behind the D3D11.1 video DDI of the shell. The decode itself is the UVD
// block, driven by the KMD's job escape (liverpool_uvd_job.h, LVP_UVD_JOB_PROCESS_VM: the job runs in this process's
// GPU address space, every address is a GPU VA of this process). The DXVA picture parameters become the UVD message
// as Mesa builds it (ac_uvd_dec.c / r600 radeon_uvd.c), the bitstream is read where the application wrote it when the
// engine gives its GPU address, the decoded NV12 picture is copied into the application's texture by the GPU.
#pragma once
#include <windows.h>
#include <d3d10umddi.h>

namespace bc250::umd { class DeviceOwner; }

namespace bc250::umd::uvd {
// Capability answers (no device needed).
UINT profile_count();
void profile(UINT index, GUID *guid);
BOOL format_supported(const GUID *guid, DXGI_FORMAT format);
UINT config_count(const D3D11_1DDI_VIDEO_DECODER_DESC *desc);
void config(const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index, D3D11_1DDI_VIDEO_DECODER_CONFIG *out);
UINT buffer_type_count(const D3D11_1DDI_VIDEO_DECODER_DESC *desc);
void buffer_info(const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index, D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *out);

// Objects. Each create writes a pointer into the runtime's storage (decoder_size / view_size = sizeof(void *)).
SIZE_T object_size();
HRESULT create_decoder(DeviceOwner &owner, const D3D11_1DDIARG_CREATEVIDEODECODER *args, void *storage);
void destroy_decoder(DeviceOwner &owner, void *storage);
HRESULT create_view(DeviceOwner &owner, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *args, void *storage);
void destroy_view(void *storage);
HRESULT begin_frame(DeviceOwner &owner, void *decoder, void *view);
struct Buffer { D3D10DDI_HRESOURCE resource; UINT type, offset, size; };
HRESULT submit(DeviceOwner &owner, void *decoder, UINT count, const Buffer *buffers);
HRESULT end_frame(DeviceOwner &owner, void *decoder);
}
