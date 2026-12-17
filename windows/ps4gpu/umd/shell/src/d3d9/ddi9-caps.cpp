// SPDX-License-Identifier: MIT
// GetCaps of the D3D9 DDI. The answers describe what the engine (DXVK's D3D9 device on RADV, GFX7) does: the
// D3DCAPS9 values follow DXVK's D3D9Adapter::GetDeviceCaps at shader model 3, the format operations follow its
// format table (d3d9_format.cpp). They are fixed answers: GetCaps comes before any device, and the adapter is
// always the PS4's Liverpool.
#include "device9.h"
#include <cstring>
#include <cstdlib>
#include <algorithm>

// The DDI's windowed-rendering bit of D3DCAPS9::Caps2 (ddraw.h's DDCAPS2_CANRENDERWINDOWED); not in d3d9caps.h.
#ifndef D3DDEVCAPS_FLOATTLVERTEX
#define D3DDEVCAPS_FLOATTLVERTEX 0x00000001L
#endif
// Legacy bits (d3dcaps.h, not in d3d9caps.h) the runtime expects of a hardware driver; the VirtualBox WDDM driver
// sets the same ones ("obsolete but must be set by the driver").
#ifndef D3DPMISCCAPS_FOGINFVF
#define D3DPMISCCAPS_FOGINFVF 0x00002000L
#endif
#ifndef D3DPRASTERCAPS_SUBPIXEL
#define D3DPRASTERCAPS_SUBPIXEL 0x00000020L
#endif
#ifndef D3DPRASTERCAPS_STIPPLE
#define D3DPRASTERCAPS_STIPPLE 0x00000200L
#endif
#ifndef D3DPRASTERCAPS_ZBIAS
#define D3DPRASTERCAPS_ZBIAS 0x00004000L
#endif
#ifndef D3DPTEXTURECAPS_TRANSPARENCY
#define D3DPTEXTURECAPS_TRANSPARENCY 0x00000008L
#endif
#ifndef D3DCAPS2_CANRENDERWINDOWED
#define D3DCAPS2_CANRENDERWINDOWED 0x00080000L
#endif

namespace bc250::umd::d3d9 {
namespace {

constexpr D3DDDIFORMAT fourcc(char a, char b, char c, char d) {
    return D3DDDIFORMAT(UINT(UINT8(a)) | (UINT(UINT8(b)) << 8) | (UINT(UINT8(c)) << 16) | (UINT(UINT8(d)) << 24));
}

constexpr UINT kTex = FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_VOLUMETEXTURE | FORMATOP_OFFSCREENPLAIN;
constexpr UINT kRt = FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_SAME_FORMAT_RENDERTARGET;
constexpr UINT kDepth = FORMATOP_ZSTENCIL | FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH;
constexpr UINT kDisplay = FORMATOP_DISPLAYMODE | FORMATOP_3DACCELERATION;
constexpr UINT kMips = FORMATOP_AUTOGENMIPMAP;

const FORMATOP kFormats[] = {
    // display and back buffer formats
    {D3DDDIFMT_X8R8G8B8, kDisplay | kTex | kRt | kMips | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET |
        FORMATOP_SRGBREAD | FORMATOP_SRGBWRITE | FORMATOP_MEMBEROFGROUP_ARGB | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_A8R8G8B8, kTex | kRt | kMips | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET | FORMATOP_SRGBREAD |
        FORMATOP_SRGBWRITE | FORMATOP_MEMBEROFGROUP_ARGB | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_R5G6B5, kDisplay | kTex | kRt | kMips | FORMATOP_MEMBEROFGROUP_ARGB, 0, 0, 0},
    {D3DDDIFMT_X1R5G5B5, kTex | kRt | kMips | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET |
        FORMATOP_MEMBEROFGROUP_ARGB, 0, 0, 0},
    {D3DDDIFMT_A1R5G5B5, kTex | kRt | kMips | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET | FORMATOP_MEMBEROFGROUP_ARGB, 0, 0, 0},
    {D3DDDIFMT_A2R10G10B10, kTex | kRt | kMips | FORMATOP_MEMBEROFGROUP_ARGB, 0, 0, 0},
    {D3DDDIFMT_A4R4G4B4, kTex | kRt | kMips, 0, 0, 0},
    {D3DDDIFMT_X4R4G4B4, kTex | kRt | kMips, 0, 0, 0},
    {D3DDDIFMT_A8B8G8R8, kTex | kRt | kMips | FORMATOP_SRGBREAD | FORMATOP_SRGBWRITE, 0, 0, 0},
    {D3DDDIFMT_X8B8G8R8, kTex | kRt | kMips | FORMATOP_SRGBREAD | FORMATOP_SRGBWRITE, 0, 0, 0},
    {D3DDDIFMT_A2B10G10R10, kTex | kRt | kMips, 0, 0, 0},
    {D3DDDIFMT_G16R16, kTex | kRt | kMips, 0, 0, 0},
    {D3DDDIFMT_A16B16G16R16, kTex | kRt | kMips, 0, 0, 0},
    {D3DDDIFMT_R16F, kTex | kRt | kMips | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_G16R16F, kTex | kRt | kMips | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_A16B16G16R16F, kTex | kRt | kMips | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_R32F, kTex | kRt | kMips | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_G32R32F, kTex | kRt | kMips | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_A32B32G32R32F, kTex | kRt | kMips | FORMATOP_VERTEXTEXTURE, 0, 0, 0},
    {D3DDDIFMT_R3G3B2, kTex, 0, 0, 0},
    {D3DDDIFMT_A8, kTex | kRt, 0, 0, 0},
    {D3DDDIFMT_L8, kTex | kRt, 0, 0, 0},
    {D3DDDIFMT_A8L8, kTex | kRt, 0, 0, 0},
    {D3DDDIFMT_A4L4, kTex, 0, 0, 0},
    {D3DDDIFMT_L16, kTex | kRt, 0, 0, 0},
    {D3DDDIFMT_V8U8, kTex | FORMATOP_BUMPMAP, 0, 0, 0},
    {D3DDDIFMT_L6V5U5, kTex | FORMATOP_BUMPMAP, 0, 0, 0},
    {D3DDDIFMT_X8L8V8U8, kTex | FORMATOP_BUMPMAP, 0, 0, 0},
    {D3DDDIFMT_Q8W8V8U8, kTex | FORMATOP_BUMPMAP, 0, 0, 0},
    {D3DDDIFMT_V16U16, kTex | FORMATOP_BUMPMAP, 0, 0, 0},
    {D3DDDIFMT_Q16W16V16U16, kTex | FORMATOP_BUMPMAP, 0, 0, 0},
    {D3DDDIFMT_A2W10V10U10, kTex | FORMATOP_BUMPMAP, 0, 0, 0},
    {D3DDDIFMT_DXT1, kTex, 0, 0, 0},
    {D3DDDIFMT_DXT2, kTex, 0, 0, 0},
    {D3DDDIFMT_DXT3, kTex, 0, 0, 0},
    {D3DDDIFMT_DXT4, kTex, 0, 0, 0},
    {D3DDDIFMT_DXT5, kTex, 0, 0, 0},
    {fourcc('A', 'T', 'I', '1'), kTex, 0, 0, 0},
    {fourcc('A', 'T', 'I', '2'), kTex, 0, 0, 0},
    {D3DDDIFMT_YUY2, FORMATOP_TEXTURE | FORMATOP_OFFSCREENPLAIN, 0, 0, 0},
    {D3DDDIFMT_UYVY, FORMATOP_TEXTURE | FORMATOP_OFFSCREENPLAIN, 0, 0, 0},
    // depth
    {D3DDDIFMT_D16, kDepth, 0, 0, 0},
    {D3DDDIFMT_D16_LOCKABLE, kDepth, 0, 0, 0},
    {D3DDDIFMT_D24S8, kDepth, 0, 0, 0},
    {D3DDDIFMT_D24X8, kDepth, 0, 0, 0},
    {D3DDDIFMT_D24X4S4, kDepth, 0, 0, 0},
    {D3DDDIFMT_D24FS8, kDepth, 0, 0, 0},
    {D3DDDIFMT_D32, kDepth, 0, 0, 0},
    {D3DDDIFMT_D32F_LOCKABLE, kDepth, 0, 0, 0},
    {D3DDDIFMT_D15S1, kDepth, 0, 0, 0},
    {D3DDDIFMT_S8_LOCKABLE, kDepth, 0, 0, 0},
    // vendor formats DXVK implements: sampleable depth, null render target, depth resolve
    {fourcc('I', 'N', 'T', 'Z'), kDepth | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE, 0, 0, 0},
    {fourcc('D', 'F', '2', '4'), kDepth | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE, 0, 0, 0},
    {fourcc('D', 'F', '1', '6'), kDepth | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE, 0, 0, 0},
    {fourcc('N', 'U', 'L', 'L'), kRt, 0, 0, 0},
};

const D3DDDIQUERYTYPE kQueries[] = {
    D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION, D3DDDIQUERYTYPE_TIMESTAMP,
    D3DDDIQUERYTYPE_TIMESTAMPDISJOINT, D3DDDIQUERYTYPE_TIMESTAMPFREQ, D3DDDIQUERYTYPE_VCACHE,
};

void d3d9_caps(D3DCAPS9 &c) {
    c = {};
    c.DeviceType = D3DDEVTYPE_HAL;
    c.Caps = D3DCAPS_READ_SCANLINE;
    // CANRENDERWINDOWED is the DDI's own bit (the API never shows it): without it the runtime offers no windowed
    // HAL device, and CheckDeviceType answered D3DERR_NOTAVAILABLE
    c.Caps2 = D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_CANRENDERWINDOWED |
              D3DCAPS2_CANSHARERESOURCE;
    c.Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_LINEAR_TO_SRGB_PRESENTATION |
              D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
    c.PresentationIntervals = D3DPRESENT_INTERVAL_DEFAULT | D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_TWO |
                              D3DPRESENT_INTERVAL_THREE | D3DPRESENT_INTERVAL_FOUR | D3DPRESENT_INTERVAL_IMMEDIATE;
    c.CursorCaps = D3DCURSORCAPS_COLOR;
    c.DevCaps = D3DDEVCAPS_FLOATTLVERTEX | D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                D3DDEVCAPS_TLVERTEXVIDEOMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX |
                D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_TEXTURENONLOCALVIDMEM | D3DDEVCAPS_DRAWPRIMITIVES2 |
                D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_CANBLTSYSTONONLOCAL |
                D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
    c.PrimitiveMiscCaps = D3DPMISCCAPS_FOGINFVF | D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
        D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_CLIPPLANESCALEDPOINTS | D3DPMISCCAPS_CLIPTLVERTS |
        D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_INDEPENDENTWRITEMASKS |
        D3DPMISCCAPS_PERSTAGECONSTANT | D3DPMISCCAPS_FOGANDSPECULARALPHA | D3DPMISCCAPS_SEPARATEALPHABLEND |
        D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING |
        D3DPMISCCAPS_FOGVERTEXCLAMPED | D3DPMISCCAPS_POSTBLENDSRGBCONVERT;
    c.RasterCaps = D3DPRASTERCAPS_SUBPIXEL | D3DPRASTERCAPS_STIPPLE | D3DPRASTERCAPS_ZBIAS | D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE |
        D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_FOGRANGE | D3DPRASTERCAPS_ANISOTROPY | D3DPRASTERCAPS_WFOG |
        D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_COLORPERSPECTIVE | D3DPRASTERCAPS_SCISSORTEST |
        D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS | D3DPRASTERCAPS_MULTISAMPLE_TOGGLE;
    c.ZCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL | D3DPCMPCAPS_LESSEQUAL |
                 D3DPCMPCAPS_GREATER | D3DPCMPCAPS_NOTEQUAL | D3DPCMPCAPS_GREATEREQUAL | D3DPCMPCAPS_ALWAYS;
    c.SrcBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR |
        D3DPBLENDCAPS_SRCALPHA | D3DPBLENDCAPS_INVSRCALPHA | D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA |
        D3DPBLENDCAPS_DESTCOLOR | D3DPBLENDCAPS_INVDESTCOLOR | D3DPBLENDCAPS_SRCALPHASAT |
        D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA | D3DPBLENDCAPS_BLENDFACTOR |
        D3DPBLENDCAPS_SRCCOLOR2 | D3DPBLENDCAPS_INVSRCCOLOR2;
    c.DestBlendCaps = c.SrcBlendCaps;
    c.AlphaCmpCaps = c.ZCmpCaps;
    c.ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
                  D3DPSHADECAPS_FOGGOURAUD;
    c.TextureCaps = D3DPTEXTURECAPS_TRANSPARENCY | D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE |
        D3DPTEXTURECAPS_ALPHAPALETTE | D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_VOLUMEMAP |
        D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP | D3DPTEXTURECAPS_MIPCUBEMAP;
    c.TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MINFANISOTROPIC |
        D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR |
        D3DPTFILTERCAPS_MAGFANISOTROPIC;
    c.CubeTextureFilterCaps = c.TextureFilterCaps;
    c.VolumeTextureFilterCaps = c.TextureFilterCaps;
    c.TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
        D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV | D3DPTADDRESSCAPS_MIRRORONCE;
    c.VolumeTextureAddressCaps = c.TextureAddressCaps;
    c.LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP |
                 D3DLINECAPS_FOG | D3DLINECAPS_ANTIALIAS;
    c.MaxTextureWidth = 16384;
    c.MaxTextureHeight = 16384;
    c.MaxVolumeExtent = 8192;
    c.MaxTextureRepeat = 8192;
    c.MaxTextureAspectRatio = 8192;
    c.MaxAnisotropy = 16;
    c.MaxVertexW = 1e10f;
    c.GuardBandLeft = -32768.0f; c.GuardBandTop = -32768.0f;
    c.GuardBandRight = 32768.0f; c.GuardBandBottom = 32768.0f;
    c.StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE | D3DSTENCILCAPS_INCRSAT |
        D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT | D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR |
        D3DSTENCILCAPS_TWOSIDED;
    c.FVFCaps = (8 & D3DFVFCAPS_TEXCOORDCOUNTMASK) | D3DFVFCAPS_PSIZE;
    c.TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 | D3DTEXOPCAPS_MODULATE |
        D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X | D3DTEXOPCAPS_ADD | D3DTEXOPCAPS_ADDSIGNED |
        D3DTEXOPCAPS_ADDSIGNED2X | D3DTEXOPCAPS_SUBTRACT | D3DTEXOPCAPS_ADDSMOOTH | D3DTEXOPCAPS_BLENDDIFFUSEALPHA |
        D3DTEXOPCAPS_BLENDTEXTUREALPHA | D3DTEXOPCAPS_BLENDFACTORALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHAPM |
        D3DTEXOPCAPS_BLENDCURRENTALPHA | D3DTEXOPCAPS_PREMODULATE | D3DTEXOPCAPS_MODULATEALPHA_ADDCOLOR |
        D3DTEXOPCAPS_MODULATECOLOR_ADDALPHA | D3DTEXOPCAPS_MODULATEINVALPHA_ADDCOLOR |
        D3DTEXOPCAPS_MODULATEINVCOLOR_ADDALPHA | D3DTEXOPCAPS_BUMPENVMAP | D3DTEXOPCAPS_BUMPENVMAPLUMINANCE |
        D3DTEXOPCAPS_DOTPRODUCT3 | D3DTEXOPCAPS_MULTIPLYADD | D3DTEXOPCAPS_LERP;
    c.MaxTextureBlendStages = 8;
    c.MaxSimultaneousTextures = 8;
    c.VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS |
        D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER | D3DVTXPCAPS_TWEENING | D3DVTXPCAPS_TEXGEN_SPHEREMAP;
    c.MaxActiveLights = 8;
    c.MaxUserClipPlanes = 6;
    c.MaxVertexBlendMatrices = 4;
    c.MaxVertexBlendMatrixIndex = 0;
    c.MaxPointSize = 8192.0f;
    c.MaxPrimitiveCount = 0x00555555;
    c.MaxVertexIndex = 0x00ffffff;
    c.MaxStreams = 16;
    c.MaxStreamStride = 508;
    c.VertexShaderVersion = D3DVS_VERSION(3, 0);
    c.MaxVertexShaderConst = 256;
    c.PixelShaderVersion = D3DPS_VERSION(3, 0);
    c.PixelShader1xMaxValue = 3.402823466e+38f;
    c.DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES |
                 D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
    c.NumberOfAdaptersInGroup = 1;
    c.DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N |
                  D3DDTCAPS_USHORT4N | D3DDTCAPS_UDEC3 | D3DDTCAPS_DEC3N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c.NumSimultaneousRTs = 4;
    c.StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                              D3DPTFILTERCAPS_MAGFLINEAR;
    c.VS20Caps.Caps = D3DVS20CAPS_PREDICATION;
    c.VS20Caps.DynamicFlowControlDepth = D3DVS20_MAX_DYNAMICFLOWCONTROLDEPTH;
    c.VS20Caps.NumTemps = D3DVS20_MAX_NUMTEMPS;
    c.VS20Caps.StaticFlowControlDepth = D3DVS20_MAX_STATICFLOWCONTROLDEPTH;
    c.PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS | D3DPS20CAPS_PREDICATION |
                      D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
    c.PS20Caps.DynamicFlowControlDepth = D3DPS20_MAX_DYNAMICFLOWCONTROLDEPTH;
    c.PS20Caps.NumTemps = D3DPS20_MAX_NUMTEMPS;
    c.PS20Caps.StaticFlowControlDepth = D3DPS20_MAX_STATICFLOWCONTROLDEPTH;
    c.PS20Caps.NumInstructionSlots = D3DPS20_MAX_NUMINSTRUCTIONSLOTS;
    c.VertexTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                                D3DPTFILTERCAPS_MAGFLINEAR;
    c.MaxVShaderInstructionsExecuted = 4294967295u;
    c.MaxPShaderInstructionsExecuted = 4294967295u;
    c.MaxVertexShader30InstructionSlots = 32768;
    c.MaxPixelShader30InstructionSlots = 32768;
}

// D3DHAL_D3DEXTENDEDCAPS (d3dhal.h), which this translation unit does not include beside d3d9.h.
struct ExtendedCaps7 {
    DWORD dwSize;
    DWORD dwMinTextureWidth, dwMaxTextureWidth, dwMinTextureHeight, dwMaxTextureHeight;
    DWORD dwMinStippleWidth, dwMaxStippleWidth, dwMinStippleHeight, dwMaxStippleHeight;
    DWORD dwMaxTextureRepeat, dwMaxTextureAspectRatio, dwMaxAnisotropy;
    float dvGuardBandLeft, dvGuardBandTop, dvGuardBandRight, dvGuardBandBottom, dvExtentsAdjust;
    DWORD dwStencilCaps, dwFVFCaps, dwTextureOpCaps;
    WORD wMaxTextureBlendStages, wMaxSimultaneousTextures;
    DWORD dwMaxActiveLights;
    float dvMaxVertexW;
    WORD wMaxUserClipPlanes, wMaxVertexBlendMatrices;
    DWORD dwVertexProcessingCaps;
    DWORD dwReserved1, dwReserved2, dwReserved3, dwReserved4;
};

// PS4_D3D9_CAPSTEST (diagnosis of the runtime's HAL decision): bit 0 a minimal format list, bit 1 no queries
// but EVENT and OCCLUSION.
UINT caps_test() {
    char v[16];
    return GetEnvironmentVariableA("PS4_D3D9_CAPSTEST", v, sizeof(v)) ? UINT(strtoul(v, nullptr, 0)) : 0u;
}
const FORMATOP kMinimal[] = {
    {D3DDDIFMT_X8R8G8B8, kDisplay | kTex | kRt | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET, 0, 0, 0},
    {D3DDDIFMT_A8R8G8B8, kTex | kRt | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET, 0, 0, 0},
    {D3DDDIFMT_R5G6B5, kTex | kRt, 0, 0, 0},
    {D3DDDIFMT_D24S8, kDepth, 0, 0, 0},
    {D3DDDIFMT_D16, kDepth, 0, 0, 0},
    {D3DDDIFMT_DXT1, kTex, 0, 0, 0},
    {D3DDDIFMT_A8, kTex, 0, 0, 0},
};
const D3DDDIQUERYTYPE kQueriesMin[] = {D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION};

template <typename T> HRESULT put(const D3DDDIARG_GETCAPS &args, const T &value) {
    if (!args.pData || args.DataSize < sizeof(T)) return E_INVALIDARG;
    std::memcpy(args.pData, &value, sizeof(T));
    return S_OK;
}

} // namespace

HRESULT get_caps(const D3DDDIARG_GETCAPS &args) {
    switch (args.Type) {
    case D3DDDICAPS_DDRAW: {
        DDRAW_CAPS caps{};
        caps.Caps = DDRAW_CAPS_BLTDEPTHFILL;
        caps.Caps2 = DDRAW_CAPS2_FLIPINTERVAL | DDRAW_CAPS2_FLIPNOVSYNC | DDRAW_CAPS2_DYNAMICTEXTURES;
        return put(args, caps);
    }
    case D3DDDICAPS_DDRAW_MODE_SPECIFIC: {
        DDRAW_MODE_SPECIFIC_CAPS caps{};
        caps.Head = args.pInfo ? *static_cast<const UINT *>(args.pInfo) : 0;
        caps.Caps = MODE_CAPS_READSCANLINE;
        return put(args, caps);
    }
    case D3DDDICAPS_GETFORMATCOUNT:
        if (caps_test() & 1) return put(args, UINT(sizeof(kMinimal) / sizeof(kMinimal[0])));
        return put(args, UINT(sizeof(kFormats) / sizeof(kFormats[0])));
    case D3DDDICAPS_GETFORMATDATA: {
        if (caps_test() & 1) {
            if (!args.pData) return E_INVALIDARG;
            std::memcpy(args.pData, kMinimal, std::min<size_t>(args.DataSize, sizeof(kMinimal)));
            return S_OK;
        }
        if (!args.pData || args.DataSize < sizeof(kFormats)) {
            if (!args.pData) return E_INVALIDARG;
            std::memcpy(args.pData, kFormats, args.DataSize / sizeof(FORMATOP) * sizeof(FORMATOP));
            return S_OK;
        }
        std::memcpy(args.pData, kFormats, sizeof(kFormats));
        return S_OK;
    }
    case D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS: {
        if (!args.pData || args.DataSize < sizeof(DDIMULTISAMPLEQUALITYLEVELSDATA)) return E_INVALIDARG;
        auto *q = static_cast<DDIMULTISAMPLEQUALITYLEVELSDATA *>(args.pData);
        q->QualityLevels = q->MsType == D3DDDIMULTISAMPLE_NONE ? 1 : 0;
        return S_OK;
    }
    case D3DDDICAPS_GETD3DQUERYCOUNT:
        if (caps_test() & 2) return put(args, UINT(2));
        return put(args, UINT(sizeof(kQueries) / sizeof(kQueries[0])));
    case D3DDDICAPS_GETD3DQUERYDATA:
        if (caps_test() & 2) return put(args, kQueriesMin);
        return put(args, kQueries);
    case D3DDDICAPS_GETD3D9CAPS: {
        D3DCAPS9 caps;
        d3d9_caps(caps);
        return put(args, caps);
    }
    case D3DDDICAPS_GETD3D7CAPS: {
        ExtendedCaps7 caps{};
        caps.dwSize = sizeof(caps);
        caps.dwMinTextureWidth = 1; caps.dwMaxTextureWidth = 16384;
        caps.dwMinTextureHeight = 1; caps.dwMaxTextureHeight = 16384;
        caps.dwMaxTextureRepeat = 8192; caps.dwMaxTextureAspectRatio = 8192; caps.dwMaxAnisotropy = 16;
        caps.dvGuardBandLeft = -32768.0f; caps.dvGuardBandTop = -32768.0f;
        caps.dvGuardBandRight = 32768.0f; caps.dvGuardBandBottom = 32768.0f;
        D3DCAPS9 c9; d3d9_caps(c9);
        caps.dwStencilCaps = c9.StencilCaps; caps.dwFVFCaps = c9.FVFCaps; caps.dwTextureOpCaps = c9.TextureOpCaps;
        caps.wMaxTextureBlendStages = 8; caps.wMaxSimultaneousTextures = 8;
        caps.dwMaxActiveLights = 8; caps.dvMaxVertexW = 1e10f;
        caps.wMaxUserClipPlanes = 6; caps.wMaxVertexBlendMatrices = 4;
        caps.dwVertexProcessingCaps = c9.VertexProcessingCaps;
        if (!args.pData) return E_INVALIDARG;
        std::memset(args.pData, 0, args.DataSize);
        std::memcpy(args.pData, &caps, args.DataSize < sizeof(caps) ? args.DataSize : sizeof(caps));
        return S_OK;
    }
    case D3DDDICAPS_GETD3D3CAPS:
        // D3DHAL_GLOBALDRIVERDATA: size fields only; a D3D9 runtime reads the D3D9 caps
        if (!args.pData || args.DataSize < 8) return E_INVALIDARG;
        std::memset(args.pData, 0, args.DataSize);
        static_cast<DWORD *>(args.pData)[0] = args.DataSize;
        return S_OK;
    case D3DDDICAPS_GETDECODEGUIDCOUNT:
    case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDCOUNT:
    case D3DDDICAPS_GETEXTENSIONGUIDCOUNT:
        return put(args, UINT(0));
    default:
        // everything else (video, overlay, protection, multiplane, markers, the D3D5/6/8 caps): none
        if (args.pData && args.DataSize) std::memset(args.pData, 0, args.DataSize);
        return S_OK;
    }
}

} // namespace bc250::umd::d3d9
