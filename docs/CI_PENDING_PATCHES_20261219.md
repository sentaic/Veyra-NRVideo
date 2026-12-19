# CI-Only Pending Patches & Shader Audit (2026-12-19)

- **Repository / Branch**: `Veyra-NRVideo` on `feat/fast-mjpeg-parallel` @ `38c3321` (2 unpushed commits ahead of `fork/feat/fast-mjpeg-parallel` `cd1ec54`: `e77df27`, `38c3321`).
- **Why deferred**: The local Windows host has no Qt 6.8, FFmpeg (`VEYRA_FFMPEG_ROOT`), DLSS/NVOF/CUDA SDKs, libdovi, or Linux `libobs-dev`. None of the C/C++/HLSL/CMake files below were modified here because they must be compiled and verified on CI (or a full SDK workstation).
- **Already resolved locally (in uncommitted working tree, 2026-12-19)**:
  - `CMakeLists.txt:860-873` (former item 7): `veyra_live_timing_tests` and `veyra_capture_auto_adapt_tests` were moved outside the `VEYRA_FFMPEG_ROOT` guard; `veyra_fast_mjpeg_tests`, `veyra_logger_tests`, and `veyra_vrr_profile_tests` are registered via `add_test()` (12 CTest entries / 7 standalone targets, `12/12 Passed`).
  - `shaders/YuvToLinearRgb.hlsl`: dead `ExpandLimited` removed with bit-exact DXIL parity for `YuvToLinearRgb.dxil` and `P210ToLinearRgb.dxil`.
  - `.github/workflows/windows-build.yml`: stages `libcrypto-3-x64.dll` and `libssl-3-x64.dll` from `C:\b` when present, throws on SHA-256 conflict, and prints SHA-256 digests.
  - `.github/workflows/windows-unit-tests.yml`: lightweight standalone workflow on `windows-latest` (no Qt/FFmpeg/DLSS) compiling the 6 CPU-only unit-test targets plus `veyra_shader_yuv_to_rgb` / `veyra_shader_p210_input` and running `ctest --no-tests=error` (excluding `screenshot_alpha`, because `tests/screenshot-alpha/ScreenshotAlphaTests.cpp:329-330` requires `ID3D12InfoQueue` / D3D12 debug layer; also skipping the 3 WASAPI endpoint cases when `AudioSrv` is stopped).
  - `scripts/package-qml-release.py`: `import sys`, `VEYRA_ARTIFACTS_ROOT` / `--artifacts-root`, and `stage_openssl_runtime()` + `audit_unsigned_binaries()` + optional `--unsigned-manifest` SHA-256/size/`fileVersion` verification (required for unsigned OpenSSL 3 DLLs under `--release`) recorded in `package-manifest.json['unsignedBinaries']`.

---

## 1. Seven Unbuilt CI-Only Patches

| # | File & Lines | Severity | Required Environment | Summary |
|---|---|---|---|---|
| 1 | `include/veyra/pipeline/CaptureUploadFrame.h:162-165` | High | FFmpeg + D3D12 | `av_malloc` failure leaves `direct=true` pointing at GPU-busy `mapped` |
| 2 | `apps/veyra-qml/main.cpp:134, 1223-1229` | Medium | Qt 6.8 + MSVC | `HRGN` leak on `SetWindowRgn == 0`; `--pref-at` OOB `args.at(++i)` |
| 3 | `src/source/CaptureCompressedDecoder.cpp:509` | Medium | FFmpeg + MSVC | Missing `p_->fastMjpeg` null guard (+ optional fallback latch at `L362-388`) |
| 4 | `linux/obs/veyra-filter.c:94-97` | Medium | Linux + `libobs-dev` | `gs_voltexture_create` failure leaves stale `lut_loaded_path` / metadata |
| 5 | `src/source/CaptureCardSource.cpp:2009` & `mutex` | Medium | FFmpeg + DirectShow + GPU/capture | `suggestedBytes` ignores `biSizeImage`; logging/sorting/extra locks under `mutex` |
| 6 | `shaders/PresentBlit.hlsl:98, 151, 156-157` | Low | DXC + full Qt/FFmpeg build | Optional uniform-transcendental hoisting (`VideoPresenter.cpp:774-783` ABI) |
| 7 | `vcpkg.json:5-16` vs `windows-build.yml:124-127` | Low–Med | vcpkg + `windows-build.yml` | Manifest omits `avfilter`, `dav1d`, `zlib`, `libass`, `openssl` (CI uses `--classic`) |

### Patch 1 — `CaptureUploadFrame.h:162-165` (GPU-busy OOM overwrite)
- **Current code**: In `selectCaptureUploadTarget(AVFrame& frame)` (`L157-168`), `info->direct` is set to `true` and `base = info->mapped` at `L160-161`. When `info->gpuBusy()` is true (`L162`) and `av_malloc(size_t(info->bytes))` fails (`L163`), `info->cpu` remains `nullptr`, so `L164` is skipped and `frame.data[0..1]` are pointed at `info->mapped` while the GPU is still reading it. (For comparison, `useCaptureUploadCpuPlanes()` at `L172-180` returns silently without mutating `frame.data` when `av_malloc` fails.)
- **Callers**: `src/source/CaptureCardSource.cpp:646, 945, 995`.
- **Proposed fix**: Change `selectCaptureUploadTarget` (and optionally `useCaptureUploadCpuPlanes`) to return `bool`, returning `false` without updating `frame.data` / keeping `info->direct = false` when `gpuBusy()` and CPU fallback allocation fails. Have the 3 callers drop/skip writing the frame (incrementing `decodeStats.errors` / `dropped`) on `false`.
- **Verification**: Full Windows CI build + unit/integration test injecting OOM or verifying `CaptureSourceTests` and `EnhanceGraph` compile/pass.

### Patch 2 — `apps/veyra-qml/main.cpp:134, 1223-1229` (`HRGN` leak & CLI OOB)
- **Current code**:
  - `L134` (`blankVideo`): `const int result = SetWindowRgn(g_video, CreateRectRgn(0, 0, 0, 0), TRUE);` — Win32 transfers region ownership to the system **only** when `SetWindowRgn` returns nonzero; on `0` the allocated `HRGN` leaks.
  - `L1223-1229` (`--pref-at`): `hasValue` is `i + 1 < args.size()` (`L1144`), yet `L1227` (`atMs`) and `L1228` (`pkey`) call `args.at(++i)` twice before checking `i + 1 < args.size()` for `pval` (`L1229`). Passing `--pref-at 100` (only 1 trailing argument) triggers `Q_ASSERT` / out-of-bounds read in `QList::at`.
- **Proposed fix**:
  - `L134`: Store `HRGN rgn = CreateRectRgn(0, 0, 0, 0);` and call `if (result == 0 && rgn) DeleteObject(rgn);` (also avoid setting `g_videoBlanked = true` or log if `result == 0` — keep `g_videoBlanked = true` only if retry loops aren't desired).
  - `L1223`: Guard with `i + 2 < args.size()` (or `i + 3 < args.size()` if `<value>` is required; `L1229` currently treats `<value>` as optional empty string, so `i + 2 < args.size()` preserves empty-string preference clearing).
- **Verification**: Build `veyra_qml_ui` on `windows-build.yml` and smoke-test CLI parsing with `--pref-at 100` (must not abort).

### Patch 3 — `src/source/CaptureCompressedDecoder.cpp:509` (null guard & follow-up telemetry)
- **Current code**: `bool CaptureCompressedDecoder::fastMjpegParallel() const { return fastMjpegActive() && p_->fastMjpeg->lastDecodeWasParallel(); }` does not check `p_->fastMjpeg` for null (`p_->close()` resets `fastMjpeg` at `L154` right before clearing `lastFrameFastMjpeg` at `L155`).
- **Proposed fix**: Return `fastMjpegActive() && p_->fastMjpeg && p_->fastMjpeg->lastDecodeWasParallel();`.
- **Related low-risk follow-ups (same TU / commit)**:
  - Latch `fastMjpegDisabled` on structural format rejection in `L362-388` (non-SOF0, unsupported subsampling, or dimension mismatch) so rejected streams stop invoking `decodeToNv12` every frame.
  - Surface `CaptureUploadFrame::fallbacks` (`include/veyra/pipeline/CaptureUploadFrame.h:76`) in `src/source/CaptureDecodeStats.h:43-56` and check `SourceInfo::videoDecodePath`.
- **Verification**: Full Windows CI build (`veyra_qml_ui` + `CaptureSourceTests`).

### Patch 4 — `linux/obs/veyra-filter.c:94-97` (stale LUT metadata on GPU upload failure)
- **Current code**: `L86-87` destroys the previous `filter->lut` before calling `gs_voltexture_create(...)` (`L89-90`). When `filter->lut` is `NULL` (`L94`), `L95-97` logs an error and returns without clearing `filter->lut_loaded_path`, `filter->lut_size`, `filter->lut_domain_min`, or `filter->lut_domain_max`. Because `L75` skips loading whenever `strcmp(filter->lut_loaded_path, filter->lut_path) == 0`, switching back to the previously loaded LUT path silently stays disabled with no texture. (Also check `free_lut()` at `L107-117`, which frees `lut` and `lut_loaded_path` without resetting `lut_size` / `lut_domain_*`.)
- **Proposed fix**: Call `free_lut(filter);` inside the `if (!filter->lut)` branch (`L94-97`) and reset `filter->lut_size = 0;` (and `lut_domain_min = {0,0,0}`, `lut_domain_max = {1,1,1}`) inside `free_lut()`.
- **Verification**: Existing `.github/workflows/obs-filter-checks.yml` (Ubuntu 24.04 + `libobs-dev`, `ctest --test-dir out/obs`).

### Patch 5 — `src/source/CaptureCardSource.cpp:2009` (`suggestedBytes`) & `mutex` scope
- **Part A — Allocator sizing & verification (`L2009-2010`)**:
  - `suggestedBytes = std::clamp<LONG>(LONG((int64_t(preW)*preH)/2), 512*1024, 4*1024*1024)` yields `1,036,800 B` for `1920x1080` (`92.4%` of capacity for a real `957,907 B` MS2133 MJPEG frame) and caps at `4 MiB` (`4,194,304 B`, tight for dense `3.83 MB`+ 4K MJPEG frames), ignoring `bmiHeader.biSizeImage` as a floor.
  - Unlike the native capture path (`L2063-2070`), the compressed path never calls `queryCaptureAllocatorProperties()` after `ConnectDirect` and leaves `p.driverBuffers` (`L856`) at `0`. (Also review the UI label `L"需系统解码/转换"` at `L1642` for compressed formats handled natively by `CaptureCompressedDecoder`.)
  - **Proposed fix**: Incorporate `bmiHeader.biSizeImage` from `VIDEOINFOHEADER`/`VIDEOINFOHEADER2` as a lower bound (within a generous upper cap, e.g. `8 MiB`–`16 MiB` for 4K/high-noise MJPEG), and mirror `L2063-2070` to call `queryCaptureAllocatorProperties()` and record `p.driverBuffers` + log actual `cBuffers`/`cbBuffer`.
- **Part B — `mutex` lock scope & contention**:
  - `SampleCB` (`L1092`) holds `mutex` across `log::info` (`L1096`), `log::warn` (`L1116, L1125, L1146, L1207`), and `observeDriverAge()` (`L1201`), which sorts `600` `double`s via `std::sort` (`L850`) and logs (`L845, L851`) while locked.
  - Decode workers call `decodeStats.recordPublication(received, sequence)` inside `mutex` (`L964`, `L1048`), triggering `CaptureDecodeStats::report()` (`src/source/CaptureDecodeStats.h:40, 43-56`) on frame 1 and every 600 frames while holding the lock. (Note `close()` at `L3299` already calls `p.decodeStats.report(...)` outside `p.mutex` after joining decode threads at `L3297-3298`.)
  - `decodeLoop()` acquires `mutex` solely to call `returnPayload(std::move(sample.payload))` at `L999`, immediately before re-locking at `L1004` / `L1014` / `L1022` / `L1026`.
  - Additional `p.mutex` lock sites to audit for minimal critical sections: `L2911`, `L3011`, `L3124`, `L3140`, `L3196`, `L3279`, `L3297` (plus `L950` in the parallel decode worker).
  - **Proposed fix**: Snapshot counters/strings/samples under `mutex`, then sort (`observeDriverAge`) and call `log::*` / `CaptureDecodeStats::report()` after unlocking; fold `L999` `returnPayload` into the subsequent lock block on each branch.
- **Verification**: Full Windows CI build + live MS2133 1080p144/240 & 4K60 capture soak verifying actual `cBuffers`/`cbBuffer` and `CaptureDecodeStats` output.

### Patch 6 — `shaders/PresentBlit.hlsl:98, 151, 156-157` (optional uniform hoisting)
- **Current code**: Evaluates frame-constant cbuffer expressions per pixel:
  - `L98`: `DoviPq(masterNits)` (2× `pow`) inside `DoviColorRestraint`.
  - `L151`: `exp2(c0.x)` inside `HdrCurveLuminance`.
  - `L156-157`: `log(c0.z / peak) / log(203.0 / peak)` inside `HdrCurveLuminance`.
- **Coupling**: `src/engine/VideoPresenter.cpp:774-783` packs `dims[12..19]` (`dims[15] = 0.0f`, `dims[19] = 0.0f`). Hoisting all three requires extending or carefully repacking `cbuffer PresentBlitConstants` (ABI change). Because modern GPUs scalarize cbuffer-uniform transcendentals, prioritize only after profiling `PresentBlit`.
- **Verification**: Compile `PresentBlit_vs.dxil`, `PresentBlit_ps.dxil`, `PresentAdaptive_ps.dxil` + full `veyra_qml_ui` build + visual/numerical HDR parity test.

### Patch 7 — `vcpkg.json:5-16` vs `.github/workflows/windows-build.yml:124-127` sync
- **Current divergence**: Both files share `builtin-baseline` `30ef65cad98f08e7197c9a1656fbd871bcb72f2d` (`vcpkg.json:4`, `windows-build.yml:35`), yet `vcpkg.json:5-16` declares only `ffmpeg[avcodec,avformat,swresample,swscale]` (with `default-features: false`). CI bypasses manifest mode via `vcpkg install --classic` (`windows-build.yml:124-127`) to install:
  - `ffmpeg[core,avcodec,avformat,avfilter,swresample,swscale,dav1d,zlib]:x64-windows` (with the FFmpeg 9.0.2 overlay from `scripts/ci/make-ffmpeg-overlay.py`)
  - `libass:x64-windows-static`
- **Additional OpenSSL note**: `vcpkg.json` omits `openssl` completely, `CMakeLists.txt:1564` accepts `OpenSSL 1.1.1 REQUIRED COMPONENTS Crypto` (and `cmake/VeyraMoonlight.cmake:25` calls `find_package(OpenSSL REQUIRED)`), whereas `e77df27` only copies OpenSSL 3 DLL names (`libcrypto-3-x64.dll`, `libssl-3-x64.dll`).
- **Proposed fix**: Either align `vcpkg.json` with the full `ffmpeg` feature set (adding `avfilter`, `dav1d`, `zlib`, plus `libass` / overlay-triplet or documenting the static `libass` triplet) and pin `OpenSSL` major version `3` in `CMakeLists.txt` (or document the OpenSSL source/minimum 3.x), then verify with a clean `windows-build.yml` run.

---

## 2. Read-Only Audit: `shaders/` & `cmake/VeyraShaders.cmake`

### 2.1 Inventory
- `shaders/` contains **148 files** (flat directory, no subdirectories): **127 `.hlsl`** and **21 `.hlsli`**.
- Configured `out/build/x64-release/build.ninja` (without FFmpeg/Beauty) defines **116 `veyra_shader_*`** targets and **121 `CUSTOM_COMMAND` `.dxil`** rules (`117` non-NIS + `4` NIS).
- Full FFmpeg builds additionally register **17 Beauty compute shaders** via loops in `cmake/VeyraBeauty.cmake:17-33` (`7` `BeautyYuNet*`, `5` `BeautyMesh*`, `5` `Beauty*`).

### 2.2 `VeyraShaders.cmake` `*.hlsli` Dependency Fan-Out
- `veyra_shader_includes()` (`cmake/VeyraShaders.cmake:26-30`) calls `file(GLOB includes "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.hlsli")` and appends all **21** headers to `DEPENDS` in `veyra_add_compute_shader` (`L48`), `veyra_add_compute_shader_variant` (`L75`), `veyra_add_graphics_shader_pair` (`L98, L105`), and `veyra_add_pixel_shader_variant` (`L125`). (Only `veyra_add_nis_shaders` at `L132-163` uses explicit dependencies.)
- **Actual vs declared edges**:
  - Across all 127 `.hlsl` files: **66 / 127 include zero `.hlsli` files**. Actual transitive `.hlsl -> .hlsli` edges = **108** vs all-to-all `127 × 21 = 2,667` (**96.0% reduction**).
  - Across the 117 configured non-NIS `.dxil` rules in `build.ninja`: actual transitive `.hlsli` edges = **107** vs `117 × 21 = 2,457` (**95.6% reduction**).
  - Highest transitive `.hlsl` fan-in: `HdrColor.hlsli` (27), `BeautyFaces.hlsli` (10), `AntiAlias.hlsli` (9), `BeautyYuNet.hlsli` (7); all remaining 17 `.hlsli` files have 1–5 includers (e.g., `NrFineTune.hlsli` has **1** includer yet invalidates all 117 non-NIS `.dxil` rules). **0** `.hlsli` files are completely unused.
- **Excessive `CMAKE_CONFIGURE_DEPENDS`**: `veyra_add_compute_shader` (`L52`) and `veyra_add_compute_shader_variant` (`L79`) append `${source}` and all `${SHADER_INCLUDES}` to `CMAKE_CONFIGURE_DEPENDS` (while `veyra_add_graphics_shader_pair` and `veyra_add_pixel_shader_variant` do not). As a result, `build.ninja`'s `RERUN_CMAKE` lists **103 `.hlsl`** and **21 `.hlsli`** files — editing almost any compute shader forces a full CMake reconfigure, while adding a *new* `.hlsli` is missed because `L27` omits `CONFIGURE_DEPENDS`.
- **Missing `.hlsl -> .hlsl` include dependencies (stale-DXIL risk)**:
  - `shaders/NrDownsampleEncode2x.hlsl:5` includes `"NrDownsampleEncode.hlsl"` (`CMakeLists.txt:510`).
  - `shaders/Rdna3NrDecode.hlsl:3` includes `"ParityDecode.hlsl"` (`CMakeLists.txt:388`).
  - Neither `NrDownsampleEncode2x.dxil` nor `Rdna3NrDecode.dxil` lists its included `.hlsl` in `build.ninja` `DEPENDS` (only `*.hlsli` are globbed), so editing `NrDownsampleEncode.hlsl` or `ParityDecode.hlsl` silently leaves the downstream `.dxil` stale. (`Nis.hlsl -> ../third_party/nis/NIS_Scaler.h` is explicitly declared at `VeyraShaders.cmake:135, 156`.)
- **Recommended fix**: Pass `-MD -MF "${output}.d"` to `dxc.exe` (verified supported by Windows SDK `10.0.26100.0` `dxc.exe`) with `add_custom_command(... DEPFILE "${output}.d")` (supported on Ninja/CMake 3.24+ — `CMakeLists.txt:1` requires `3.24`), and remove `veyra_shader_includes()` and `CMAKE_CONFIGURE_DEPENDS` from shader compile rules. This simultaneously eliminates the 95.6% spurious `.hlsli` fan-out, stops shader edits from triggering `RERUN_CMAKE`, and captures `.hlsl -> .hlsl` includes automatically.

### 2.3 Unregistered Shader Check
- `shaders/NrTemporalReduce.hlsl` is **not registered** in `CMakeLists.txt` or `cmake/*.cmake` (only `NrTemporal` is registered at `CMakeLists.txt:512`), yet `src/pipeline/NrTemporalPass.cpp:43` calls `reducePass_.loadShader("NrTemporalReduce.dxil", reduce)` when `NrAntiFlicker::LowFrequency` (`routeOf(tier) == 4`, `L13, L27`) is selected. Confirm whether `LowFrequency` is exposed/expected and, if so, register `veyra_shader_nr_temporal_reduce` (both `windows-build.yml` and `scripts/package-qml-release.py` auto-stage `shaders/**/*.dxil`).

### 2.4 Dead (0-Caller) Functions in `shaders/`
Comment-stripped identifier scan across all 148 shader files, cross-checked against `src/`, `include/`, `cmake/`, `CMakeLists.txt`, and `tests/` (excluding entry points `main`, `vsMain`, `psMain`):

| File & Line | Signature | Notes |
|---|---|---|
| `shaders/AmdThinGrow.hlsl:412` | `bool objectMedian(int2 b, out float2 med)` | 0 callers repo-wide |
| `shaders/BorderGuardFastFlow.hlsl:94` | `float localContrast(int2 p, int w, int h, int radius)` | 0 callers repo-wide |
| `shaders/Lanczos2AA.hlsli:7` | `float Lanczos2Weight1(float x)` | 0 callers; callers use `Lanczos2Weight(float4)` at `L16` |
| `shaders/ParityDecode.hlsl:100` | `float3 HueOkLab(float3 incorrect, float3 correct)` | 0 callers (comment-only mention at `L139`) |
| `shaders/ParityEncode.hlsl:27` | `float Shoulder(float x)` | 0 callers (`main` inlines the `float3` formula at `L43`) |

*(Left untouched; remove only in a dedicated shader-cleanup pass with DXIL hash verification.)*
