/* ps4gpuumd.dll: the user-mode display driver name a full WDDM adapter must have.
 *
 * dxgkrnl refuses to add a full (render-capable) adapter whose software key has no UserModeDriverName: the start
 * fails right after the DRIVERCAPS query with STATUS_OBJECT_NAME_NOT_FOUND, StartAdapter_AddAdapterFailed (event 549
 * in Microsoft-Windows-DxgKrnl-Admin, seen on the PS4). Until Mesa's WDDM user-mode driver is ready, this DLL is that
 * name: the Direct3D runtimes find their three entry points and each answers E_NOTIMPL, so nothing renders on the
 * PS4 GPU from user mode and the desktop is composed by Windows' software renderer.
 *
 * No header, no import, no CRT: the arguments are never touched, so their types do not matter here.
 */
typedef long HRESULT;
typedef int BOOL;
#define E_NOTIMPL ((HRESULT)0x80004001L)

__declspec(dllexport) HRESULT __stdcall OpenAdapter(void* OpenData) { (void)OpenData; return E_NOTIMPL; }
__declspec(dllexport) HRESULT __stdcall OpenAdapter10(void* OpenData) { (void)OpenData; return E_NOTIMPL; }
__declspec(dllexport) HRESULT __stdcall OpenAdapter10_2(void* OpenData) { (void)OpenData; return E_NOTIMPL; }

BOOL __stdcall DllEntry(void* Instance, unsigned long Reason, void* Reserved)
{
    (void)Instance; (void)Reason; (void)Reserved;
    return 1;
}
