#pragma once

#include "veyra/Log.h"
#include "veyra/source/CaptureCompressedDecoder.h"

#include <chrono>
#include <cstdint>
#include <format>

namespace veyra::source {

// Per graph, protected by the source mailbox mutex. The callback measures
// DirectShow samples, not USB transactions. A decoded frame can finish out of
// order, and a published frame can be replaced before the reader takes it.
struct CaptureDecodeStats {
    using Clock = std::chrono::steady_clock;
    Clock::time_point firstArrival{};
    uint64_t decoded = 0, published = 0, errors = 0;
    uint64_t queueDrops = 0, reorderDrops = 0, overwritten = 0;
    uint64_t fastSerial = 0, fastParallel = 0, ffmpegMjpeg = 0;
    const char* lastBackend = "pending";
    double decodeMs = 0, convertMs = 0;

    void recordFrame(const CaptureCompressedDecoder& decoder, CaptureCodec codec)
    {
        ++decoded;
        lastBackend = decoder.backendName();
        decodeMs = decoder.decodeMsAverage();
        convertMs = decoder.convertMsAverage();
        if (codec == CaptureCodec::Mjpeg) {
            if (!decoder.fastMjpegActive()) ++ffmpegMjpeg;
            else if (decoder.fastMjpegParallel()) ++fastParallel;
            else ++fastSerial;
        }
    }

    void recordPublication(uint64_t callbacks, uint64_t delivered)
    {
        ++published;
        if (published == 1 || published % 600 == 0) report(callbacks, delivered, Clock::now());
    }

    void report(uint64_t callbacks, uint64_t delivered, Clock::time_point now) const
    {
        if (!callbacks) return;
        const double elapsed = std::chrono::duration<double>(now - firstArrival).count();
        const auto rates = elapsed >= 1.0
            ? std::format(" callbackFps={:.2f} decodedFps={:.2f} publishedFps={:.2f} deliveredFps={:.2f}",
                          callbacks / elapsed, decoded / elapsed, published / elapsed, delivered / elapsed)
            : std::string{};
        log::info("capture-decode", std::format(
            "callbacks={} decoded={} published={} delivered={} errors={} queueDrops={} reorderDrops={} "
            "overwritten={} backend={} fastSerial={} fastParallel={} ffmpegMjpeg={} decodeMs={:.3f} convertMs={:.3f}{}",
            callbacks, decoded, published, delivered, errors, queueDrops, reorderDrops, overwritten,
            lastBackend, fastSerial, fastParallel, ffmpegMjpeg, decodeMs, convertMs, rates));
    }
};

} // namespace veyra::source
