#pragma once

// Zero-dependency intra-frame parallel Baseline JPEG -> NV12 decoder for
// low-latency UVC MJPEG capture.
//
// Hardware UVC capture cards (including MS2133 / OCap V3 and many HDMI-to-USB3
// bridges) emit 8-bit Baseline 4:2:2 or 4:2:0 MJPEG with JPEG Restart Markers
// (DRI > 0). Standard software decoders (FFmpeg mjpegdec) decode one frame on a
// single thread, allocate/copy an AVPacket, write full planar YUV422P/YUV420P,
// and require a second pass to interleave into NV12.
//
// FastMjpegDecoder:
//   1. Parses JPEG headers once per frame (with Annex K default Huffman table
//      fallback for UVC MJPEG streams that omit DHT).
//   2. Scans restart markers (FF D0..FF D7) using SIMD when DRI > 0 and splits
//      the SINGLE frame across a persistent worker pool so single-frame latency
//      scales down with CPU cores.
//   3. Decodes Huffman + dequant + integer SSE2 8x8 IDCT + fused 4:2:2/4:2:0 ->
//      NV12 (and optional 64x36 luma proxy) directly into the caller's target
//      buffers (including write-combined D3D12 upload memory) with zero
//      intermediate full-frame allocation.
//
// Unsupported streams (progressive, 12-bit, non-3-component, invalid geometry,
// or malformed payloads) return false cleanly so callers fall back to FFmpeg.

#include <cstddef>
#include <cstdint>
#include <memory>

namespace veyra::source {

struct FastMjpegTarget {
    uint8_t* yPlane = nullptr;
    int yStride = 0;
    uint8_t* uvPlane = nullptr;
    int uvStride = 0;
    unsigned width = 0;
    unsigned height = 0;

    // Optional 64x36 plane-0 analysis proxy (matches CaptureUploadFrame::proxy
    // when pixelBytes == 1, sampled from L1-cached decoded blocks without
    // reading back from write-combined GPU upload memory).
    uint8_t* proxy = nullptr;
    unsigned proxyWidth = 0;
    unsigned proxyHeight = 0;
};

struct FastMjpegFrameInfo {
    unsigned width = 0;
    unsigned height = 0;
    unsigned chromaSubsampling = 0; // 422, 420, or 444
    unsigned restartInterval = 0;   // DRI value (0 = no restart markers)
    unsigned workersUsed = 1;       // threads used to decode this frame
};

class FastMjpegDecoder {
public:
    // workerThreads == 0 chooses an automatic thread count based on hardware
    // concurrency (clamped to [1, 8]).
    explicit FastMjpegDecoder(unsigned workerThreads = 0);
    ~FastMjpegDecoder();

    FastMjpegDecoder(const FastMjpegDecoder&) = delete;
    FastMjpegDecoder& operator=(const FastMjpegDecoder&) = delete;

    // Decode one Baseline JPEG frame directly into target.yPlane / target.uvPlane
    // (full-range NV12, 4:2:2 vertical chroma averaged with (a + b + 1) >> 1).
    // Returns true on success; on false the caller should fall back to FFmpeg.
    bool decodeToNv12(const uint8_t* data, size_t bytes, const FastMjpegTarget& target,
        FastMjpegFrameInfo* infoOut = nullptr);

    unsigned maxWorkers() const;
    bool lastDecodeWasParallel() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

} // namespace veyra::source
