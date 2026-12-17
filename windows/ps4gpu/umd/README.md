# RADV (Vulkan UMD) for the PS4 GPU, cross-built on Linux

`vulkan_radeon.dll` is Mesa RADV with upstream amdgpu-wddm's WDDM2 winsys. It is adapted to
Liverpool (1002:9923, GCN2/GFX7, FAMILY_KV, 2 SE / 18 CU / 4 RB) and cross-built for Windows x64
with clang-cl and lld-link. It uses ACO only, without LLVM.

## Build

```
./build-radv.sh          # incremental
./build-radv.sh clean    # delete ~/dev/mesa-wddm/build and rebuild from scratch (about 3 minutes)
```

The script needs these inputs. All paths can be overridden with environment variables. The
script installs nothing.

| var | default | what |
|---|---|---|
| MESA | ~/dev/mesa-wddm/mesa | D-Ogi/mesa-amdgpu-wddm, branch `amdgpu-wddm/radv-wddm2`, commit `3def864`. The script never modifies it |
| VENV | ~/dev/mesa-wddm/venv | meson 1.x, mako, MarkupSafe, PyYAML, packaging |
| XWIN | ~/dev/xwin | `xwin splat` output: `crt/` (MSVC CRT/STL) and `sdk/` (ucrt, um, shared) |
| WDK | ~/dev/wdk | WDK NuGet 10.0.26100.0 (`microsoft.windows.wdk.x64/c/Include/.../{um,shared}`) |
| SUBP | ~/dev/mesa-wddm/subprojects | zlib 1.3.1 and DirectX-Headers v1.619.1, downloaded once (meson wraps, each in its own directory) |
| OUT | ~/dev/mesa-wddm/build | `src/` (patched copy), `build/` (meson), `package/`, `host/` (host test) |

Steps:

1. Fetch the two wraps into `$SUBP` (`meson subprojects download`).
2. Write `$OUT/cross.ini` with these settings:
   * `clang-cl --target=x86_64-pc-windows-msvc -fms-compatibility-version=19.40`
   * `/imsvc` for the CRT, then ucrt/um/shared/winrt from xwin, then WDK um/shared
   * `/FI compat/clangcl-msvc-intrin.h`
   * `lld-link /libpath:` for the xwin CRT, ucrt and um
   * pkg-config and cmake disabled
3. Clone `$MESA` into `$OUT/src` at `3def864`, apply `patches/*.patch` in order, and symlink the subprojects.
4. Run `meson setup` with upstream's RADV option set, plus `--wrap-mode=nodownload`:
   * `-Dbuildtype=debugoptimized -Db_ndebug=true`
   * `-Dforce_fallback_for=zlib`
   * `-Dllvm=disabled -Damd-use-llvm=false`
   * `-Dvulkan-drivers=amd -Dgallium-drivers=`
   * `-Db_vscrt=mt -Ddefault_library=static`
   * `-Dplatforms=windows -Dvideo-codecs=`
   * `-Degl=disabled -Dglx=disabled -Dzstd=disabled`
   * also OpenGL/GLES off and `-Dbuild-tests=false`

   Then build with `ninja`. llvm-rc gets its include path through `INCLUDE`.
5. Write `$OUT/package/`: `vulkan_radeon.dll`, `vulkan_radeon.pdb`, and `radeon_icd.x86_64.json`
   with `library_path` `.\vulkan_radeon.dll`. The script then checks the three ICD exports.

On Windows, register the manifest under `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` (a DWORD value 0
named by the manifest's full path), or set `VK_DRIVER_FILES` to the manifest's path.
