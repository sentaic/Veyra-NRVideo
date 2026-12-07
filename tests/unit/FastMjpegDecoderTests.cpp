#include "veyra/source/FastMjpegDecoder.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace veyra::source;

bool readFile(const std::string& path, std::vector<uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto sz = in.tellg();
    if (sz <= 0) return false;
    out.resize(size_t(sz));
    in.seekg(0);
    return bool(in.read(reinterpret_cast<char*>(out.data()), sz));
}

bool verifyProxyParity(const uint8_t* yPlane, int yStride, unsigned width, unsigned height,
    const uint8_t* proxy, unsigned proxyW, unsigned proxyH)
{
    for (unsigned py = 0; py < proxyH; ++py) {
        const unsigned sy = py * height / proxyH;
        for (unsigned px = 0; px < proxyW; ++px) {
            const unsigned sx = px * width / proxyW;
            const uint8_t expected = yPlane[size_t(sy) * size_t(yStride) + sx];
            const uint8_t actual = proxy[size_t(py) * proxyW + px];
            if (expected != actual) {
                std::cerr << "Proxy mismatch at (" << px << "," << py << ") src(" << sx << "," << sy
                          << "): expected=" << int(expected) << " actual=" << int(actual) << "\n";
                return false;
            }
        }
    }
    return true;
}

bool testMalformedInputs()
{
    FastMjpegDecoder dec(4);
    std::vector<uint8_t> y(64 * 64, 0), uv(64 * 32, 0);
    FastMjpegTarget t{};
    t.yPlane = y.data(); t.yStride = 64;
    t.uvPlane = uv.data(); t.uvStride = 64;
    t.width = 64; t.height = 64;

    if (dec.decodeToNv12(nullptr, 0, t)) { std::cerr << "Expected false on null input\n"; return false; }
    const uint8_t junk[] = { 0x00, 0x01, 0x02, 0x03 };
    if (dec.decodeToNv12(junk, sizeof(junk), t)) { std::cerr << "Expected false on non-JPEG\n"; return false; }

    // Progressive SOF2 header must cleanly decline (FFmpeg fallback).
    const uint8_t prog[] = {
        0xFF, 0xD8,
        0xFF, 0xC2, 0x00, 0x11, 0x08, 0x00, 0x40, 0x00, 0x40, 0x03,
        0x01, 0x21, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01,
        0xFF, 0xD9
    };
    if (dec.decodeToNv12(prog, sizeof(prog), t)) { std::cerr << "Expected false on SOF2 progressive\n"; return false; }

    // Truncated SOI + DQT.
    const uint8_t trunc[] = { 0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x10 };
    if (dec.decodeToNv12(trunc, sizeof(trunc), t)) { std::cerr << "Expected false on truncated DQT\n"; return false; }

    return true;
}

int runBench(const std::string& path, unsigned width, unsigned height, int iterations, const std::string& dumpPath)
{
    std::vector<uint8_t> jpg;
    if (!readFile(path, jpg)) {
        std::cerr << "Failed to read file: " << path << "\n";
        return 2;
    }
    const int stride = int((width + 255u) & ~255u); // match D3D12 256-byte upload pitch
    std::vector<uint8_t> refY(size_t(stride) * height, 0);
    std::vector<uint8_t> refUV(size_t(stride) * (height / 2), 0);
    std::vector<uint8_t> refProxy(64 * 36, 0);

    FastMjpegTarget refTarget{};
    refTarget.yPlane = refY.data(); refTarget.yStride = stride;
    refTarget.uvPlane = refUV.data(); refTarget.uvStride = stride;
    refTarget.width = width; refTarget.height = height;
    refTarget.proxy = refProxy.data(); refTarget.proxyWidth = 64; refTarget.proxyHeight = 36;

    FastMjpegDecoder dec1(1);
    FastMjpegFrameInfo info1{};
    if (!dec1.decodeToNv12(jpg.data(), jpg.size(), refTarget, &info1)) {
        std::cerr << "FastMjpegDecoder(1) failed on " << path << "\n";
        return 3;
    }
    if (!verifyProxyParity(refY.data(), stride, width, height, refProxy.data(), 64, 36)) {
        return 4;
    }

    // Truncated payload fuzz check on real file.
    if (jpg.size() > 64) {
        std::vector<uint8_t> tmpY(refY.size()), tmpUV(refUV.size());
        FastMjpegTarget tmpT = refTarget;
        tmpT.yPlane = tmpY.data(); tmpT.uvPlane = tmpUV.data(); tmpT.proxy = nullptr;
        if (dec1.decodeToNv12(jpg.data(), jpg.size() / 2, tmpT)) {
            std::cerr << "Expected truncated real JPEG to fail cleanly\n";
            return 5;
        }
    }

    std::cout << "FILE: " << path << " (" << jpg.size() << " bytes) "
              << info1.width << "x" << info1.height
              << " subsampling=" << info1.chromaSubsampling
              << " DRI=" << info1.restartInterval << "\n";

    if (!dumpPath.empty()) {
        std::ofstream out(dumpPath, std::ios::binary);
        for (unsigned r = 0; r < height; ++r)
            out.write(reinterpret_cast<const char*>(refY.data() + size_t(r) * size_t(stride)), width);
        for (unsigned r = 0; r < height / 2; ++r)
            out.write(reinterpret_cast<const char*>(refUV.data() + size_t(r) * size_t(stride)), width);
    }

    std::vector<uint8_t> y(refY.size(), 0), uv(refUV.size(), 0), proxy(64 * 36, 0);
    FastMjpegTarget t = refTarget;
    t.yPlane = y.data(); t.uvPlane = uv.data(); t.proxy = proxy.data();

    for (unsigned workers : { 1u, 2u, 4u, 8u }) {
        FastMjpegDecoder dec(workers);
        FastMjpegFrameInfo info{};
        // Warmup
        for (int w = 0; w < 5; ++w) {
            if (!dec.decodeToNv12(jpg.data(), jpg.size(), t, &info)) {
                std::cerr << "Warmup failed for workers=" << workers << "\n";
                return 6;
            }
        }
        // Verify bit-exact parity with single-thread decode.
        if (y != refY || uv != refUV || proxy != refProxy) {
            std::cerr << "Bit-exact parity FAILED for workers=" << workers << "\n";
            return 7;
        }

        std::vector<double> times;
        times.reserve(size_t(iterations));
        for (int i = 0; i < iterations; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = dec.decodeToNv12(jpg.data(), jpg.size(), t, &info);
            const auto t1 = std::chrono::steady_clock::now();
            if (!ok) {
                std::cerr << "Decode failed on iter " << i << " workers=" << workers << "\n";
                return 8;
            }
            times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        std::sort(times.begin(), times.end());
        double sum = 0;
        for (double v : times) sum += v;
        const double mean = sum / double(times.size());
        const double p50 = times[times.size() / 2];
        const double p95 = times[std::min(times.size() - 1, size_t(double(times.size()) * 0.95))];
        const double p99 = times[std::min(times.size() - 1, size_t(double(times.size()) * 0.99))];
        std::printf("  workers=%u (used=%u)  mean=%.3f ms  p50=%.3f ms  p95=%.3f ms  p99=%.3f ms  fps=%.1f\n",
            workers, info.workersUsed, mean, p50, p95, p99, 1000.0 / mean);
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    if (!testMalformedInputs()) return 1;
    if (argc >= 5 && std::string(argv[1]) == "--bench") {
        const std::string path = argv[2];
        const unsigned w = unsigned(std::strtoul(argv[3], nullptr, 10));
        const unsigned h = unsigned(std::strtoul(argv[4], nullptr, 10));
        const int iters = argc >= 6 ? std::atoi(argv[5]) : 60;
        const std::string dump = argc >= 7 ? argv[6] : "";
        return runBench(path, w, h, iters, dump);
    }
    std::cout << "veyra_fast_mjpeg_tests: PASS (malformed input checks passed)\n";
    return 0;
}
