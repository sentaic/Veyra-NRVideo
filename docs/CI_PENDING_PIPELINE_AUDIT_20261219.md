# Veyra-NRVideo — Wave 3 Pipeline & Runtime Audit (Pending CI Validation)

- **Date:** 2026-12-19
- **Base commit:** `HEAD 18a3f19`
- **Audit type:** Wave 3 read-only architecture, latency, concurrency, and reliability audit (`veyra-pipe-audit`, swarm board `#191`, `#271`, `#275`)
- **Scope (`11` `src/` subdirectories):** `engine`, `pipeline`, `gfx`, `source`, `sink`, `virtualcam`, `moonlight`, `remoteplay`, `xbox`, `beauty`, `guidance`
- **Build status:** **NOT locally compiled or executed** — the audit host lacks Qt6, FFmpeg, DLSS/NGX, CUDA, NVOF, libdovi, and vendor GPU SDKs. **Apply and validate all patches in CI** (and unit/hardware tests where noted).
- **Exclusions & deduplication:**
  - Excludes `src/source/FastMjpegDecoder.cpp` and `src/{base,core,media,diagnostics,parity}/` (audited separately by `veyra-core-opt`, `#189`).
  - Excludes `shaders/`, `scripts/`, `.github/`, `docs/`, `src/ui/`, `qml/` (audited separately by `veyra-ui-shaders`, `#190`).
  - Excludes the 7 patches + unregistered `shaders/NrTemporalReduce.hlsl` already tracked in [`docs/CI_PENDING_PATCHES_20261219.md`](./CI_PENDING_PATCHES_20261219.md) (including `CaptureUploadFrame.h:162-165`, `apps/veyra-qml/main.cpp:134,1223-1229`, `CaptureCompressedDecoder.cpp:509,362-388`, `linux/obs/veyra-filter.c:94-97`, `CaptureCardSource.cpp:2009` / mutex-scope items, `PresentBlit.hlsl:98,151,156-157`, and `vcpkg.json:5-16` vs `.github/workflows/windows-build.yml:124-127`).

## Summary

| Severity | Count | Primary Categories |
| --- | ---: | --- |
| **P0** | 18 | Stack/heap UAF, double-free, 4.29B loop/OOM, 60 s hang, watchdog deadlock, D3D12 unbound root CBV / illegal READBACK barrier, post-trailer muxer write, NVENC in-flight teardown, null-jump detour hook, permanent audio silence |
| **P1** | 31 | `_environ` race vs 240 Hz `std::getenv`, IEC 61937 LE/BE endianness mismatch, CV/mutex & atomic races, partial-init resource/CUDA leaks, RTX 5070 direct shader-visible SRV write violation, COM refcount leaks, missing `UINT64_MAX` / `CreateEventW` null guards |
| **P2** | 14 | Uncalled COM double-`AddRef`, audio-thread alloc/deque overhead, unguarded throwing `std::filesystem`, pipe-drain deadlock on `>64 KiB` output, nested grace reset, `atexit` `ComPtr` |
| **Total** | **63** | All findings verified directly against `HEAD 18a3f19` |

## Permanent Invariants & Recommended Batching

Preserve these `AGENTS.md` invariants when applying patches:
- `src/gfx/PresentSink.cpp:1037` — keep downward-only, non-ratcheting `latchMs_`.
- `src/pipeline/VfgBackend.cpp:529-536` — keep 1.0 ms 4X mixed High-subframe yield.
- `include/veyra/pipeline/GpuPassUtils.h:6` — never write SRVs directly into shader-visible heaps (RTX 5070 workaround; see **P1-11**).
- `src/gfx/D3D12DeviceContext.cpp:284` — keep AMD DRED PageFault `FORCED_OFF`.

Batching notes:
- Apply **P0-7** and **P0-8** together (and coordinate with `PresentBlit.hlsl` Patch 6 in `CI_PENDING_PATCHES_20261219.md`).
- When applying **P1-2**, update `tests/unit/Iec61937ProbeTests.cpp:32` in lockstep if removing big-endian sync.
- **P0-6** and **P1-19** touch public headers (`include/veyra/source/MoonlightSessionSource.h`, `include/veyra/sink/WasapiAudioSink.h`); **P1-26** may change `Fsr4SrBackend::providerVersion()` if exported.

---

## P0 — Critical (18 Findings)

### P0-1. Stack use-after-return (UAF) in `keepaliveThread` on close/disconnect
- **Location:** `src/source/XboxSessionSource.cpp:278,460,1059,1070` and `src/source/XboxWebSource.cpp:285,567,1074,1094`
- **Root cause & symptom:** `const auto cancelled = [&] { ... p.desc.stopRequested ... };` captures `run()`'s stack-local reference `Impl& p = *session` by reference. `keepaliveThread` captures `cancelled` by value (retaining the dangling stack reference) and `close()` joins `owner_` (`L1059` / `L1074`) **before** `p.keepaliveThread` (`L1070` / `L1094`). On `p.ended == true`, `run()` also returns while `keepaliveThread` is still sleeping 200 ms or executing `keepalive()`. The next `cancelled()` evaluation reads a destroyed stack frame (crash / UB on teardown).
- **Minimal fix snippet** (both functions already declare `const auto session = p_.load();` right above):
```cpp
// src/source/XboxSessionSource.cpp:278 and src/source/XboxWebSource.cpp:285
const auto cancelled = [this, session] {
    return cancel_.load() || (session->desc.stopRequested && session->desc.stopRequested->load());
};

// src/source/XboxSessionSource.cpp:460
p.keepaliveThread = std::thread([this, session, cancelled, expiresAt = access.expiresAt]() mutable {
    auto& q = *session;

// src/source/XboxWebSource.cpp:567
p.keepaliveThread = std::thread([session, cancelled, expiresAt = access.expiresAt]() mutable {
    auto& p = *session;
```
- **CI / header caveat:** Standard C++20; `this` stays alive until `close()` finishes joining `keepaliveThread` (`L1070` / `L1094`).

### P0-2. `XboxWebSource::close()` notifies `stateCv` after `owner_.join()` (up to 60 s hang)
- **Location:** `src/source/XboxWebSource.cpp:522,1072-1087`
- **Root cause & symptom:** `run()` waits on `p.stateCv.wait_for(lock, std::chrono::seconds(60), ...)` (`L522`). `close()` sets `cancel_ = true` (`L1073`), calls `owner_.join()` (`L1074`), and only calls `p.stateCv.notify_all()` at `L1087`. Cancelling mid-connect blocks up to 60 s.
- **Minimal fix snippet:**
```cpp
// src/source/XboxWebSource.cpp:1072-1075
cancel_ = true;
if (const auto session = p_.load()) {
    { std::lock_guard lock(session->stateMutex); }
    session->stateCv.notify_all();
}
if (owner_.joinable()) owner_.join();
```
- **CI / header caveat:** No extra headers required.

### P0-3. Heap use-after-free on every duplicate RTP packet
- **Location:** `src/xbox/VideoLossRecovery.cpp:113,161-165`
- **Root cause & symptom:** `header` aliases `message->data()` (`std::shared_ptr<rtc::Message>`). At `L161`, `frame.packets.emplace(unwrapped, Packet{std::move(message), now}).second` constructs a temporary `Packet` holding the moved `shared_ptr` and immediately destroys it when `emplace` rejects a duplicate (`second == false`), freeing the `rtc::Message` if it was the sole owner. `L165` then reads `header->marker()`.
- **Minimal fix snippet:**
```cpp
// src/xbox/VideoLossRecovery.cpp:120 (before std::move(message))
const bool marker = header->marker() != 0;

// src/xbox/VideoLossRecovery.cpp:165
if (marker) frame.markerSeen = true;
```
- **CI / header caveat:** `libdatachannel` `RtpHeader` already included.

### P0-4. `uint32_t` underflow across RTP 16-bit sequence wrap (4.29B loop / ~8 GiB OOM & hang)
- **Location:** `src/xbox/VideoLossRecovery.cpp:24-36,60-68,170-179`
- **Root cause & symptom:** If a frame's first packet arrives at `seq = 1` (just after `65535 -> 0`), `frame.baseSeq = frame.baseRaw = 1`. An out-of-order `seq = 65535` yields `delta = -2`, wrapping `uint32_t(int64_t(1) - 2)` to `0xFFFFFFFFu` (sorted last in `std::map<uint32_t, Packet>`). The same underflow hits `frame.headSeq` at `L176` (`uint32_t(int64_t(unwrapped) - (delta - 1))`) when the frame starts right after wrap with `delta >= 2` (e.g., `prevSeq = 65534, seq = 1`). `sendNacks()` (`L62`) then loops `while (seq > expected)` ~4.29B times, inserting into `frame.requested` and `missing` until OOM/freeze. Additionally, `seq < expected` wrongly advances `expected` at `L67`.
- **Minimal fix snippet:**
```cpp
// src/xbox/VideoLossRecovery.cpp:26-29
frame.baseSeq = uint32_t(seq) + 0x10000u;
frame.baseRaw = seq;
frame.haveBase = true;
return frame.baseSeq;

// src/xbox/VideoLossRecovery.cpp:61-68
for (const auto& [seq, packet] : frame.packets) {
    if (seq < expected) continue;
    while (seq > expected && missing.size() < 256) {
        if (frame.requested.insert(expected).second || frame.nackRounds > 0)
            missing.push_back(uint16_t(expected));
        ++expected;
    }
    expected = seq + 1;
}
```
- **CI / header caveat:** Verified `L170-192` derives `frame.headSeq` strictly from `unwrapped` (intra-frame `delta` is signed 16-bit in `[-32768, 32767]`, so `0x10000u + delta` stays strictly positive in `[0x8000, 0x27FFF]` and `L176` `unwrapped - (delta - 1) >= 0x8001`).

### P0-5. Double-free / dangling `AVCodecParserContext*`
- **Location:** `src/sink/BitstreamAudio.cpp:175,408` (callers: `CaptureCardSource.cpp:2714`, `AverMediaAudioCarrier.cpp:56`)
- **Root cause & symptom:** `av_parser_close(parser)` takes a single pointer and does not null it. `Impl::close()` (`L175`) leaves `parser` dangling, causing a double-free on a failed reopen (`L297/302/308`) or `~Impl()` after `close()`. `reset()` (`L408`) also leaves `p.parser` dangling when `p.context == nullptr`.
- **Minimal fix snippet:**
```cpp
// src/sink/BitstreamAudio.cpp:175
if (parser != nullptr) { av_parser_close(parser); parser = nullptr; }

// src/sink/BitstreamAudio.cpp:408
if (p.parser != nullptr) { av_parser_close(p.parser); p.parser = nullptr; }
```
- **CI / header caveat:** FFmpeg `<libavcodec/avcodec.h>` already included.

### P0-6. `LiStartConnection`/`LiStopConnection` race + unsynchronized `unique_ptr<Impl> p_` & `hardwareActive()`
- **Location:** `src/source/MoonlightSessionSource.cpp:543,560,723,769,783-812,821-839,865-944`
- **Root cause & symptom:**
  1. `L723` writes `p_->streaming = true` **outside** `p_->libMutex`, while `close()` (`L791-796`) checks/clears `p_->streaming` under `libMutex` **before** `owner_.join()` (`L798`). If `close()` runs between `LiStartConnection() == 0` (`L696`) and `L723`, `wasStreaming` is `false`, `LiStopConnection()` is never called, and `moonlight-common-c` threads keep firing callbacks into torn-down state.
  2. `L560` replaces plain `std::unique_ptr<Impl> p_` without locking while `EngineController::snapshot()` (UI thread) calls `stats()` (`L821`), as well as `videoPresented()` (`L769`) and input methods (`L866+`).
  3. `L827` reads plain `bool` `p_->decoder.hardwareActive()` concurrently with `decodeLoop` (compare `XboxSessionSource.cpp:147`).
- **Minimal fix snippet:** Mirror `XboxSessionSource`: change `p_` in `include/veyra/source/MoonlightSessionSource.h` to `std::atomic<std::shared_ptr<Impl>>` (snapshot `const auto s = p_.load(); if (!s) return ...;` in all readers/callbacks); publish `std::atomic<bool> hardwareDecodeStatus{false}` from `decodeLoop` and read it at `L827`; guard `L723` under `libMutex`:
```cpp
// src/source/MoonlightSessionSource.cpp:723 (using local `s = p_.load()`)
bool aborted = false;
{
    std::lock_guard lib(s->libMutex);
    aborted = cancel_.load();
    if (!aborted) s->streaming = true;
}
if (aborted) { LiStopConnection(); return; }
```
- **CI / header caveat:** Requires C++20 `std::atomic<std::shared_ptr<T>>` (already used by `XboxSessionSource` and `XboxWebSource` on MSVC/CI) and a matching header update in `include/veyra/source/MoonlightSessionSource.h`.

### P0-7. Unbound D3D12 root CBV slot 2 (`b1` `DoviExpansionTable`) after root-signature switch
- **Location:** `src/engine/VideoPresenter.cpp:1009-1035` (compare `L806`; `include/veyra/engine/FullscreenFrameStats.h:61`, `include/veyra/pipeline/GpuPassUtils.h:432`, `shaders/PresentBlit.hlsl:40`)
- **Root cause & symptom:** `FullscreenFrameStats::draw()` binds its own 2-parameter root signature (`L867`, `L1016`), invalidating graphics root bindings. Both `L1009-1015` (UI blit) and `L1029-1033` (hudless blit) rebind `pass_.rootSig` and slots 0–1 only, omitting slot 2 (`b1`). Causes a D3D12 validation error / GPU page fault when XeSS + exclusion UI + fullscreen FPS stats + Dolby Vision expansion are active.
- **Minimal fix snippet** (insert immediately after `SetGraphicsRoot32BitConstants` at `L1011` and `L1030`, matching `L806`):
```cpp
if(doviTable_)list->SetGraphicsRootConstantBufferView(2,doviTable_->GetGPUVirtualAddress()+UINT64(doviTableBound_)*kDoviTableSlotBytes);
```
*(Also verify whether `uiDims[2]` at `L1010` should exclude bit `1024` if flag `256` does not already bypass `DoviExpand` in `PresentBlit.hlsl`.)*
- **CI / header caveat:** D3D12 headers already included.

### P0-8. Dolby Vision highlight expansion flag bit `1024` never set
- **Location:** `src/engine/VideoPresenter.cpp:742` (vs `shaders/PresentBlit.hlsl:457`)
- **Root cause & symptom:** `PresentBlit.hlsl:457` gates `DoviExpand` on `(flags & 1024) && extras.z > 0.5`. `VideoPresenter.cpp:742` never adds `1024.0f` to `mainFlags` (max bit is `512`), while `L581-594`, `L771`, and `L780-782` still upload the LUT, disable `fastCopy1to1`, and inflate `framePeak += doviLiftNits` — distorting the tone-map roll-off knee while delivering zero highlight lift.
- **Minimal fix snippet** (pair with **P0-7**; `doviExpansionActive` is already in scope at `L592`):
```cpp
// src/engine/VideoPresenter.cpp:742
mainFlags=samplingFlags+curveFlag+(curveFlag&&graph.hdr10Output()?36.0f:0.0f)+ditherFlag+(doviExpansionActive?1024.0f:0.0f);
```
- **CI / header caveat:** Coordinate with `PresentBlit.hlsl` Patch 6 in `docs/CI_PENDING_PATCHES_20261219.md`.

### P0-9. Export writes packets after `av_write_trailer(mux)` on device-lost (plus up to 10 s/slot stall on hang)
- **Location:** `src/sink/NvencD3D12Encoder.cpp:36,183` and `src/engine/VideoExportJob.cpp:235,399-413`
- **Root cause & symptom:** On `deviceLost`, `VideoExportJob.cpp:405` calls `av_write_trailer(mux)` and `break`s. `EncoderCloser` (`L235`) runs `NvencD3D12Encoder::close()` (`L183`) -> `finish()` -> `drain()`. On a removed device, `fence->GetCompletedValue()` returns `UINT64_MAX`, so `UINT64_MAX < s.value` is `false`; `drain()` skips waiting, locks the bitstream, and invokes `writer` -> `av_interleaved_write_frame(mux, pkt)` **after** `av_write_trailer` (UB / corrupt `.partial`). On a hung (not yet removed) GPU, `close()` blocks `drainTimeoutMs` (10 s) per pending slot on cancel.
- **Minimal fix snippet:** In `VideoExportJob.cpp`, add `bool trailerWritten = false;`, set `trailerWritten = true;` inside `L405`'s `av_write_trailer(mux) >= 0` branch, and at the start of `writer` (before `L230`) add `if(trailerWritten||deviceLost||cancel)return false;`. In `NvencD3D12Encoder.cpp`:
```cpp
// src/sink/NvencD3D12Encoder.cpp:36 (inside drain)
const uint64_t done=fence->GetCompletedValue();
if(done==UINT64_MAX)return false;
if(done<s.value){if(FAILED(fence->SetEventOnCompletion(s.value,event))||WaitForSingleObject(event,drainTimeoutMs)!=WAIT_OBJECT_0)return false;}

// src/sink/NvencD3D12Encoder.cpp:183 (inside close, before finish())
const bool lost=(p.ctx&&FAILED(p.ctx->device()->GetDeviceRemovedReason()))||(p.fence&&p.fence->GetCompletedValue()==UINT64_MAX);
if(!lost)finish();
```
- **CI / header caveat:** NVENC 13.0 ABI (`static_assert` at `L13`), D3D12, and FFmpeg headers unchanged.

### P0-10. `NvencLiveEncoder::close()` unmaps/unregisters D3D12 resources while NVENC is in-flight
- **Location:** `src/sink/NvencLiveEncoder.cpp:246-265`
- **Root cause & symptom:** `close()` immediately calls `nvEncUnmapInputResource`, `nvEncUnregisterResource`, and `nvEncDestroyEncoder` without waiting on `p.fence` for pending outputs — causing driver UAF / TDR on rapid stop or abort. It also leaves `p.submitted`, `p.completed`, and `p.signal` stale if reused.
- **Minimal fix snippet:**
```cpp
// src/sink/NvencLiveEncoder.cpp:251 (before unmap loop)
uint64_t maxPending=0;
for(const auto& out:p.outputs)if(out.pending)maxPending=std::max(maxPending,out.value);
if(maxPending&&p.fence&&p.event){
    const uint64_t done=p.fence->GetCompletedValue();
    if(done!=UINT64_MAX&&done<maxPending&&SUCCEEDED(p.fence->SetEventOnCompletion(maxPending,p.event)))
        WaitForSingleObject(p.event,2000);
}

// src/sink/NvencLiveEncoder.cpp:261 (after p.inputs.clear())
p.submitted=p.completed=p.signal=0;
```
- **CI / header caveat:** Ensure `<algorithm>` is included.

### P0-11. `XessPacing` publishes `s.native` after `hook.install()` (null jump) + non-atomic hook state
- **Location:** `src/gfx/XessPacing.cpp:65-71,198-212,289-331,404-412,430-448`
- **Root cause & symptom:** `s.hook.install()` (`L404`) patches the live thunk **before** `s.native` is assigned (`L411`, unlike `timestampNative` at `L414-415`); a concurrent `Present` entering `detour()` jumps through `nullptr`. `installed`, `native`, `timestampNative`, `sched`, and `ringSnapshot` are plain non-atomic fields cleared in `release()` (`L434-440`) without draining in-flight calls; `L198`/`L212` double-read `s.sched`; `L446-447` reads stats outside `s.statsMutex`.
- **Minimal fix snippet:**
  - Change `installed`, `native`, `timestampNative`, `sched`, and `ringSnapshot` to `std::atomic<...>`.
  - Pre-store fallback before `L404`:
```cpp
// src/gfx/XessPacing.cpp:404
s.native.store(reinterpret_cast<PresentFn>(base + kNativePresentRva), std::memory_order_release);
auto status = s.hook.install(base + kPresentThunkRva, reinterpret_cast<void*>(&detour), 11);
if (!status.installed) {
    s.native.store(nullptr, std::memory_order_release);
    ...
}
if (status.trampoline != nullptr)
    s.native.store(reinterpret_cast<PresentFn>(status.trampoline), std::memory_order_release);
s.installed.store(true, std::memory_order_release);
```
  - Load `sched` once into a local per call; track `std::atomic<uint32_t> inFlight{0}` incremented/decremented in `detour()` and drained (bounded yield loop) in `release()` after `hook.remove()` before clearing `native`; move `L446-447` inside `s.statsMutex`.
- **CI / header caveat:** `<atomic>` already included; no XeSS SDK changes.

### P0-12. Delayed WASAPI audio anchor rejects negative AAC priming PTS (permanent silence)
- **Location:** `src/sink/WasapiAudioSink.cpp:1542` (compare startup `L1394-1398`)
- **Root cause & symptom:** The delayed-anchor branch for shared network sessions checks `bufferedMs() >= kAudioLowWatermarkMs && headPtsMs() >= 0.0`, unlike startup (`L1394-1398`) which checks `std::isfinite(firstPts)`. Streams with negative AAC priming PTS fail the check; once `bufferedMs() >= kAudioHighWatermarkMs`, decoding pauses and audio remains permanently silent.
- **Minimal fix snippet:**
```cpp
// src/sink/WasapiAudioSink.cpp:1542
if (bufferedMs() >= kAudioLowWatermarkMs && std::isfinite(headPtsMs())) {
```
- **CI / header caveat:** `<cmath>` already included.

### P0-13. `EndpointNotifier` UAF / data race during `UnregisterEndpointNotificationCallback`
- **Location:** `src/sink/WasapiAudioSink.cpp:891-938`
- **Root cause & symptom:** `EndpointNotifier` stores raw `AudioRenderer* owner` and reads non-atomic `std::wstring` `owner->deviceId_` and `owner->preferredId_` on MMDevAPI callback threads. `UnregisterEndpointNotificationCallback` (`L936`) does not drain in-flight callbacks before `AudioRenderer` is torn down or reopened.
- **Minimal fix snippet:** Add `std::mutex mu; bool detached = false; std::wstring deviceId, preferredId;` to `EndpointNotifier` (updated under `mu` whenever `deviceId_`/`preferredId_` change). In every `IMMNotificationClient` override (`L903-926`):
```cpp
std::lock_guard lock(mu);
if (detached || !owner) return S_OK;
```
In `unregisterEndpointNotification()` (`L934-938`):
```cpp
if (!notifier_) return;
{
    std::lock_guard lock(notifier_->mu);
    notifier_->detached = true;
    notifier_->owner = nullptr;
}
if (enum_) enum_->UnregisterEndpointNotificationCallback(notifier_);
notifier_->Release();
notifier_ = nullptr;
```
- **CI / header caveat:** `<mutex>` already included.

### P0-14. Uninitialized `SwrContext*` retained when `swr_init` fails
- **Location:** `src/sink/WasapiAudioSink.cpp:475-482` (and `L1023`; compare `BitstreamAudio.cpp:223`)
- **Root cause & symptom:** Missing `swr_free(&swr_)` before `return;` when `swr_init(swr_) < 0`. The next frame sees `swr_ != nullptr` and calls `swr_get_delay`/`swr_convert` on an uninitialized context.
- **Minimal fix snippet:**
```cpp
// src/sink/WasapiAudioSink.cpp:479-482 (apply identically at L1023)
if (result < 0 || swr_ == nullptr || swr_init(swr_) < 0) {
    swr_free(&swr_);
    log::error("audio", "resampler initialization failed");
    return;
}
```
- **CI / header caveat:** FFmpeg `<libswresample/swresample.h>` already included (`swr_free` accepts pointer to `nullptr`).

### P0-15. `CloseHandle(frameEvent)` races with free-threaded WinRT `FrameArrived` callback
- **Location:** `src/source/ScreenCaptureSource.cpp:279,455-456,574-577`
- **Root cause & symptom:** `CreateFreeThreaded` captures raw `HANDLE ev = p.frameEvent`. Revoking `arrivedToken` (`L574`) and calling `pool.Close()` (`L576`) do not drain an in-flight WinRT callback before `CloseHandle(p_->frameEvent)` (`L577`), risking `SetEvent` on a closed or recycled handle.
- **Minimal fix snippet:** Add `struct EventGate { std::mutex m; HANDLE h = nullptr; }; std::shared_ptr<EventGate> frameEventGate;` to `Impl`:
```cpp
// src/source/ScreenCaptureSource.cpp:455-456
p.frameEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
if (p.frameEvent) {
    p.frameEventGate = std::make_shared<EventGate>();
    p.frameEventGate->h = p.frameEvent;
    p.arrivedToken = p.pool.FrameArrived([gate = p.frameEventGate](auto&&, auto&&) {
        std::lock_guard lock(gate->m);
        if (gate->h) SetEvent(gate->h);
    });
}

// src/source/ScreenCaptureSource.cpp:577
if (p_->frameEventGate) {
    std::lock_guard lock(p_->frameEventGate->m);
    if (p_->frameEventGate->h) { CloseHandle(p_->frameEventGate->h); p_->frameEventGate->h = nullptr; }
    p_->frameEventGate.reset();
}
p_->frameEvent = nullptr;
```
- **CI / header caveat:** `<mutex>`/`<memory>` only; WinRT ABI unchanged.

### P0-16. Illegal D3D12 transition barrier on `READBACK` heap resources
- **Location:** `src/sink/MfVideoEncoder.cpp:648-649` (with `include/veyra/pipeline/GpuPassUtils.h:74-77`)
- **Root cause & symptom:** `yRead_` and `uvRead_` are `D3D12_HEAP_TYPE_READBACK` buffers (permanently in `D3D12_RESOURCE_STATE_COPY_DEST`). Calling `states_.transition(..., D3D12_RESOURCE_STATE_COPY_DEST)` emits an illegal `COMMON -> COPY_DEST` barrier on first encode.
- **Minimal fix snippet:** Delete lines `648-649`:
```cpp
// Remove from src/sink/MfVideoEncoder.cpp:648-649:
// states_.transition(list,yRead_.Get(),D3D12_RESOURCE_STATE_COPY_DEST);
// states_.transition(list,uvRead_.Get(),D3D12_RESOURCE_STATE_COPY_DEST);
```
- **CI / header caveat:** None.

### P0-17. `RtlLookupFunctionEntry` called while target thread is suspended (deadlock)
- **Location:** `src/engine/EngineWatchdog.cpp:54-83`
- **Root cause & symptom:** `RtlLookupFunctionEntry` acquires the process-wide inverted function table lock while the engine thread is suspended via `SuspendThread`. If the engine thread stalled inside `LoadLibrary` or the unwinder holding that lock, the watchdog deadlocks and leaves the engine thread permanently suspended.
- **Minimal fix snippet:** While the target thread is suspended, capture only `CONTEXT` (`Rip`/`Rsp`) and a tiny bounded raw stack copy into a preallocated stack buffer (no `RtlLookupFunctionEntry`, heap allocation, or logging), call `ResumeThread` immediately, and then resolve/symbolize after resuming.
- **CI / header caveat:** Win32/DbgHelp headers unchanged.

### P0-18. `PresentSink::waitForQueueIdle()` misses device-lost/stale wakeup; unbackoffed 5 s resize stall; re-init leaks
- **Location:** `src/gfx/PresentSink.cpp:537-558,723,817,1170-1209`
- **Root cause & symptom:**
  1. `L1183` calls raw `WaitForSingleObject(idleEvent_, 5000)` instead of `detail::waitForFenceEvent` (`src/gfx/FenceEventWait.h:9`, which returns `DWORD` and checks `UINT64_MAX`, `GetDeviceRemovedReason()` every 25 ms, `completed >= target`, and stale auto-reset wakeups).
  2. `resize()` (`L1209`) returns on `!waitForQueueIdle()` without incrementing `resizeFailures_` / updating `lastResizeFailureMs_`, repeating 5 s stalls every frame.
  3. `resize()` (`L1200`) and `present()` (`L817`) omit `!swapChain_` null guards.
  4. `initialize()` (`L537`) does not release/reset prior `latencyHandle_`, `idleFence_`, `idleFenceValue_`, or `resizeFailures_` on re-init.
- **Minimal fix snippet:**
```cpp
// src/gfx/PresentSink.cpp (add after <d3d12sdklayers.h>)
#include "FenceEventWait.h"

// src/gfx/PresentSink.cpp:540 (start of initialize)
if (latencyHandle_) { CloseHandle(latencyHandle_); latencyHandle_ = nullptr; }
idleFence_.Reset();
idleFenceValue_ = 0;
resizeFailures_ = 0;
lastResizeFailureMs_ = 0;

// src/gfx/PresentSink.cpp:825 (inside present)
if (!swapChain_) { status = Status::WindowFailure; return false; }

// src/gfx/PresentSink.cpp:1183 (inside waitForQueueIdle)
const DWORD result = detail::waitForFenceEvent(device_, idleFence_.Get(), idleEvent_, target, 5000);

// src/gfx/PresentSink.cpp:1202 & 1209 (inside resize)
if (!swapChain_ || width == 0 || height == 0) return;
...
if (!waitForQueueIdle()) { ++resizeFailures_; lastResizeFailureMs_ = GetTickCount64(); return; }
```
- **CI / header caveat:** Verified `src/gfx/FenceEventWait.h` is a sibling of `PresentSink.cpp`, declares `veyra::gfx::detail::waitForFenceEvent`, returns `DWORD` (`WAIT_OBJECT_0` / `WAIT_TIMEOUT` / `WAIT_FAILED`), and is not yet included by `PresentSink.cpp`.

---

## P1 — High-Impact Bugs (31 Findings)

### P1-1. CRT `_environ` race (`_putenv_s`) vs uncached per-frame `std::getenv`
- **Location:** `src/pipeline/VfgBackend.cpp:59-67` vs `src/engine/VideoPresenter.cpp:564`, `src/pipeline/LmxxfNrBackend.cpp:163`, `src/source/MediaFileSource.cpp:721,744,775,783,1431,1564,1588`
- **Root cause & symptom:** `setVfgRuntimeEnv` mutates `_environ` via `_putenv_s` and `ucrtbase!_putenv_s` while engine/decode threads call uncached `std::getenv` every frame (up to 240 Hz), risking a data race / dangling pointer and CRT lock contention. (Compare `MediaFileSource.cpp:45,1811` and `VideoPresenter.cpp:602`, which already cache.)
- **Minimal fix snippet:** Replace each hot-path call with `static const bool flag = std::getenv("...") != nullptr;` (or `GetEnvironmentVariableW` if meant to toggle at runtime).
- **CI / header caveat:** `<cstdlib>` already included.

### P1-2. IEC 61937 LE/BE endianness mismatch, missing `dataType & 0x1F`, and missing payload word byte-swap
- **Location:** `src/sink/BitstreamAudio.cpp:32,80-91,106,110-112,183-202` (vs `src/source/AverMediaAudioCarrier.cpp:10,61`, `src/sink/Iec61937Burst.cpp:8,24-27`, `src/source/CaptureCardSource.cpp:2742,2745`)
- **Root cause & symptom:** `kIecSync` is big-endian `{0xF8, 0x72, 0x4E, 0x1F}`, yet `Pc`/`Pd` (`L110-111`, `L191`) are read little-endian. At `CaptureCardSource.cpp:2742` vs `2745`, the **exact same** Windows 16-bit LE IEC 61937 buffer is handed to `AverMediaAudioCarrier` (matches `{0x72, 0xF8, 0x1F, 0x4E}` and byte-swaps 16-bit payload words) and `BitstreamDecoder` (matches BE sync, never byte-swaps payload words, and at `L186-190` dumps raw burst headers + zero padding directly to `out` on mismatch). `classifyIec61937DataType` (`L81`) also omits `& 0x1Fu`, rejecting valid bursts whose `Pc` bits 5–15 are non-zero.
- **Minimal fix snippet:** Accept `{0x72, 0xF8, 0x1F, 0x4E}` (LE) alongside `{0xF8, 0x72, 0x4E, 0x1F}` (BE, reading `Pc`/`Pd` in matching byte order), byte-swap 16-bit payload words when LE (as in `AverMediaAudioCarrier.cpp:61`), and change `L81`:
```cpp
// src/sink/BitstreamAudio.cpp:81
switch (dataType & 0x1Fu) {
```
- **CI / header caveat:** `tests/unit/Iec61937ProbeTests.cpp:32` currently emits `{0xF8, 0x72, 0x4E, 0x1F}` — update it in lockstep if removing BE sync. Its unknown-type check `0x42` stays rejected (`0x42 & 0x1Fu == 0x02`). Also note E-AC-3 (`0x15`), DTS-HD (`0x11`), and TrueHD (`0x16`) report `Pd` in bytes rather than bits in IEC 61937-5/6/9 (verify before enabling IEC unwrap on those types).

### P1-3. `WebRtcSession` `changed_` CV notified under wrong mutex
- **Location:** `src/xbox/WebRtcSession.cpp:180-191,278,334,341,400,557`
- **Root cause & symptom:** Waiters (`L278,334,341`) lock `mutex_`, while notifiers mutate `connected_`/`failed_`/`handshakeDone_` and invoke `changed_.notify_all()` under `gate_->mutex` — causing a lost-wakeup race (8–20 s `start()` or 10 s `waitReady()` hang). *(Note: `gate_->mutex` is `std::recursive_mutex` per `WebRtcSession.h:123`, so `controlOnly` is not a self-deadlock.)*
- **Minimal fix snippet:** Around each state transition/notification (preserving acyclic `gate_->mutex -> mutex_` order):
```cpp
{
    std::lock_guard<std::mutex> lock(mutex_);
    // update connected_ / failed_ / handshakeDone_
}
changed_.notify_all();
```
- **CI / header caveat:** None.

### P1-4. `WebView2Host` non-atomic `threadId` & lost `kQuitMessage` deadlock in `stop()`
- **Location:** `src/xbox/WebView2Host.cpp:99-107,169,187,287-288,414-418,460-468,519-532`
- **Root cause & symptom:** Plain `DWORD threadId` is written (`L414`) **before** `PeekMessageW` (`L418`) creates the thread's message queue, and read unsynchronized in `post()` (`L187`) and `stop()` (`L528`). If `stop()` posts `kQuitMessage` before `L418` (or while `threadId == 0` / inside a modal loop), `GetMessageW` (`L468`) blocks forever and `staThread_.join()` hangs. Also `findPlayerBundle()` (`L99-107`) has unsynchronized `static` bool/string, and `L287-288` swaps with an empty `unit` (forcing a fresh `std::vector` allocation every frame despite the comment).
- **Minimal fix snippet:** Make `threadId` `std::atomic<DWORD>{0}`; call `PeekMessageW` **before** `threadId.store(GetCurrentThreadId(), std::memory_order_release)`; check `closing` under `cmdMutex` before entering `GetMessageW`; guard `closing` + retry `PostThreadMessageW` (or wake via a ready signal) in `stop()`.
- **CI / header caveat:** WebView2 SDK unchanged.

### P1-5. `RemotePlaySessionSource` leaves `owner_` `jthread` running unjoined on `RP_IN_USE` / cancel
- **Location:** `src/source/RemotePlaySessionSource.cpp:67-74,115-116`
- **Root cause & symptom:** Returning `false` on `RP_IN_USE` startup retry or cancel leaves the background `owner_` thread running unjoined until destruction (caller treats `connect()` as failed while the 10/20/40 s backoff keeps retrying or leaks a live thread).
- **Minimal fix snippet:** Request stop and join `owner_` via `close()` before returning `false` on cancel/failure (or keep waiting while retryable when not cancelled).
- **CI / header caveat:** None.

### P1-6. `ChiakiBackend` data race on `p_->lastMotion`
- **Location:** `src/remoteplay/ChiakiBackend.cpp:510-518,544`
- **Root cause & symptom:** `submitController()` (`controllerSender` thread) reads/writes plain `uint64_t lastMotion` under `controllerMutex_`, while `takeFeedback()` (owner thread) writes `p_->lastMotion = 0` under `feedbackMutex`.
- **Minimal fix snippet:** Change `lastMotion` to `std::atomic<uint64_t>{0}` (or synchronize both accesses under one mutex).
- **CI / header caveat:** Chiaki headers unchanged.

### P1-7. `XboxWebSource` data race on `p.gsToken`
- **Location:** `src/source/XboxWebSource.cpp:294-300,455,544`
- **Root cause & symptom:** `signalThread` and `run()` can both trigger 401/403 `tokenRefresh` and read/write `p.gsToken` concurrently before `L563` clears the refresh callback.
- **Minimal fix snippet:** Guard `p.gsToken` (and `StreamApi`'s token updates) with a dedicated `std::mutex` inside the `tokenRefresh` lambda / `StreamApi`.
- **CI / header caveat:** None.

### P1-8. `AverMediaAudioSwitch` placement-new double-construction & skipped `SetVendorSdk` on retry
- **Location:** `src/source/AverMediaAudioSwitch.cpp:550-565,581-587`
- **Root cause & symptom:** `L559` sets `sdkConstructed = true`; `L561` returns `false` while `sdkReady == false`. The next `apply()` invokes placement-new `vendorCtor` over already-live `sdkStorage` without calling `vendorDtor`. Similarly, `SetVendorSdk` failure (`L583`) leaves `openerConstructed = true`, skipping `SetVendorSdk` on retry.
- **Minimal fix snippet:** On `L561` failure, call `vendorDtor` and reset `sdkConstructed = false` (or guard `vendorCtor` with `if (!sdkConstructed)`). At `L583`, track `bool vendorSdkBound = false;` separately from `openerConstructed`.
- **CI / header caveat:** None.

### P1-9. `ElgatoHdrControl` breaks after first `KSNODETYPE_DEV_SPECIFIC` node; stale `restore_`
- **Location:** `src/source/ElgatoHdrControl.cpp:126-144,159-166`
- **Root cause & symptom:** `break` executes after the first `KSNODETYPE_DEV_SPECIFIC` node even when `readElgato4kxHdrPacket` returns `false` (missing the HDR extension unit on multi-XU cards). Calling `configure()` twice without resetting `restore_` lets the destructor restore filter 1's tonemap onto filter 2.
- **Minimal fix snippet:** Move `break;` inside the `if (readElgato4kxHdrPacket(...))` block (`L162`), and clear/restore prior `restore_` at the start of `configure()`.
- **CI / header caveat:** None.

### P1-10. `moonlight/Http.cpp` ignores `overall.infinite` on multi-address timeout
- **Location:** `src/moonlight/Http.cpp:105` (caller: `src/moonlight/Pairing.cpp:60`)
- **Root cause & symptom:** Pairing Stage 1 passes `timeoutMs = 0` (`overall.infinite = true`, `deadline = now()`). On dual-stack hosts, if the first candidate (e.g., unreachable IPv6) hits the 3 s per-candidate cap, `Clock::now() < overall.deadline` is `false` and pairing aborts instead of trying IPv4.
- **Minimal fix snippet:**
```cpp
// src/moonlight/Http.cpp:105
(overall.infinite || Clock::now() < overall.deadline)
```
- **CI / header caveat:** None.

### P1-11. `FaceMeshGpu` / `YuNetGpu` direct shader-visible SRVs, missing `UINT64_MAX` / `CreateEventW` null checks, and 40+ global UAV barriers
- **Location:** `src/beauty/FaceMeshGpu.cpp:79-84,458,470-478`, `src/beauty/YuNetGpu.cpp:427,430-435,529,536,580,621,663,671`, `src/beauty/FaceTracker.cpp:102-104`
- **Root cause & symptom:** Direct `CreateShaderResourceView` calls into shader-visible heaps violate the RTX 5070 invariant (`GpuPassUtils.h:6`, `FaceTracker.cpp:70`). Missing `CreateEventW` null checks pass `NULL` to `SetEventOnCompletion` (blocks synchronously forever on a hung GPU); missing `UINT64_MAX` checks skip device-removed bailout. `FaceTracker.cpp:102-104` retains initialized `mesh_` VRAM if `shapesClear_` allocation fails. `YuNetGpu.cpp:580,621,663,671` emits global `pResource = nullptr` UAV barriers after every layer (~40+ full-GPU flushes/frame, plus duplicate at `L671`).
- **Minimal fix snippet:** Stage SRVs via `DescriptorStager`; check `if (!event) return false;` and `fence->GetCompletedValue() == UINT64_MAX`; call `mesh_.shutdown()` when `shapesClear_` fails; specify the concrete written buffer in `YuNetGpu` UAV barriers and drop the duplicate at `L671`.
- **CI / header caveat:** D3D12 headers unchanged.

### P1-12. `GpuDisOpticalFlow` & `AmdOpticalFlow` partial-init state & barrier leak
- **Location:** `src/guidance/GpuDisOpticalFlow.cpp:31-47,52,90` and `src/guidance/AmdOpticalFlow.cpp:33-39`
- **Root cause & symptom:** `GpuDisOpticalFlow::initialize()` leaves `p.provider` non-null without a `ready` flag on partial failure; `L90` early return leaves `lumaPair` in `NON_PIXEL_SHADER_RESOURCE` while the next call's fresh `StateTracker` assumes `COMMON`. `AmdOpticalFlow` leaves `p.created = true` without destroying `p.context` on `flow`/`scd` failure, blocking re-init.
- **Minimal fix snippet:** Reset `p.provider` on failure (or gate on `bool ready = false;`), transition `lumaPair` back to `COMMON` before `L90` returns; destroy `p.context` and reset `p.created = false` on failure in `AmdOpticalFlow`.
- **CI / header caveat:** None.

### P1-13. `VfxSrBackend` partial-init CUDA leak & stale `ready` on `queue->Wait` failure
- **Location:** `src/pipeline/VfxSrBackend.cpp:163-240,290`
- **Root cause & symptom:** Lacks an `InitGuard` (compare `VfgBackend.cpp:622`): partial `initialize()` failure retains the CUDA primary context ref, stream, effect, and shared buffers until `shutdown()`. `run()` (`L290`) leaves `p.ready = true` when `queue->Wait` fails.
- **Minimal fix snippet:** Add an RAII `InitGuard` that calls `shutdown()` unless dismissed on success; set `p.ready = false;` before returning `false` at `L290`.
- **CI / header caveat:** CUDA / NVIDIA Video Effects headers unchanged.

### P1-14. `Rdna3NrBackend` leaked handles/child & reused fence sequence; `Rdna3NrWorker` `UINT64_MAX` warmup
- **Location:** `src/pipeline/Rdna3NrBackend.cpp:258,269,298,304,308,446,487-488` and `src/pipeline/Rdna3NrWorker.cpp:35,163`
- **Root cause & symptom:** `start()` failure paths omit `close()` (leaking handles/child process). `enqueue()` failure causes `close()` to reuse a `producer` fence sequence (`s.queued + 1 == s.sequence`). `Rdna3NrWorker::waitCpu` treats `UINT64_MAX` (device removed) as warmup success.
- **Minimal fix snippet:** Call `close()` on `start()` failure; in `close()`, pick `std::max(s.queued, s.sequence) + 1` (or bump `s.sequence` only after `Signal` succeeds); return `false` when `GetCompletedValue() == UINT64_MAX` in `waitCpu`.
- **CI / header caveat:** None.

### P1-15. `VirtualCamera` missing `gpuDone` null check (100% CPU busy-spin) & unreset fence
- **Location:** `src/engine/VirtualCamera.cpp:163,282,328,383` (compare `ScreenTextCapture.cpp:493`)
- **Root cause & symptom:** If `CreateEventW` returns `nullptr`, `WaitForMultipleObjects` returns `WAIT_FAILED` in a tight 100% CPU loop. `L282` skips `b.fence.Reset()` on `deviceLost`.
- **Minimal fix snippet:** Return `false` if `!b.gpuDone` (and break on `WAIT_FAILED`); unconditionally call `b.fence.Reset()` during cleanup even when `deviceLost`.
- **CI / header caveat:** None.

### P1-16. `ScreenTextCapture` detached OCR worker skips fence drain; reused auto-reset event
- **Location:** `src/engine/ScreenTextCapture.cpp:454-478`
- **Root cause & symptom:** On the 8 s timeout, the detached OCR worker skips readback fence drain; the reused auto-reset `event` (`L473`) can produce a stale wakeup when timed-out slot 0 completes during slot 1's wait.
- **Minimal fix snippet:** Use a per-slot event (or verify `fence->GetCompletedValue() >= slotFence` and `!= UINT64_MAX` via `detail::waitForFenceEvent`) and keep the readback resource alive via `shared_ptr` / drain on shutdown.
- **CI / header caveat:** None.

### P1-17. `EngineController` unconditional `CoUninitialize()` on `RPC_E_CHANGED_MODE`
- **Location:** `src/engine/EngineController.cpp:790,1000,6659` (compare `L288,300` in the same file)
- **Root cause & symptom:** Both the `exportVideo` lambda (`L790`) and `run()` (`L1000`/`L6659`) discard `CoInitializeEx`'s `HRESULT` and call `CoUninitialize()` unconditionally, corrupting the thread's COM reference count if `RPC_E_CHANGED_MODE` is returned.
- **Minimal fix snippet:**
```cpp
const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
// ...
if (SUCCEEDED(com)) CoUninitialize();
```
- **CI / header caveat:** `<objbase.h>` already included.

### P1-18. `BitstreamAudioSink` `IMMDevice` COM refcount leak on every successful `open()`
- **Location:** `src/sink/BitstreamAudioSink.cpp:26,131-132,188,194-199,218,248-252,284`
- **Root cause & symptom:** `tryEndpoint` calls `AddRef()`, and callers skip `Release()` when `opened == true` (leaking 1 `IMMDevice` per open). Failure path also leaks `enumerator`; `VT_LPWSTR` lacks a `pwszVal != nullptr` guard; `write()` loops with unbounded retries; endpoint name truncates `wchar_t -> char`.
- **Minimal fix snippet:** Always `Release()` the caller's `IMMDevice` (prefer `ComPtr` for both `device` and `enumerator`), guard `&& v.pwszVal`, and bound `write()` retries.
- **CI / header caveat:** None.

### P1-19. `WasapiAudioSink` non-atomic `damagedAudioRuns_` / `readRetryingSince_` & `fmt_` leak
- **Location:** `include/veyra/sink/WasapiAudioSink.h:228,265` and `src/sink/WasapiAudioSink.cpp:56,108,339,345,632,676-679,691,704,722`
- **Root cause & symptom:** Data races between `reader_` and `thread_` on both fields; calling `open()` without `closeAll()` leaks the previous `fmt_` (`CoTaskMemFree`).
- **Minimal fix snippet:** Make both fields `std::atomic` (store `readRetryingSince_` as `int64_t` `steady_clock::rep`); call `CoTaskMemFree(fmt_); fmt_ = nullptr;` before reassigning in `open()`.
- **CI / header caveat:** Requires header change in `include/veyra/sink/WasapiAudioSink.h`.

### P1-20. `MfVideoEncoder` error masking, `UINT64_MAX`, `ShutdownObject`, and `fpsDen_` overflow
- **Location:** `src/sink/MfVideoEncoder.cpp:297-298,327,401,422,544-545,668,699,828`
- **Root cause & symptom:** `L544-545` returns `true` when `GetTotalLength` fails (because `length` remains `0`). Fallback output/input media type at index 0 skips the `MF_MT_SUBTYPE` check. `L668` misses `UINT64_MAX` before `Map`. Missing `IMFActivate::ShutdownObject()`. `L298` truncates `wchar_t -> char`. `L699` can overflow `int64_t` on large `fpsDen_`. *(Note: `bitrateMbps * 1000000u` cannot overflow `uint32_t` because `EnhancementSettings.h:992` caps it at 300.)*
- **Minimal fix snippet:** Check `if (FAILED(buf->GetTotalLength(&length))) return false;`; reject the index-0 fallback if `MF_MT_SUBTYPE` differs; check `done == UINT64_MAX` at `L668`; call `activate->ShutdownObject()` before `Release()`; compute duration at `L699` with overflow-safe scaling (`double`-clamped or `av_rescale_q`).
- **CI / header caveat:** Media Foundation headers unchanged.

### P1-21. `ExportStreams` trimmed export scans from offset 0 without seeking
- **Location:** `src/engine/ExportStreams.cpp:69-76,178-218`
- **Root cause & symptom:** Trimmed export reads and decodes from byte/time 0 instead of seeking, tripping the 15 s interrupt timeout on large files or NAS shares. Also omits `index < p.tracks.size()` bounds check (`L186`) and allocates a 1 MiB buffer per subtitle cue (`L201`).
- **Minimal fix snippet:** Seek audio streams to `trimStartUs` (preserve a pre-roll window or full scan for subtitle tracks so overlapping cues starting before `trimStartUs` are retained); guard `if (index >= p.tracks.size()) return false;`; reuse the cue buffer across iterations.
- **CI / header caveat:** FFmpeg headers unchanged.

### P1-22. `FsrFgPresenter` leaked `ffxContext` on version mismatch & sticky `p.failed`
- **Location:** `src/gfx/FsrFgPresenter.cpp:203,296-300,371-383`
- **Root cause & symptom:** Version mismatch leaks `ffxContext` (blocking retry); `shutdown()` never clears `p.failed`.
- **Minimal fix snippet:** Destroy `ffxContext` on version mismatch before returning `false`; reset `p.failed = false;` in `shutdown()`.
- **CI / header caveat:** FidelityFX SDK unchanged.

### P1-23. `AmfFrcBackend` & `AmfVideoSrBackend` fence-before-`Signal` & `copyOut` null/stale bugs
- **Location:** `src/gfx/AmfFrcBackend.cpp:175-177,240-243` and `src/gfx/AmfVideoSrBackend.cpp:153-189,195,223`
- **Root cause & symptom:** Both call `setFenceValue` **before** verifying `queue->Signal` succeeded (causing up to an 8 s hang in `shutdown()` if `Signal` fails). `AmfVideoSrBackend` also retains a stale `outputTexture` on entry, lacks null checks in `copyOut()`, and leaves `retireSubmitted()` dirty on `Signal` failure.
- **Minimal fix snippet:** Only call `setFenceValue` after `SUCCEEDED(queue->Signal(...))`; clear `outputTexture` at the start of `evaluate()`; validate pointers in `copyOut()`; roll back pending submission state when `Signal` fails.
- **CI / header caveat:** AMF headers unchanged.

### P1-24. `FsrSrBackend` process-wide `SetDllDirectoryW` without mutex
- **Location:** `src/gfx/FsrSrBackend.cpp:93-107,150`
- **Root cause & symptom:** `DirectoryGuard` calls process-global `SetDllDirectoryW` without synchronization, racing during concurrent `initialize()` / `LoadLibrary` calls.
- **Minimal fix snippet:** Serialize `DirectoryGuard` with a `static std::mutex` (or prefer `LoadLibraryExW` with `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR`).
- **CI / header caveat:** None.

### P1-25. `GpuKeepWarm::stop()` `INFINITE` wait on hung GPU & 128 MiB retained on failure
- **Location:** `src/gfx/GpuKeepWarm.cpp:43,69-70`
- **Root cause & symptom:** `WaitForSingleObject(event_, INFINITE)` hangs shutdown indefinitely on a hung GPU; partial setup failure leaves 128 MiB `a_`/`b_` textures allocated.
- **Minimal fix snippet:** Use `detail::waitForFenceEvent` (from `FenceEventWait.h`) with a bounded timeout (e.g., `2000` ms); reset `a_` and `b_` on setup failure.
- **CI / header caveat:** None.

### P1-26. `Fsr4SrBackend` dangling `providerVersion()` `c_str()` & unlocked `refs`
- **Location:** `src/gfx/Fsr4SrBackend.cpp:370-377,463,554-560`
- **Root cause & symptom:** `providerVersion()` returns `c_str()` without locking `g_shared.mutex` (dangles if the string is reassigned); `L463` reads/writes `refs` unlocked; `L377` calls `updateProvider` under `g_shared.mutex` after hooking `hkIsSupported`.
- **Minimal fix snippet:** Return `std::string` by value under `g_shared.mutex`; guard `refs` under `g_shared.mutex`; update provider before hooking or drop the lock around the hook callback.
- **CI / header caveat:** Check caller signature if `providerVersion()` is declared in `include/veyra/gfx/Fsr4SrBackend.h`.

### P1-27. `EdidSource` & `ScreenCaptureSource` null-deref on unexpected DXGI enumeration error
- **Location:** `src/gfx/EdidSource.cpp:30,33` and `src/source/ScreenCaptureSource.cpp:143-144`
- **Root cause & symptom:** Loops check `hr != DXGI_ERROR_NOT_FOUND` instead of `SUCCEEDED(hr)`, dereferencing a null `adapter`/`output` on other errors (e.g., `DXGI_ERROR_DEVICE_REMOVED`).
- **Minimal fix snippet:** Use `SUCCEEDED(factory->EnumAdapters1(i, &adapter))` and `SUCCEEDED(adapter->EnumOutputs(j, &output))` (and `adapter`/`output` null checks).
- **CI / header caveat:** None.

### P1-28. `VideoPresenter` partial `open()` leak, XeSS teardown order, unclosed command list on failure
- **Location:** `src/engine/VideoPresenter.cpp:171-285,654-660,904,1046,1048,1195-1201`
- **Root cause & symptom:** `open()` returns `false` at `L235/240/245/268/269` without calling `close()`. XeSS `close()` resets resources before `sink_.shutdown()`. `presentImpl()` returns `false` without closing/discarding the recording command list (`EngineController.cpp:3094` `recoverXessPresentation()` drains it, but non-XeSS callers do not).
- **Minimal fix snippet:** Add an RAII guard calling `close()` on failed `open()`; invoke `sink_.shutdown()` **before** resetting XeSS/presenter resources; call `(void)ring.discardRecording();` before error returns in `presentImpl()` while a list is open.
- **CI / header caveat:** None.

### P1-29. `LiveRecorder` `UINT64_MAX`, unsynchronized `static abandoned`, and null `memcpy(..., 0)` UB
- **Location:** `src/engine/LiveRecorder.cpp:122,976,1547`
- **Root cause & symptom:** `encodeMediaFoundation` misses the `UINT64_MAX` fence sentinel; `static abandoned` lacks synchronization while shared across `recorder_` and `replay_`; `memcpy(dst, nullptr, 0)` is UB when `extradata` is empty.
- **Minimal fix snippet:** Bail out on `GetCompletedValue() == UINT64_MAX`; protect `abandoned` with `static std::mutex` (or make it `std::atomic`); guard `if (!extradata.empty()) std::memcpy(...)`.
- **CI / header caveat:** None.

### P1-30. `PreviewGpuSession` rejected prewarm `graph` not shut down
- **Location:** `src/engine/PreviewGpuSession.cpp:79-83`
- **Root cause & symptom:** A rejected prewarm `EnhanceGraph` is discarded without calling `graph->shutdown()`, leaking NGX/GPU resources and hooks.
- **Minimal fix snippet:** Call `graph->shutdown();` before dropping/returning.
- **CI / header caveat:** None.

### P1-31. `CaptureCompressedDecoder` leaves `p.hardware = true` when SW fallback fails
- **Location:** `src/source/CaptureCompressedDecoder.cpp:444-450`
- **Root cause & symptom:** If `openSoftwareDecoder()` fails, `p.hardware` remains `true`, misleading telemetry and retry logic.
- **Minimal fix snippet:** Set `p.hardware = false;` before calling `openSoftwareDecoder()` (keeping it `false` on failure).
- **CI / header caveat:** None.

---

## P2 — Actionable Minor / Medium Findings (14 Findings)

1. **`src/guidance/ZeroGuidanceProvider.cpp:84,89,130,149`** *(currently uncalled in `src/`/`include/`)*: `ComPtr(raw)` double-`AddRef`s `allocator` and `list` (permanent COM leak per `initialize()` — use `.Attach()` or `IID_PPV_ARGS`); `R16G16_FLOAT` is 4 B/px, not 8 (2× upload buffer VRAM, never freed after init).
2. **`src/sink/WasapiAudioSink.cpp:225-228`**: Pops `std::deque<float>` 1 sample at a time under `mutex_` (3840 ops/10 ms at 8 ch / 48 kHz); switch to a contiguous ring buffer like `CaptureAudioSession`'s `PcmQueue`.
3. **`src/sink/CaptureAudioSession.cpp:231-266`**: Allocates temporary `std::vector`s every 10 ms on the audio thread; hoist to reusable member buffers.
4. **`src/source/WasapiAudioInput.cpp:150,171`**: Holds `Impl::mutex` across `session->stop()` (`join()`), blocking `videoPresented()`; move `session` out under the lock, then call `stop()`.
5. **`src/source/DeckLinkCapture.cpp:52`**: `static thread_local HANDLE mmcss` never calls `AvRevertMmThreadCharacteristics`; replace with an RAII scope (like `EngineController.cpp:957` `MmcssScope`).
6. **`src/source/AverMediaAudioSwitch.cpp:131,443,495`**: `log::info` sits outside `try` inside `noexcept` `vendorLogSink` (`std::terminate` on throw); `required == 0` should be `required < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)`.
7. **`src/engine/VideoPresenter.cpp:595-597`**: Missing `doviPlanTemporal_ = false;` when `doviCeilingNits <= 10.0` (compare `L599`).
8. **`src/engine/EngineWatchdog.cpp:360-364`**: `ScopedGrace::~ScopedGrace()` resets the threshold to a hardcoded 8 s instead of restoring the previous value (breaks nesting).
9. **`src/gfx/RifeDmlBackend.cpp:314-439`**: Partial `initialize()` failure omits `shutdown()`.
10. **`src/gfx/PresentSink.cpp:116`**: Function-local `static ComPtr<IDXGIFactory1>` is released at CRT `atexit` (loader-lock / DXGI teardown hazard).
11. **`src/gfx/CommandSlotRing.cpp:71-77` & `src/gfx/XessPresenter.cpp:382-387`**: `CommandSlotRing::initialize()` failure leaves `status != DeviceFailure` and `timestampHeap_` allocated; `XessPresenter` leaves `p.cycleOpen = true` permanently if `XELL_PRESENT_END` fails.
12. **`src/pipeline/AmdHipPreflight.cpp:109-115`**: Waits for child exit before draining the 64 KiB stdout/stderr pipe (deadlocks until the 30 s timeout if the child writes `> 64 KiB`).
13. **`src/beauty/OnnxLite.cpp:102,106`, `src/beauty/TfliteLite.cpp:139-140`, `src/sink/HdmiBitstreamOutput.cpp:195`**: `memcpy(nullptr, nullptr, 0)` on empty `raw_data`; `TfliteLite` reads the entire file into memory before checking the 1 GiB limit; `VT_LPWSTR` lacks `&& value.pwszVal`.
14. **Throwing `std::filesystem::exists` / `file_size` without `std::error_code`**: `src/engine/PresetStore.cpp:280-286` (7× `exists` + `file_size`, outside `try`; `save()` at `L305` uses `ec`), `src/engine/ExportJobManager.cpp:143`, `src/engine/VideoExportJob.cpp:34`, `src/sink/ImageExportSink.cpp:158,173,343,418`, `src/source/MagewellCapture.cpp:104`. *(Additional minor notes: 64–128 KiB stack buffers in `AverMediaAudioSwitch.cpp:398`, `AverMediaVendorAudio.cpp:102`, `Rdna3NrWorker.cpp:106,118`, `FaceMeshGpu.cpp:109`, `FaceTracker.cpp:36`; and `VfgFlowScalePatch.cpp:46-47` non-atomic `memcpy` on live `.text` immediate if patched concurrently with another default-540p VFG session.)*

---

## Verified Safe / Eliminated (Do Not Patch)

The following items were explicitly inspected against `HEAD 18a3f19` and confirmed safe:
- `src/pipeline/EnhanceGraph.cpp:2099,5396-5409`: Dual-SR `AmfVideoSrBackend` (SDR) `transferAmfSdr` uses distinct table offsets (`+0/+1` encode, `+2/+3` decode) and advances/waits on `ring_->acquireNext(slot, st)` between stages — no in-flight descriptor overwrite.
- `src/pipeline/EnhanceGraph.cpp:2071,4791,7100`: `fromLinearToSrgb = false` is intentional (HLSL `transferAmfSdr` converts); `faces` transitions to `NON_PIXEL_SHADER_RESOURCE` before `faceTracker_->record`; `shutdown()` calls `ring_->drainQueue()` and `ring_->discardRecording()`.
- `include/veyra/engine/DeadlineWait.h:60-64`: `waitForIdleSource()` is bounded to 4.0 ms (1 ms without waitable timer), not an infinite wait.
- `src/engine/EngineController.cpp:395,973-980,3094,6297,6647`: `snapshot_` starts with `running = false` before `run()` early returns (`L976` sets `failed = true`); `recoverXessPresentation()` calls `drainQueue()` + `discardRecording()`; `presenter->scanoutTelemetry()` runs on the engine owner thread; `LmxxfNrBackend::releaseParked("session-close")` is called at teardown.
- `src/source/MediaFileSource.cpp:280-281,633,2000-2008`: `splitEnhancementPacket()` frees cloned `input` unconditionally; `closeEnhancementLayer()` calls `av_free(elDoviMeta_)`; `close()` frees `elByPts_`/`baseWaiting_`/`deliveredHeld_` before `decoder_.close()`.
- `src/sink/BitstreamAudio.cpp:223` & `src/engine/Subtitles.cpp:1070-1071`: Both call `swr_free(...)` on `swr_init` failure.
- `include/veyra/xbox/WebRtcSession.h:123`: `gate_->mutex` is `std::recursive_mutex` (`controlOnly` `videoKeepalive -> videoPresented` is not a self-deadlock).
- `src/source/CaptureCompressedDecoder.cpp:172,438`: SW fallback only runs when `frames == 0` (`dummyTarget` double-free in Moonlight/Xbox/XboxWeb is unreachable).
- `include/veyra/engine/EnhancementSettings.h:992`: Caps `exportBitrateMbps <= 300` (`bitrateMbps * 1000000u` cannot overflow `uint32_t`).
- `src/engine/ScreenTextCapture.cpp:493`: Checks `!s.wake || !s.gpuDone || !s.done`.
- `src/pipeline/Rdna3NrBackend.cpp:85-88`: `GetTickCount64()` is monotonic (no underflow in `now - at`).
- `src/remoteplay/Timeline.cpp:61-63`: `upper_bound` always finds at least `phaseWindow_.back()`.
- `ReplayBuffer::setFormat`: Single caller `src/engine/LiveRecorder.cpp:1147` (fresh per `Segment`).
