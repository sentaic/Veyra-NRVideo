# CI-Only Pending Patches & Shader Audit (2026-12-19)

> Follow-up on 2026-12-19. Patch 1 is fixed on the local capture branch. The WARP test reproduced the overwrite before the change and passed for NV12 and YUY2 afterwards. Full player validation is still pending. The remainder describes the original review.

- **Repository / Branch**: `Veyra-NRVideo` on `feat/fast-mjpeg-parallel` @ `18a3f19` (3 unpushed commits ahead of `fork/feat/fast-mjpeg-parallel` `cd1ec54`: `e77df27`, `38c3321`, `18a3f19`; Wave 3 edits pending commit in working tree).
- **Why deferred**: The local Windows host has no Qt 6.8, FFmpeg (`VEYRA_FFMPEG_ROOT`), DLSS/NVOF/CUDA SDKs, libdovi, or Linux `libobs-dev`. None of the C/C++/QML/CMake files below were modified here because they must be compiled and verified on CI (or a full SDK workstation). (Wave 3 directly applied and DXC-verified the standalone `shaders/` fixes summarized in §3.1.)
- **Companion report**: See [CI_PENDING_PIPELINE_AUDIT_20261219.md](CI_PENDING_PIPELINE_AUDIT_20261219.md) for the Wave 3 read-only engine/pipeline/source/sink/remote-play audit (`18 P0 / 31 P1 / 14 P2`).
- **Already resolved locally (committed in `18a3f19`, 2026-12-19)**:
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

*(**Resolved in Wave 3, 2026-12-19**: all 5 dead functions above, `ParityDecode.hlsl`'s dead OkLab/AP1 helper block `L34-108`, and unused `LIST_MAX` / `fc` / `pixel` variables were removed and DXC-verified — see §3.1.)*

---

## 3. Wave 3 Updates & Read-Only UI/QML Audit (2026-12-19)

### 3.1 Resolved in Wave 3 (Uncommitted Working Tree — 38 Files)
- **`shaders/` (14 files; all 29 affected DXIL targets verified 0 errors / 0 warnings with `dxc.exe` 1.8.2502.11 `-O3 -Qstrip_debug -Qstrip_reflect -Wall -Wextra -Wconditional-uninitialized -Wno-unused-parameter -WX`)**:
  - `PresentBlit.hlsl:155` & `HdrCurveCoverage.hlsl:32, 36`: guarded `peak > 204.0` (prevents `log(203.0 / peak) == 0` div-by-zero at 203 nits and negative-gamma inversion for `100 <= peak < 203`); cached `HdrTo2020(...)` once instead of 3× in `HdrCurveCoverage.hlsl`.
  - `Beauty.hlsli:89-91`: guarded `soft`/`edge0`/`edge1` minimums (`0.001`) so `BeautySettings::softness == 0` cannot trigger `smoothstep(e, e, x)` NaN.
  - `ColorGrade.hlsli:85, 92, 240, 245`: clamped `pow(saturate(...))` in PQ encode/decode and scaled HDR linear RGB (`1.0 = 203 cd/m²`) by `203.0 / 10000.0` before PQ LUT lookup and `10000.0 / 203.0` after.
  - `RgbToNv12.hlsl:12-36`: applied P010 dither (`dither * 1023.0`) before `round(clamp(code, 0.0, 1023.0))` so the low 6 padding bits stay 0.
  - `HdrVideoSrRestore.hlsl:28`: skipped `proxyInput` 2×2 loads when `coded == true` (**9 → 5 loads/px, -44%** verified via `dxc -dumpbin`).
  - Cleanup / zero-init (11/11 pure no-op targets bit-exact DXIL SHA-256; `AmdThinGrow.dxil` `-444 B` / `-24` `undef`s): `Lanczos2Reduce.hlsli`, `BorderGuardSplat.hlsl`, `BorderGuardFastFlow.hlsl`, `Lanczos2AA.hlsli`, `ParityEncode.hlsl`, `ParityDecode.hlsl`, `AmdThinGrow.hlsl`, `PushOverlay.hlsl`.
- **`scripts/` (17 files)**: added UTF-8 BOM (`EF BB BF`) to all 10 Chinese `.ps1` scripts flagged by `audit_invariants.py` Check 7 (`PASS`, `94/94`; PS 5.1 & PS 7 AST `57/57` 0 errors); hardened 7 Python scripts (`package-qml-release.py`, `package-vendor-release.py`, `package-windows-installer.py`, `package-ffmpeg-source.py`, `generate-smaa-lookup-tables.py`, `generate-lucide-icons.py`, `ci/make-ffmpeg-overlay.py`; `py_compile` `406/406 OK`).
- **`.github/workflows/` (5 files)**: hardened `obs-filter-checks.yml`, `radio-subtitles.yml`, `star-history.yml`, `windows-build.yml`, and `windows-unit-tests.yml` (concurrency, timeouts, `GITHUB_TOKEN` via `GIT_CONFIG_COUNT` header instead of URL, sorted `OVERLAY_HASH`, `retention-days: 14`, `if-no-files-found: error`, missing `paths:` and `pip` cache / `-X utf8`).
- **`docs/` (2 files)**: fixed `WORKLOG.md:459` relative link `(../THIRD_PARTY_NOTICES.md)` (`175/175` files, 0 broken relative links) and updated this document.

---

### 3.2 Pending CPU Mirror of Wave 3 Shader Fix

#### S1 (`P1`) — `include/veyra/engine/HdrOutputTuning.h:514, 577` — Missing `peak > 204.0` guard
- **Root cause**: `hdrCurveLuminance` (`L514`) and `hdrCurveCoverage` (`L577`) mirror `PresentBlit.hlsl:155` and `HdrCurveCoverage.hlsl:32` without `&& peak > 204.0`. When `peakCapNits == 203` (`std::log(203.0 / peak) == 0`) or `100 <= peakCapNits < 203` with `midGrayNits < peak - 1` (both valid per `HdrCurveSettings::valid()` at `L43, 49, 68, 71`), the UI curve graph and CPU coverage compute `Inf`/`NaN` or inverted luminance.
- **Patch**:
```diff
--- a/include/veyra/engine/HdrOutputTuning.h
+++ b/include/veyra/engine/HdrOutputTuning.h
@@ -512,3 +512,3 @@
     if (mid > 0.0 && std::abs(mid - 203.0) > 0.5) {
         const double peak = cap > 0.0 ? cap : 1000.0;
-        if (peak > mid + 1.0) {
+        if (peak > mid + 1.0 && peak > 204.0) {
             const double g = std::log(mid / peak) / std::log(203.0 / peak);
@@ -575,3 +575,3 @@
         const double peak=cap>0?cap:1000;
-        if(curve.midGrayNits>0&&std::abs(double(curve.midGrayNits)-203)>.5&&peak>curve.midGrayNits+1)
+        if(curve.midGrayNits>0&&std::abs(double(curve.midGrayNits)-203)>.5&&peak>curve.midGrayNits+1&&peak>204.0)
             mapped=peak*std::pow(std::max(mapped/peak,0.0),std::log(curve.midGrayNits/peak)/std::log(203/peak));
```
- **Verification**: Run `HdrColorTests` / full Windows CI build + add boundary test cases for `peakCapNits = 200` and `203` with `midGrayNits = 120`.

---

### 3.3 Read-Only Audit: `src/ui/` & `qml/Veyra/` (1 P0, 17 P1, 17 P2)

> **Note**: Snippets target **Qt 6.8 QML / C++20** and were **not compiled** locally (no Qt 6 / FFmpeg SDK). Apply and verify on `windows-build.yml` + `qml-ui-smoke.ps1`. Whenever a P2 fix introduces a *new* `qsTr(...)` / `tr(...)` literal not already present in `i18n/catalog.json`, run `python -X utf8 -B scripts/i18n/extract.py` and add its English entry so `radio-subtitles.yml` stays green. (Both literals in **P1-5** and **P1-17** are already present in `i18n/catalog.json`.)

#### P0 — Crash / Use-After-Free

##### P0-1 `src/ui/QmlPlayerBridge.cpp:892-958, 979, 1007` + `src/ui/QmlPlayerBridge_p.h:59-65, 638` — Detached-thread `QPointer` TOCTOU UAF
`hookTimer` spawns a detached `std::thread` every 2 s (then 10 s) capturing `QPointer<QmlPlayerBridge> guard(this)` and calling `QMetaObject::invokeMethod(guard.data(), ..., Qt::QueuedConnection)`. `QPointer` is not thread-safe; `~QmlPlayerBridge()` can destroy `this` between `if (!guard)` (`L895`) and `invokeMethod` dereferencing `d_ptr->threadData`. Mirror `StartupMusic.cpp:22-52`'s mutex-gated owner pointer (no lock inversion: `~QmlPlayerBridge()` holds `gate->mutex` solely to clear `owner`, `invokeMethod(..., Qt::QueuedConnection)` only posts an event, and the queued lambda runs on the GUI thread without taking `gate->mutex`):
```diff
--- a/src/ui/QmlPlayerBridge_p.h
+++ b/src/ui/QmlPlayerBridge_p.h
@@ -60,3 +60,5 @@
 #include <cmath>
 #include <chrono>
 #include <limits>
+#include <memory>
+#include <mutex>
 #include <optional>
@@ -636,3 +638,5 @@
     uint64_t lastRpSaved = 0;
     std::wstring lastRpErr, lastRpPath, lastRpEnc, lastRpMicErr;
+    struct OverlayScanGate { std::mutex mutex; QmlPlayerBridge* owner = nullptr; };
+    std::shared_ptr<OverlayScanGate> overlayScanGate = std::make_shared<OverlayScanGate>();
     std::atomic<bool> overlayScanRunning{false};
--- a/src/ui/QmlPlayerBridge.cpp
+++ b/src/ui/QmlPlayerBridge.cpp
@@ -892,7 +892,9 @@
-            QPointer<QmlPlayerBridge> guard(this);
-            std::thread([guard, needGpuUiCheck, ignoreNv, ignoreGpp, ignoreDouyin, rtssModule, gppModule] {
+            const auto gate = impl_->overlayScanGate;
+            std::thread([gate, needGpuUiCheck, ignoreNv, ignoreGpp, ignoreDouyin, rtssModule, gppModule] {
                 const auto scan = gfx::scanPresentationOverlays();
-                if (!guard) return;
-                QMetaObject::invokeMethod(guard.data(), [guard, scan, needGpuUiCheck, ignoreNv, ignoreGpp, ignoreDouyin, rtssModule, gppModule] {
-                    if (!guard) return;
-                    auto* self = guard.data();
+                std::lock_guard lock(gate->mutex);
+                if (!gate->owner) return;
+                QMetaObject::invokeMethod(gate->owner, [gate, scan, needGpuUiCheck, ignoreNv, ignoreGpp, ignoreDouyin, rtssModule, gppModule] {
+                    auto* self = gate->owner;
+                    if (!self) return;
@@ -978,2 +980,3 @@
     });
+    impl_->overlayScanGate->owner = this;
     hookTimer->start(2000);
@@ -1007,2 +1010,6 @@
 QmlPlayerBridge::~QmlPlayerBridge() {
+    {
+        std::lock_guard lock(impl_->overlayScanGate->mutex);
+        impl_->overlayScanGate->owner = nullptr;
+    }
```

#### P1 — Races, Leaks, 60–240 Hz Perf, Light-Theme Visibility, Focus & Toast Bugs

##### P1-1 `src/ui/PerfDiagnostics.cpp:27, 32, 70, 80-81, 639-641` — `TerminateProcess` / `CloseHandle` handle-recycle race
`shutdown()` loads `g_workerChild` (`L640`) and calls `TerminateProcess` without locking against `runChild()` clearing and closing `process.hProcess` (`L80-81`), risking `STATUS_INVALID_HANDLE` or killing a recycled handle.
```diff
--- a/src/ui/PerfDiagnostics.cpp
+++ b/src/ui/PerfDiagnostics.cpp
@@ -26,2 +26,3 @@
 #include <cmath>
 #include <format>
+#include <mutex>
@@ -31,2 +32,3 @@
 std::atomic<bool> g_cancelWorker{false};
-std::atomic<HANDLE> g_workerChild{nullptr};
+std::mutex g_workerChildMutex;
+HANDLE g_workerChild = nullptr;
@@ -69,2 +71,6 @@
     CloseHandle(process.hThread);
-    g_workerChild = process.hProcess;
+    {
+        std::lock_guard lock(g_workerChildMutex);
+        g_workerChild = process.hProcess;
+        if (g_cancelWorker) TerminateProcess(process.hProcess, 125);
+    }
@@ -79,3 +85,6 @@
     GetExitCodeProcess(process.hProcess, &code);
-    g_workerChild = nullptr;
-    CloseHandle(process.hProcess);
+    {
+        std::lock_guard lock(g_workerChildMutex);
+        g_workerChild = nullptr;
+        CloseHandle(process.hProcess);
+    }
@@ -638,3 +647,4 @@
     } else if (worker_.joinable()) {
         g_cancelWorker = true;
-        if (HANDLE child = g_workerChild.load()) TerminateProcess(child, 125);
+        std::lock_guard lock(g_workerChildMutex);
+        if (g_workerChild) TerminateProcess(g_workerChild, 125);
     }
```

##### P1-2 `src/ui/WinCaptionReader.cpp:30-41, 49` — Null deref on `GetCurrentPatternAs` + hidden-window `OpenProcess`
UIA's `GetCurrentPatternAs` returns `S_OK` with `pattern == nullptr` when `TextPattern` is unsupported (compare `&& range` at `L51`). `findCaptionWindow` also calls `OpenProcess` + `QueryFullProcessImageNameW` on hidden windows every 3 s before checking `IsWindowVisible`.
```diff
--- a/src/ui/WinCaptionReader.cpp
+++ b/src/ui/WinCaptionReader.cpp
@@ -30,2 +30,3 @@
 BOOL CALLBACK findCaptionWindow(HWND hwnd, LPARAM param) {
+    if (!IsWindowVisible(hwnd)) return TRUE;
     auto& result = *reinterpret_cast<CaptionWindow*>(param);
@@ -40,2 +41,2 @@
     CloseHandle(process);
-    if (!match || !IsWindowVisible(hwnd)) return TRUE;
+    if (!match) return TRUE;
@@ -48,2 +49,2 @@
     ComPtr<IUIAutomationTextPattern> pattern;
-    if (SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern)))) {
+    if (SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern))) && pattern) {
```

##### P1-3 `include/veyra/ui/MoonlightModel.h:117` + `src/ui/MoonlightModel.cpp:263-264, 279-342` — Unbounded `std::jthread` leak in `probes_`
A finished `std::jthread` remains `joinable() == true` until joined, so `std::erase_if` (`L264`) never reaps completed probes, leaking OS thread handles until `~MoonlightModel()`. (`MoonlightModel.h` already includes `<atomic>`, `<memory>`, `<thread>`.)
```diff
--- a/include/veyra/ui/MoonlightModel.h
+++ b/include/veyra/ui/MoonlightModel.h
@@ -116,2 +116,3 @@
     moonlight::Discovery discovery_;
-    std::vector<std::jthread> probes_;   // short serverinfo checks of found hosts
+    struct Probe { std::shared_ptr<std::atomic_bool> done; std::jthread thread; };
+    std::vector<Probe> probes_;          // short serverinfo checks of found hosts
--- a/src/ui/MoonlightModel.cpp
+++ b/src/ui/MoonlightModel.cpp
@@ -263,2 +263,2 @@
 void MoonlightModel::probe(const QString& address, int port, bool manual) {
-    std::erase_if(probes_, [](std::jthread& t) { return !t.joinable(); });
+    std::erase_if(probes_, [](const Probe& p) { return p.done->load(std::memory_order_acquire); });
@@ -278,2 +278,4 @@
-    probes_.emplace_back([this, address, port, manual, cert, pinnedId, httpsPort, nvidia, pins](std::stop_token stop) {
+    auto done = std::make_shared<std::atomic_bool>(false);
+    probes_.push_back(Probe{done, std::jthread([this, done, address, port, manual, cert, pinnedId, httpsPort, nvidia, pins](std::stop_token stop) {
+        struct MarkDone { std::shared_ptr<std::atomic_bool> f; ~MarkDone() { f->store(true, std::memory_order_release); } } markDone{done};
@@ -341,2 +343,2 @@
         }
-    });
+    })});
```

##### P1-4 `src/ui/NvidiaVrrProfileController.cpp:81-86, 99` — Startup migration thread races with `run()`
The constructor spawns an unparented `QThread` that mutates `backupPath_`, calls `repairVrrProfile`/`restoreVrrProfile`, and removes old JSONs without acquiring `QLockFile(backupPath + ".lock")` (used by `run()` at `L158-164`; `<QLockFile>` is already included at `L11`). Also avoids `busy_` tracking / destructor wait and logs from the worker thread at `L99`.
```diff
--- a/src/ui/NvidiaVrrProfileController.cpp
+++ b/src/ui/NvidiaVrrProfileController.cpp
@@ -84,2 +84,4 @@
         const QDir dir(backupDir);
-        if (!QFileInfo::exists(backupPath) && dir.exists()) {
+        QLockFile lock(backupPath + QStringLiteral(".lock"));
+        lock.setStaleLockTime(0);
+        if (dir.exists() && lock.tryLock(0) && !QFileInfo::exists(backupPath)) {
```

##### P1-5 `src/ui/XboxModel.cpp:130, 151-154, 225-227` — `signingIn_` stuck `true` & stale `selected_`
`signIn()` sets `signingIn_ = true` before `startJob()`'s `if (busy_) return;`, and `startJob()`'s catch block (`L130`) does not clear `signingIn_` / `code_` (compare `MoonlightModel.cpp:234`), wedging the device-code prompt. `L227` also assigns `lastId_` without confirming it is still in `consoles_`.
```diff
--- a/src/ui/XboxModel.cpp
+++ b/src/ui/XboxModel.cpp
@@ -129,2 +129,2 @@
             const QString text = describe(e);
-            done = [this, text] { status_ = text; };
+            done = [this, text] { signingIn_ = false; code_.clear(); status_ = text; };
@@ -151,2 +151,3 @@
 void XboxModel::signIn() {
+    if (busy_) { status_ = tr("正在处理上一个操作，请稍候，或先点取消。"); emit changed(); return; }
     signingIn_ = true;
@@ -225,3 +226,8 @@
-            bool known = false;
-            for (const QVariant& c : std::as_const(consoles_)) known = known || c.toMap().value("id").toString() == selected_;
-            if (!known) selected_ = consoles_.isEmpty() ? QString() : (lastId_.isEmpty() ? consoles_.front().toMap().value("id").toString() : lastId_);
+            bool known = false, lastKnown = false;
+            for (const QVariant& c : std::as_const(consoles_)) {
+                const QString id = c.toMap().value("id").toString();
+                known = known || id == selected_;
+                lastKnown = lastKnown || (!lastId_.isEmpty() && id == lastId_);
+            }
+            if (!known) selected_ = consoles_.isEmpty() ? QString() : (lastKnown ? lastId_ : consoles_.front().toMap().value("id").toString());
```

##### P1-6 `src/ui/QmlPlayerBridge.cpp:542-552` + `src/ui/bridge/VirtualCamera.cpp:75-90` — 62.5 Hz `QVariantMap` & signal spam
`recordingChanged()` quantizes `qSec` to 0.25 s (`L543`) yet still compares `live.frames == impl_->lastRecFrames` (`L547`), allocating a 13-key `QVariantMap` + 4 `std::wstring` conversions every 16 ms (no `qml/` or `src/ui/` caller reads `recordingState.frames` or `.dropped`). `VirtualCamera.cpp:75-90` repeats the same pattern (`s.frames`, 17-key map + `virtualCameraChanged()` at 62.5 Hz even when `SettingsPage` is closed).
```diff
--- a/src/ui/QmlPlayerBridge.cpp
+++ b/src/ui/QmlPlayerBridge.cpp
@@ -547,2 +547,2 @@
-                live.microphone == impl_->lastRecMic && live.frames == impl_->lastRecFrames &&
-                live.dropped == impl_->lastRecDropped && live.saved == impl_->lastRecSaved &&
+                live.microphone == impl_->lastRecMic &&
+                live.dropped == impl_->lastRecDropped && live.saved == impl_->lastRecSaved &&
--- a/src/ui/QmlPlayerBridge_p.h
+++ b/src/ui/QmlPlayerBridge_p.h
@@ -632,2 +632,3 @@
     std::wstring lastVcError, lastVcSetupError;
+    int vcCounterTicks = 0;
--- a/src/ui/bridge/VirtualCamera.cpp
+++ b/src/ui/bridge/VirtualCamera.cpp
@@ -75,8 +75,13 @@
-        if(i.hasLastVirtualCam &&
+        const bool stateSame = i.hasLastVirtualCam &&
            s.active==i.lastVcActive && s.installed==i.lastVcInstalled && s.failed==i.lastVcFailed &&
            s.systemInstalled==i.lastVcSysInstalled && s.installing==i.lastVcInstalling &&
            s.systemOutdated==i.lastVcOutdated && s.width==i.lastVcW && s.height==i.lastVcH &&
            s.fpsLimit==i.lastVcFpsLim && s.processingWidth==i.lastVcProcW && s.processingHeight==i.lastVcProcH &&
+           s.error==i.lastVcError && s.setupError==i.lastVcSetupError;
+        const bool countersSame =
            s.consumerFps==i.lastVcConsFps && s.presentedFps==i.lastVcPresFps &&
-           s.frames==i.lastVcFrames && s.dropped==i.lastVcDropped &&
-           s.error==i.lastVcError && s.setupError==i.lastVcSetupError) return;
+           s.frames==i.lastVcFrames && s.dropped==i.lastVcDropped;
+        if (stateSame && (countersSame || ++i.vcCounterTicks < 15)) return;
+        i.vcCounterTicks = 0;
```
*(Kept `live.dropped` in the recording check so sudden frame drops emit immediately; `lastRecFrames` may also be removed if unused.)*

##### P1-7 `src/ui/QmlPlayerBridge.cpp:503-516, 529-535, 688-690` + `src/ui/QmlPlayerBridge_p.h:990, 1047-1048` — Unconditional 62.5 Hz `PlayerSnapshot` copy
`L503` copies the full `impl_->snapshot` every 16 ms *before* `impl_->poll()` checks `!frame.changed && haveSnapshot`, and `L1048` copies instead of moving. Move the previous snapshot out only when `frame.changed || !haveSnapshot` (`poll()` has only this caller):
```diff
--- a/src/ui/QmlPlayerBridge_p.h
+++ b/src/ui/QmlPlayerBridge_p.h
@@ -990,1 +990,1 @@
-    bool poll(bool& enterStartupFullscreen) {
+    bool poll(bool& enterStartupFullscreen, std::optional<engine::PlayerSnapshot>* previous = nullptr) {
@@ -1047,2 +1047,3 @@
         if (!frame.changed && haveSnapshot) return rolledBack;
-        snapshot = frame.snapshot;
+        if (previous) *previous = std::move(snapshot);
+        snapshot = std::move(frame.snapshot);
--- a/src/ui/QmlPlayerBridge.cpp
+++ b/src/ui/QmlPlayerBridge.cpp
@@ -503,14 +503,15 @@
-        const auto prevSnap = impl_->snapshot;
+        const auto& snapBefore = impl_->snapshot;
         // (read wasRunning..wasSession from snapBefore)
         bool enterStartupFullscreen = false;
-        const bool settingsRolledBack = impl_->poll(enterStartupFullscreen);
+        std::optional<engine::PlayerSnapshot> prevSnapOpt;
+        const bool settingsRolledBack = impl_->poll(enterStartupFullscreen, &prevSnapOpt);
@@ -530,3 +531,3 @@
-            const bool newVfgWarning = !curSnap.backendWarning.empty() &&
-                curSnap.backendWarning != prevSnap.backendWarning &&
+            const bool newVfgWarning = prevSnapOpt && !curSnap.backendWarning.empty() &&
+                curSnap.backendWarning != prevSnapOpt->backendWarning &&
@@ -688,2 +689,3 @@
         if (!had || impl_->publishedRevision != before) {
             const auto& s = impl_->snapshot;
+            const auto& prevSnap = prevSnapOpt ? *prevSnapOpt : s;
```

##### P1-8 `qml/Veyra/TopDock.qml:93-98` — Offscreen retracted dock keeps `VDot` pulsing at 60–240 Hz
`bar` slides to `anchors.topMargin: -56` without setting `visible: false`, so `VDot` keeps animating at every vsync during `exportRunning` / `captureRecovering` (which `VDot.qml:21-24` notes can cause OBS game capture to latch onto UI instead of video).
```diff
--- a/qml/Veyra/TopDock.qml
+++ b/qml/Veyra/TopDock.qml
@@ -95,2 +95,3 @@
         anchors.top: parent.top
         anchors.topMargin: dockRoot.opened ? 8 : -56
+        visible: dockRoot.opened || anchors.topMargin > -55
```

##### P1-9 `qml/Veyra/CineBar.qml:542-565` — Empty 1×1 cover art leaves blank gap + active `MultiEffect` FBO
`ThumbnailProvider.cpp:54` returns a 1×1 transparent `QImage` when no embedded cover exists, so `coverArt.status === Image.Ready` is always `true`, reserving a 22 px gap and running `MultiEffect` + `coverMask` `layer.enabled: true`.
```diff
--- a/qml/Veyra/CineBar.qml
+++ b/qml/Veyra/CineBar.qml
@@ -543,2 +543,2 @@
                     id: coverSlot
-                    visible: bar.width >= 560 && coverArt.status === Image.Ready
+                    visible: bar.width >= 560 && coverArt.status === Image.Ready && coverArt.implicitWidth > 1 && coverArt.implicitHeight > 1
@@ -564,1 +564,1 @@
-                    Rectangle { id: coverMask; anchors.fill: coverArt; radius: 6; visible: false; layer.enabled: true }
+                    Rectangle { id: coverMask; anchors.fill: coverArt; radius: 6; visible: false; layer.enabled: coverSlot.visible }
```

##### P1-10 `src/ui/ThumbnailProvider.cpp:136-139` + `qml/Veyra/ExportPage.qml:486-495` — Unbounded FFmpeg decoder thread burst
`frameAt()` omits `decoder->thread_count = 1` (unlike `coverArt` at `L96`), and `ExportPage.qml:492` binds filmstrip `count` directly to un-debounced `width`, triggering 20+ simultaneous multi-threaded decoders per resize tick.
```diff
--- a/src/ui/ThumbnailProvider.cpp
+++ b/src/ui/ThumbnailProvider.cpp
@@ -137,2 +137,3 @@
         if (!decoder || avcodec_parameters_to_context(decoder, stream->codecpar) < 0) goto done;
+        decoder->thread_count = 1;
         decoder->get_format = softwareFormat;
--- a/qml/Veyra/ExportPage.qml
+++ b/qml/Veyra/ExportPage.qml
@@ -486,2 +486,3 @@
                 Row {
+                    id: filmstrip
                     objectName: "export-filmstrip"
@@ -492,1 +493,6 @@
-                    readonly property int count: Math.max(1, Math.floor(width / 46))
+                    property int count: Math.max(1, Math.floor(width / 46))
+                    onWidthChanged: {
+                        if (count <= 1 && width >= 92) count = Math.max(1, Math.floor(width / 46))
+                        else stripResizeTimer.restart()
+                    }
+                    Timer { id: stripResizeTimer; interval: 150; onTriggered: filmstrip.count = Math.max(1, Math.floor(filmstrip.width / 46)) }
```

##### P1-11 `qml/Veyra/StreamHud.qml:42-44` — Invisible dark-on-dark HUD in Light theme (1.04–1.11:1)
Hardcodes `Qt.rgba(0.04, 0.04, 0.05, 0.86)` while labels use `Theme.t1`/`t2`/`t3` (dark charcoal in Light theme).
```diff
--- a/qml/Veyra/StreamHud.qml
+++ b/qml/Veyra/StreamHud.qml
@@ -42,3 +42,3 @@
-    color: Qt.rgba(0.04, 0.04, 0.05, 0.86)
+    color: Theme.barBg
     border.width: 1
-    border.color: Theme.stroke2
+    border.color: Theme.barBorder
```

##### P1-12 `qml/Veyra/CaptureSourceDialog.qml:126, 129, 155` — Invisible dark text/icon on `Theme.videoBlack` in Light theme (~1.03–1.06:1)
When `capturePreviewCard.showPoster` is `true`, the background is `#000000` while `L126`/`L129` use `Theme.t3` and `L155` uses `Theme.t2`.
```diff
--- a/qml/Veyra/CaptureSourceDialog.qml
+++ b/qml/Veyra/CaptureSourceDialog.qml
@@ -126,4 +126,4 @@
-            VIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "video"; size: 22; color: Theme.t3 }
+            VIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "video"; size: 22; color: Qt.rgba(1, 1, 1, 0.62) }
             Text {
                 text: captureDialog.live ? qsTr("画面在主窗口播放") : qsTr("连接后在主窗口显示画面")
-                color: Theme.t3
+                color: Qt.rgba(1, 1, 1, 0.62)
@@ -155,1 +155,1 @@
-                color: Theme.t2
+                color: capturePreviewCard.showPoster ? Qt.rgba(1, 1, 1, 0.78) : Theme.t2
```

##### P1-13 `qml/Veyra/VButton.qml:18, 65` + `Main.qml:1368` + `UpdateBanner.qml:49` — Invisible close button on dark banners in Light theme (~1.12–1.16:1)
`backendWarningBanner` (`#2D2114`) and `UpdateBanner` (`#17251E`) render a ghost icon `VButton` whose icon inherits `Theme.t2` (dark in Light theme).
```diff
--- a/qml/Veyra/VButton.qml
+++ b/qml/Veyra/VButton.qml
@@ -17,2 +17,3 @@
     property string tip: ""
+    property color iconColor: "transparent"
@@ -65,1 +66,1 @@
-            color: label.color
+            color: btn.iconColor.a > 0 ? btn.iconColor : label.color
--- a/qml/Veyra/Main.qml
+++ b/qml/Veyra/Main.qml
@@ -1368,1 +1368,1 @@
-                icon: true; ghost: true; iconName: "x"; tip: qsTr("知道了")
+                icon: true; ghost: true; iconName: "x"; iconColor: "#FFE3B6"; tip: qsTr("知道了")
--- a/qml/Veyra/UpdateBanner.qml
+++ b/qml/Veyra/UpdateBanner.qml
@@ -49,1 +49,2 @@
         ghost: true
+        iconColor: "#D5F3DE"
```

##### P1-14 `qml/Veyra/Theme.qml:85, 91, 100, 121, 124, 126` — Light palette tokens fail WCAG AA (4.5:1)
Exact WCAG 2.1 contrast ratios on `card` (`#FFFFFF`) / `card2` (`#F3F5F9`) / `card3` (`#E5E9F0`):
- `t3` (`alpha 0.46`): `3.02 / 2.97 / 2.90` (comment `L87-90` raised dark `classic`/`dusk` `t3` to `0.50` -> `4.58–4.94:1` and left `light` behind; `0.62` achieves **`5.02 / 4.86 / 4.67`**).
- `accent` (`#E56717`, `#FFFFFF` ink): `3.34 / 3.06 / 2.74` (vs `8.06` classic, `7.55` dusk); `#C2410C` achieves **`5.18 / 4.74 / 4.25`**.
- `ok` (`#16A34A`): `3.30 / 3.02 / 2.71`; `#15803D` achieves **`5.02 / 4.60 / 4.12`**.
- `warn` (`#D97706`): `3.19 / 2.92 / 2.62`; `#B45309` achieves **`5.02 / 4.60 / 4.12`**.
- `err` (`#DC2626`): `4.83 / 4.42 / 3.97`; `#B91C1C` achieves **`6.47 / 5.93 / 5.31`**.
```diff
--- a/qml/Veyra/Theme.qml
+++ b/qml/Veyra/Theme.qml
@@ -85,1 +85,1 @@
-    readonly property color t2: light ? Qt.rgba(0.078, 0.090, 0.122, 0.68)
+    readonly property color t2: light ? Qt.rgba(0.078, 0.090, 0.122, 0.76)
@@ -91,1 +91,1 @@
-    readonly property color t3: light ? Qt.rgba(0.078, 0.090, 0.122, 0.46)
+    readonly property color t3: light ? Qt.rgba(0.078, 0.090, 0.122, 0.62)
@@ -100,1 +100,1 @@
-                                  : (light ? "#E56717" : dusk ? "#F287A7" : "#FF8A3D")
+                                  : (light ? "#C2410C" : dusk ? "#F287A7" : "#FF8A3D")
@@ -121,1 +121,1 @@
-    readonly property color ok: light ? "#16A34A" : dusk ? "#5ED4B2" : "#3DDC84"
+    readonly property color ok: light ? "#15803D" : dusk ? "#5ED4B2" : "#3DDC84"
@@ -124,1 +124,1 @@
-    readonly property color warn: light ? "#D97706" : "#F5C84B"
+    readonly property color warn: light ? "#B45309" : "#F5C84B"
@@ -126,1 +126,1 @@
-    readonly property color err: light ? "#DC2626" : "#FF5D5D"
+    readonly property color err: light ? "#B91C1C" : "#FF5D5D"
```

##### P1-15 `qml/Veyra/DialogLayer.qml:66-70` + `Main.qml:1176, 1183-1185, 1195-1198, 1256-1262` — Shortcuts leak behind open modals/overlays
`DialogLayer` only accepts `ShortcutOverride` for `Esc`/`Return`/`Enter` (unlike `VConfirm.qml:75`, `event.accepted = box.shown`). `Main.qml:1198` (`F11`/`Alt+Return`/`Alt+Enter`) has **no `enabled` guard** at all (fires during `capturingShortcut`, modals, `onboardingActive`, `ps5InputLocked`), and `playPause`, `screenshot`/`record`/`replay`, subtitle keys (`L1256-1262`), and `ExportPage.qml:471-472` (`I`/`O`) omit `playbackShortcutInputAllowed` (`Main.qml:1160`, which already checks `!onboardingActive && !screenCrop.editing && dialogs.dialog === "" && !capturingShortcut`).
```diff
--- a/qml/Veyra/DialogLayer.qml
+++ b/qml/Veyra/DialogLayer.qml
@@ -66,5 +66,1 @@
-    Keys.onShortcutOverride: event => {
-        if (dlg.shown && (event.key === Qt.Key_Escape
-                          || (dlg.enterTriggersPrimary && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter))))
-            event.accepted = true
-    }
+    Keys.onShortcutOverride: event => { event.accepted = dlg.shown }
--- a/qml/Veyra/Main.qml
+++ b/qml/Veyra/Main.qml
@@ -1176,1 +1176,1 @@
-    Shortcut { sequence: veyra.shortcuts.playPause; enabled: !screenCrop.editing && !root.capturingShortcut; onActivated: veyra.togglePlayPause() }
+    Shortcut { sequence: veyra.shortcuts.playPause; enabled: root.playbackShortcutInputAllowed; onActivated: veyra.togglePlayPause() }
@@ -1183,3 +1183,3 @@
-    Shortcut { sequence: veyra.shortcuts.screenshot; enabled: !root.capturingShortcut; onActivated: veyra.takeScreenshot() }
-    Shortcut { sequence: veyra.shortcuts.record; autoRepeat: false; enabled: !root.capturingShortcut; onActivated: veyra.toggleRecording("shortcut") }
-    Shortcut { sequence: veyra.shortcuts.replay; autoRepeat: false; enabled: !root.capturingShortcut; onActivated: veyra.saveReplay("shortcut") }
+    Shortcut { sequence: veyra.shortcuts.screenshot; enabled: !root.capturingShortcut && dialogs.dialog === "" && !root.onboardingActive; onActivated: veyra.takeScreenshot() }
+    Shortcut { sequence: veyra.shortcuts.record; autoRepeat: false; enabled: !root.capturingShortcut && dialogs.dialog === "" && !root.onboardingActive; onActivated: veyra.toggleRecording("shortcut") }
+    Shortcut { sequence: veyra.shortcuts.replay; autoRepeat: false; enabled: !root.capturingShortcut && dialogs.dialog === "" && !root.onboardingActive; onActivated: veyra.saveReplay("shortcut") }
@@ -1195,4 +1195,4 @@
-        enabled: dialogs.dialog === "" && !root.capturingShortcut && !(root.keyInFocusChain && String(sequence).toLowerCase() === "tab")
+        enabled: root.playbackShortcutInputAllowed && !overlayRestart.shown && !(root.keyInFocusChain && String(sequence).toLowerCase() === "tab")
         onActivated: root.goPage(root.page === "min" ? "pro" : "min")
     }
-    Shortcut { sequences: ["F11", "Alt+Return", "Alt+Enter"]; onActivated: root.toggleFullscreen() }
+    Shortcut { sequences: ["F11", "Alt+Return", "Alt+Enter"]; enabled: root.playbackShortcutInputAllowed && !root.ps5InputLocked && !veyra.moonlightCaptured; onActivated: root.toggleFullscreen() }
```
*(Also change `enabled: !root.capturingShortcut` -> `enabled: root.playbackShortcutInputAllowed` on `Main.qml:1256-1262`.)*

##### P1-16 `qml/Veyra/Keyboard.js:51-64` + `TabTrap.qml:19-37` + `DialogLayer.qml:52` — Focus trap escapes 1-control modals, misses pre-focused child, shares `trapStack` across windows
1) `nextInside` returns `null` when `item === from` (1 focusable control, e.g. `UpdateDialog` while installing), so `Tab` escapes. 2) `TabTrap.onActiveChanged` wipes `lastInside = null`, so a pre-focused child escapes on first `Tab`. 3) `.pragma library` `trapStack` is global across `Window`s; `VConfirm` in `PlaylistWindow.qml:497` / `ControllerBindingsPage.qml:230` breaks `isTopTrap` in `Main`. *(Update all 3 callers of `setTrapActive`/`isTopTrap`, including `DialogLayer.qml:52`.)*
```diff
--- a/qml/Veyra/Keyboard.js
+++ b/qml/Veyra/Keyboard.js
@@ -51,14 +51,19 @@
 function focusNextInside(root, from, forward) {
     const next = nextInside(root, from, forward)
-    if (next) next.forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
+    const reason = forward ? Qt.TabFocusReason : Qt.BacktabFocusReason
+    if (next) next.forceActiveFocus(reason)
+    else if (from && from.visible && from.enabled && contains(root, from)) from.forceActiveFocus(reason)
 }
 const trapStack = []
-function setTrapActive(root, active) {
-    const i = trapStack.indexOf(root)
+function setTrapActive(win, root, active) {
+    const i = trapStack.findIndex(e => e.root === root)
     if (i >= 0) trapStack.splice(i, 1)
-    if (active && root) trapStack.push(root)
+    if (active && root) trapStack.push({ win: win || null, root })
 }
-function isTopTrap(root) { return trapStack[trapStack.length - 1] === root }
+function isTopTrap(win, root) {
+    const key = win || null
+    for (let i = trapStack.length - 1; i >= 0; --i) if (trapStack[i].win === key) return trapStack[i].root === root
+    return false
+}
--- a/qml/Veyra/TabTrap.qml
+++ b/qml/Veyra/TabTrap.qml
@@ -19,10 +19,10 @@
-    onActiveChanged: {
-        lastInside = null
-        K.setTrapActive(owner, active)
+    function syncTrap() {
+        const win = owner ? owner.Window.window : null
+        const cur = active && win ? win.activeFocusItem : null
+        lastInside = cur && K.contains(owner, cur) ? cur : null
+        K.setTrapActive(win, owner, active)
     }
-    Component.onCompleted: {
-        owner = parent
-        K.setTrapActive(owner, active)
-    }
-    Component.onDestruction: K.setTrapActive(owner, false)
+    onActiveChanged: syncTrap()
+    Component.onCompleted: { owner = parent; syncTrap() }
+    Component.onDestruction: K.setTrapActive(null, owner, false)
@@ -36,1 +36,1 @@
-            if (!from || item.activeFocusOnTab !== true || !K.isTopTrap(root)) return
+            if (!from || item.activeFocusOnTab !== true || !K.isTopTrap(root.Window.window, root)) return
--- a/qml/Veyra/DialogLayer.qml
+++ b/qml/Veyra/DialogLayer.qml
@@ -52,1 +52,1 @@
-    function takeFocus() { if (dlg.shown && !dlg.containsFocus() && K.isTopTrap(dlg)) dlg.forceActiveFocus() }
+    function takeFocus() { if (dlg.shown && !dlg.containsFocus() && K.isTopTrap(dlg.Window.window, dlg)) dlg.forceActiveFocus() }
```

##### P1-17 `qml/Veyra/Main.qml:1287` vs `DialogHost.qml:11` + `NetworkSourceDialog.qml:18-22` — Dialog error toasts render behind modal scrim
`Playback.cpp:499` (`openNetworkAddress`) and `Capture.cpp:591-623` (`startCaptureSession`) emit `notice(..., true)` and return `false` while the modal stays open, but `toast.z` is `30` vs `DialogHost.z` `100`. `DialogLayer.qml:290` already supports `enabled: modelData.enabled !== false`.
```diff
--- a/qml/Veyra/Main.qml
+++ b/qml/Veyra/Main.qml
@@ -1287,1 +1287,1 @@
-        z: 30
+        z: dialogs.dialog !== "" ? 150 : 30
--- a/qml/Veyra/NetworkSourceDialog.qml
+++ b/qml/Veyra/NetworkSourceDialog.qml
@@ -18,5 +18,7 @@
-    actions: [{label:qsTr("取消")},{label:qsTr("打开"),primary:true,icon:"play"}]
+    actions: [{label:qsTr("取消")},{label:qsTr("打开"),primary:true,icon:"play",enabled:networkAddress.text.trim().length>0}]
     onActionTriggered: label => {
         if(label!==qsTr("打开")){dialogHost.close();return}
-        if(veyra.openNetworkAddress(networkAddress.text))dialogHost.close()
+        if(veyra.openNetworkAddress(networkAddress.text)){networkDialog.status="";dialogHost.close()}
+        else networkDialog.status=qsTr("请输入有效的 HTTP、HTTPS、RTSP、RTP 或 UDP 视频地址")
     }
```

#### P2 — Hardening, Binding Loop, Secondary Perf, A11y, Empty/Error States

- **P2-1 `src/ui/bridge/LocalIpcServer.cpp:108-128`** — `kMaxLineBytes` bypassed when `\n` present + unbounded `readAll()`. No `setReadBufferSize` on `socket`, and `!buffer->contains('\n')` allows a multi-megabyte line ending in `\n` (or `"{}\n"` + 100 MB) to bypass `kMaxLineBytes` before `QJsonDocument::fromJson`.
```diff
--- a/src/ui/bridge/LocalIpcServer.cpp
+++ b/src/ui/bridge/LocalIpcServer.cpp
@@ -108,20 +108,20 @@
+        socket->setReadBufferSize(kMaxLineBytes + 1);
         auto buffer = std::make_shared<QByteArray>();
         connect(socket, &QLocalSocket::readyRead, this, [this, socket, buffer] {
-            buffer->append(socket->readAll());
-            if (buffer->size() > kMaxLineBytes && !buffer->contains('\n')) {
-                socket->write(encodeJsonLine(errorResponse(QStringLiteral("request line too large"))));
-                socket->flush();
-                socket->disconnectFromServer();
-                buffer->clear();
-                return;
-            }
-            while (true) {
+            while (socket->bytesAvailable() > 0 || buffer->contains('\n')) {
+                const qsizetype room = (kMaxLineBytes + 1) - buffer->size();
+                if (room > 0 && socket->bytesAvailable() > 0) buffer->append(socket->read(room));
                 const qsizetype newline = buffer->indexOf('\n');
+                if (newline > kMaxLineBytes || (newline < 0 && buffer->size() > kMaxLineBytes)) {
+                    socket->write(encodeJsonLine(errorResponse(QStringLiteral("request line too large"))));
+                    socket->flush(); socket->disconnectFromServer(); buffer->clear(); return;
+                }
                 if (newline < 0) break;
                 QByteArray line = buffer->left(newline);
                 buffer->remove(0, newline + 1);
                 if (line.endsWith('\r')) line.chop(1);
                 line = line.trimmed();
-                if (line.isEmpty()) continue;
-                handleLine(socket, line);
+                if (!line.isEmpty()) handleLine(socket, line);
             }
         });
```
- **P2-2 `src/ui/AsrAudioTap.cpp:85`** — Unchecked negative `swr_get_out_samples` wraps to huge `size_t` -> `std::bad_alloc`. Guard `const int outSamples = swr_get_out_samples(...); if (outSamples < 0) return false; output.resize(size_t(outSamples));`.
- **P2-3 `src/ui/PortableUpdate.cpp:307-311`** — Mirror fallback never resets `reported` progress; if mirror fails at 60%, `percent <= reported` freezes the bar during the GitHub retry. Add `reported = -1; onProgress(0);` before `fetchArchive(network, github, ...)`.
- **P2-4 `src/ui/bridge/Status.cpp:16-19, 790-793`** — `frameTimeTrackers()` is a static `std::unordered_map<const QmlPlayerBridge*, FrameTimeTracker>` erased only when `!s.running` (`L793`) or cleared globally when `size() > 16` (`L791`, wiping all other live instances). Destroying a running bridge leaks an entry and risks stale state on heap-address reuse. Move `FrameTimeTracker` directly into `QmlPlayerBridge::Impl`.
- **P2-5 `qml/Veyra/FullscreenTimingPanel.qml:13, 24, 26, 30, 44, 75`** — Conditional binding loop: `panel.height` -> `scroll.contentHeight` -> `scroll.interactive` (`contentHeight > height`) -> `body.width` (`scroll.width - (scroll.interactive ? 10 : 0)`) -> wraps `Flow` (`L44`) and resizes `ProPerfOrbs` (`L75`) -> mutates `body.implicitHeight`. Reserve a fixed scrollbar gutter (`width: scroll.width - 10`) or decouple `Flow` / `ProPerfOrbs` width from `scroll.interactive`.
- **P2-6 `qml/Veyra/FullscreenTimingPanel.qml:12, 72-77` + `Main.qml:602`** — `ProPerfOrbs` emits `diagnosticsRequested()` (with pointer cursor & tooltip), but `FullscreenTimingPanel` drops it. Add `signal diagnosticsRequested()`, forward `onDiagnosticsRequested: panel.diagnosticsRequested()`, and wire `onDiagnosticsRequested: perfDialog.open()` in `Main.qml`.
- **P2-7 `qml/Veyra/ProPerfOrb.qml:5-6, 118`** — Unused imports `QtQuick.Shapes` and `QtQuick.Effects`; `L118` hardcodes full-width colon `"："` and renders a trailing `"："` when `orb.tip` is empty. Replace with `orb.showLabel ? orb.tip : (orb.tip.length > 0 ? qsTr("%1：%2").arg(orb.label).arg(orb.tip) : orb.label)` (update `i18n/catalog.json` if needed).
- **P2-8 `qml/Veyra/ManagePresetsDialog.qml:150-151` + `DialogHost.qml:26-30`** — `ManagePresetsDialog` lives in an un-retained `Loader`; closing/switching `dialog` leaves `sharedConfirm`'s `pendingAction` (`() => presetRow.remove()`) alive -> `TypeError` on accept. Add `if (sharedConfirm.shown) sharedConfirm.close()` at the top of `DialogHost.onDialogChanged`.
- **P2-9 `qml/Veyra/Main.qml:1440, 1630, 1754, 1758`** — Missing null/`undefined` guards matching neighbors (`L1444`, `L1720-1729`): guard `!!perfPill.diag` (`L1440`) and `typeof vyMusic !== "undefined"` (`L1630, 1754, 1758`).
- **P2-10 `src/ui/PlaylistModel.cpp:300-312`** — Synchronous `QFileInfo::isFile()` across all entries (up to 10,000) on the GUI thread when shuffling (stalls on SMB/large lists). Collect candidate indices without statting, pick without replacement (`swap-and-pop`), and call `QFileInfo::isFile()` lazily until the first hit.
- **P2-11 `src/ui/bridge/Status.cpp:921-935`** — Re-queries `DisplayConfig` (`queryMonitorHdrEnabled(mon)`) every `kDebounce` (~1 s) indefinitely when Windows HDR is already enabled externally (`want && *current` leaves `autoHdrManaged == false`). Cache `HMONITOR autoHdrExternalMonitor = nullptr;` on `Impl` and clear on `!want` / `restoreManaged`.
- **P2-12 `qml/Veyra/ProPage.qml:1405-1408`** — Ungated 4 Hz `Canvas.requestPaint()` when hidden (`proLoader.keepLoaded = true` at `Main.qml:317, 322`). Gate `points: visible ? veyra.frameTimes : []`, `if (visible) requestPaint()`, and `onVisibleChanged: if (visible) requestPaint()`. (Same unguarded `requestPaint()` on `ProDisplayPanel.qml:276-281`, `ColourCurve.qml:21-23, 70-73`, `NrDepthEq.qml:73-74`, `NrBlockEqMatrix.qml:197-198`.)
- **P2-13 `qml/Veyra/StreamHud.qml:19` + `FullscreenBar.qml:124` + `src/ui/bridge/RemotePlay.cpp:241, 317, 356`** — Gate `StreamHud.s: shown ? (...) : ({})`; set `visible: win.visible` on `FullscreenBar`'s `CineBar` so its `Timer` (`CineBar.qml:167`) stops when hidden; expose lightweight `bool signedIn() const` / `int transportEngine() const` on `XboxModel` instead of calling `i.xbox->state()` (allocates a 20-key `QVariantMap`) 2–3× every 240 ms while idle.
- **P2-14 `qml/Veyra/NodePage.qml:1521` & `TimingBar.qml:28-35, 56`** — `NodePage.qml:1521` uses `Qt.rgba(0, 0, 0, 0.35)` (~2.1–2.45:1 in Light theme); switch to `Theme.light ? Theme.tint(0.08) : Qt.rgba(0, 0, 0, 0.35)`. `TimingBar.qml` (currently 0 callers) recomputes `root.stages.reduce(...)` inside every delegate (`O(N²)`) and uses `Theme.accentInk` (`#FFFFFF` in Light theme -> 1.32–2.93:1 on pastel stages) instead of `"#1B0E04"`.
- **P2-15 Missing `Accessible.*` / screen-reader labels on interactive icon-only controls**:
  - 11 `VButton { icon: true }` without `tip`/`text`/`Accessible.name`: `ExportPage.qml:576`, `MaskEditor.qml:80`, `NodePage.qml:465, 478, 479, 1125, 1126, 1561`, `PortraitBackgroundSettings.qml:124`, `SubtitleSettingsDialog.qml:160, 167` — add `tip: qsTr(...)`; also `ExportPage.qml:184, 188` (`"↻"`/`"×"`).
  - Raw `Item`/`Rectangle` icon-only buttons missing `Accessible.role`/`name`/`onPressAction`: `TopDock.qml:142, 195, 262, 330`; `CineBar.qml:88` (`BarIconBtn`, ~9 buttons) & `403`; `ProPage.qml:820, 828, 843, 961` (`BarButton`) & `1007`; `NodePage.qml:1497`; `Main.qml:1736` (`music-toggle`).
  - Standalone `VSwitch` outside `VRow`: `NodePage.qml:1554`, `PlaylistWindow.qml:424` (and audit remaining `VSwitch`es not directly under `VRow`, e.g. `ColourPanel.qml:188`, `NodePage.qml:772, 853`, `VAccordion.qml:181`).
- **P2-16 `qml/Veyra/PlaylistWindow.qml:194-202, 316-320, 402-408`** — When `count > 0` and `searchQuery` matches 0 rows, `L404` (`count === 0`) hides, leaving a blank box while `ListView` keeps `spacing: 4` between 0-height delegates; Up/Down and drag-reorder still target hidden rows; `searchQuery.trim().toLowerCase()` recomputes per delegate.
- **P2-17 Dialog empty/error/disable gaps** — `UpdateDialog.qml:101-106` (color error with `Theme.err`, add empty-body fallback); `CaptureSourceDialog.qml:19-22` (disable `"连接并开始"` when no device/busy/empty id, bind `status: veyra.captureStatus`); `ScreenSourceDialog.qml:16` (`enabled: veyra.screenTargetId.length > 0`); `SavePresetDialog.qml:92, 100-107` (state color + empty chain text).

### 3.4 Verified Non-Issues & i18n Note
- **Clean**: `Status.cpp:166, 255` (`stageTimings`/`cpuTimings` are cached by `(telemetryGeneration, lang)`); `StartupMusic.cpp:42-47` (mutex held during queued `invokeMethod`); `PlaybackServer.cpp:242` (`respond` is `static`); `AsrAudioTap.cpp:33, 65-79` (`AudioFormat::valid()` bounds); `LiveAsr.cpp:142` (3-element arrays); `Status.cpp:244-245` (`kMaxNrInstances = 4`); `QmlPlayerBridge_p.h:661, 767` (`gpuUtil` before `gpuSampler`); `RemotePlay.cpp:24`; all 5 `image://` callers use `asynchronous: true`; all `Animation.Infinite` loops are gated on `visible && !Theme.reduced`; `Ps5StreamStopButton`/`RotateButton`/`VSlider`/`VSeg`/`VSelect` expose `Accessible.*`.
- **i18n**: `python -X utf8 -B scripts/i18n/extract.py --check` passed (`entries=4780 added=0 dropped=0 missing=0 placeholder problems=0`); minor unlocalized punctuation remains at `Status.cpp:569, 599` (`"。"`) and `ControllerBindingsPage.qml:610`, `ProDisplayPanel.qml:816`.

### 3.5 Non-Blocking Wave 3 Watchpoints
- `shaders/ColorGrade.hlsli:240`: Wave 3 fixed the `203 / 10000` luminance scale for PQ LUTs, while keeping BT.709 linear primaries (confirm whether any shipped PQ `.cube` LUT expects BT.2020 primaries before PQ encode).
- `shaders/YuvToLinearRgb.hlsl:311`: `pos = float2(tid) * elSize / yuvDimensions.xy` with `pos - 0.5` in `SampleElLuma`/`SampleElChroma` states it mirrors CPU `doviBlElComposeLuma`, which no longer appears in `git grep` outside that comment; left untouched pending a Dolby Vision EL regression check.
- `scripts/package-qml-release.py:448`: `--label` still enforces `r'2\.0\.\d+(?:-[a-z0-9.-]+)?'` (2.1.x+ release scripts import it as a module instead of running `main()`).
- `scripts/package-vendor-release.py`: uses `assert` for integrity checks (skipped under `python -O`) and retains hardcoded `release-2.0.3-20261004` at `L215`.
- `scripts/package-windows-installer.py:64`: allows empty `trust["publicKey"]` (confirm whether intended for unsigned local builds).
- `.github/workflows/windows-build.yml:143`: `nvidia-cuda-runtime-cu12==12.8.90` is version-pinned without `--require-hashes`.
- `.github/workflows/windows-unit-tests.yml`: `paths:` omits the remaining 5 standalone test source files (`Logger`, `NvidiaVrrProfile`, `LiveTiming`, `CaptureAutoAdapt`, `HdmiBitstream`); widen if those targets should trigger on PRs.
- `docs/`: 278 absolute author-machine `E:/项目/Veyra/...` archive links remain in `INTEGRATION_2.2.2.md`, `PERF_DEEP_2026-11-30.md`, and `WORKLOG.md` (left untouched); 6 of the 10 BOM-updated `.ps1` scripts appear in historical `docs/UI_MIGRATION_SCOPE_BASELINE_2026-09-27.json` (whose hashes were already mismatched prior to Wave 3; left untouched).

### 3.6 Additional CI-Only Finding (`src/media/`, FFmpeg Absent Locally)
- **`src/media/FfmpegLog.cpp:50`** (`limiter()`): declares `static Limiter value; // intentionally never destroyed before late decoder threads exit`, yet as a function-local object static (unlike `Log.cpp:53`'s `new Logger`) it *is* destroyed during static teardown, risking mutex-destruction UB / UAF if a late FFmpeg worker thread logs at exit.
- **Proposed fix**: replace `static Limiter value;` with `static auto* const value = new Limiter(); return *value;` (and verify in the full Windows FFmpeg CI build).
