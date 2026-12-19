#include "veyra/source/FastMjpegDecoder.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

using namespace veyra::source;

// ---------------------------------------------------------------------------
// Minimal self-contained Baseline JPEG encoder for unit/regression tests.
// Uses ITU-T T.81 Annex K standard Huffman tables so omitted-DHT tests match.
// ---------------------------------------------------------------------------

constexpr uint8_t kZigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

constexpr uint8_t kStdDcLumBits[16] = {0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
constexpr uint8_t kStdDcLumVals[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
constexpr uint8_t kStdDcChrBits[16] = {0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
constexpr uint8_t kStdDcChrVals[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
constexpr uint8_t kStdAcLumBits[16] = {0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d};
constexpr uint8_t kStdAcLumVals[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};
constexpr uint8_t kStdAcChrBits[16] = {0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77};
constexpr uint8_t kStdAcChrVals[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

struct EncHuff {
    uint16_t code[256] = {};
    uint8_t len[256] = {};
    static EncHuff build(const uint8_t bits[16], const uint8_t* vals)
    {
        EncHuff h;
        uint32_t c = 0;
        size_t idx = 0;
        for (int l = 1; l <= 16; ++l) {
            for (int i = 0; i < bits[l - 1]; ++i) {
                const uint8_t s = vals[idx++];
                h.code[s] = uint16_t(c++);
                h.len[s] = uint8_t(l);
            }
            c <<= 1;
        }
        return h;
    }
};

struct BitWriter {
    std::vector<uint8_t>& out;
    uint32_t buf = 0;
    int count = 0;

    void putBits(uint32_t bits, int n)
    {
        buf = (buf << n) | (bits & ((1u << n) - 1u));
        count += n;
        while (count >= 8) {
            count -= 8;
            const uint8_t b = uint8_t((buf >> count) & 0xFFu);
            out.push_back(b);
            if (b == 0xFFu) out.push_back(0x00u);
        }
    }
    void flushOnes()
    {
        if (count > 0) {
            putBits((1u << (8 - count)) - 1u, 8 - count);
        }
    }
};

int bitCategory(int v)
{
    int a = v < 0 ? -v : v;
    int n = 0;
    while (a > 0) { ++n; a >>= 1; }
    return n;
}

void writeCategoryValue(BitWriter& bw, int v, int cat)
{
    if (cat == 0) return;
    const uint32_t bits = v < 0 ? uint32_t(v + (1 << cat) - 1) : uint32_t(v);
    bw.putBits(bits, cat);
}

void encodeBlock(BitWriter& bw, const int16_t zz[64], int& dcPred,
    const EncHuff& dcH, const EncHuff& acH)
{
    const int diff = int(zz[0]) - dcPred;
    dcPred = int(zz[0]);
    const int dcCat = bitCategory(diff);
    bw.putBits(dcH.code[dcCat], dcH.len[dcCat]);
    writeCategoryValue(bw, diff, dcCat);

    int lastNz = 0;
    for (int k = 63; k >= 1; --k) {
        if (zz[k] != 0) { lastNz = k; break; }
    }
    int run = 0;
    for (int k = 1; k <= lastNz; ++k) {
        if (zz[k] == 0) {
            ++run;
            if (run == 16) {
                bw.putBits(acH.code[0xF0], acH.len[0xF0]);
                run = 0;
            }
        } else {
            const int cat = bitCategory(zz[k]);
            const uint8_t sym = uint8_t((run << 4) | cat);
            bw.putBits(acH.code[sym], acH.len[sym]);
            writeCategoryValue(bw, zz[k], cat);
            run = 0;
        }
    }
    if (lastNz < 63) {
        bw.putBits(acH.code[0x00], acH.len[0x00]);
    }
}

void appendDht(std::vector<uint8_t>& out, uint8_t tcTh, const uint8_t bits[16], const uint8_t* vals, uint16_t count)
{
    out.push_back(0xFF); out.push_back(0xC4);
    const uint16_t segLen = uint16_t(2 + 1 + 16 + count);
    out.push_back(uint8_t(segLen >> 8)); out.push_back(uint8_t(segLen & 0xFF));
    out.push_back(tcTh);
    out.insert(out.end(), bits, bits + 16);
    out.insert(out.end(), vals, vals + count);
}

void appendDqt(std::vector<uint8_t>& out, uint8_t tq, uint8_t qVal)
{
    out.push_back(0xFF); out.push_back(0xDB);
    out.push_back(0x00); out.push_back(0x43);
    out.push_back(tq);
    for (int i = 0; i < 64; ++i) out.push_back(qVal);
}

// Forward DCT for an 8x8 uint8 block -> quantized zigzag coefficients.
void fdctBlock(const uint8_t px[64], uint8_t qVal, int16_t zz[64])
{
    constexpr double kPi = 3.14159265358979323846;
    double tmp[64];
    for (int v = 0; v < 8; ++v) {
        const double cv = (v == 0) ? 0.70710678118654752440 : 1.0;
        for (int u = 0; u < 8; ++u) {
            const double cu = (u == 0) ? 0.70710678118654752440 : 1.0;
            double sum = 0.0;
            for (int y = 0; y < 8; ++y) {
                const double cy = std::cos((2.0 * y + 1.0) * v * kPi / 16.0);
                for (int x = 0; x < 8; ++x) {
                    sum += (double(px[y * 8 + x]) - 128.0) *
                           std::cos((2.0 * x + 1.0) * u * kPi / 16.0) * cy;
                }
            }
            tmp[v * 8 + u] = 0.25 * cu * cv * sum;
        }
    }
    for (int k = 0; k < 64; ++k) {
        zz[k] = int16_t(std::llround(tmp[kZigzag[k]] / double(qVal)));
    }
}

struct SynthOptions {
    unsigned width = 64;
    unsigned height = 64;
    unsigned subsampling = 422; // 422, 420, 444
    unsigned dri = 0;
    bool includeDqt = true;
    bool includeDht = true;
    uint8_t qVal = 2;
    bool skewed = false;        // top half flat, bottom half dense AC (load-balance test)
};

// Generates a valid Baseline JPEG and fills expected Y/UV (when qVal == 1, within +/-1 LSB).
struct SynthFrame {
    std::vector<uint8_t> jpeg;
    std::vector<uint8_t> expY;
    std::vector<uint8_t> expUV;
};

SynthFrame makeSyntheticJpeg(const SynthOptions& opt)
{
    static const EncHuff dcL = EncHuff::build(kStdDcLumBits, kStdDcLumVals);
    static const EncHuff dcC = EncHuff::build(kStdDcChrBits, kStdDcChrVals);
    static const EncHuff acL = EncHuff::build(kStdAcLumBits, kStdAcLumVals);
    static const EncHuff acC = EncHuff::build(kStdAcChrBits, kStdAcChrVals);

    const unsigned mcuW = (opt.subsampling == 444) ? 8u : 16u;
    const unsigned mcuH = (opt.subsampling == 420) ? 16u : 8u;
    const unsigned mcuCols = (opt.width + mcuW - 1u) / mcuW;
    const unsigned mcuRows = (opt.height + mcuH - 1u) / mcuH;
    const unsigned totalMcus = mcuCols * mcuRows;

    const unsigned padW = mcuCols * mcuW;
    const unsigned padH = mcuRows * mcuH;
    const unsigned cW = (opt.subsampling == 444) ? padW : (padW / 2u);
    const unsigned cH = (opt.subsampling == 420) ? (padH / 2u) : padH;

    std::vector<uint8_t> yImg(size_t(padW) * padH, 0);
    std::vector<uint8_t> uImg(size_t(cW) * cH, 128);
    std::vector<uint8_t> vImg(size_t(cW) * cH, 128);

    // Precompute deterministic non-trivial patterns (fast without per-pixel DCT on huge frames).
    for (unsigned y = 0; y < padH; ++y) {
        const unsigned sy = std::min(y, opt.height - 1u);
        for (unsigned x = 0; x < padW; ++x) {
            const unsigned sx = std::min(x, opt.width - 1u);
            if (opt.skewed && sy < opt.height / 2u) {
                yImg[size_t(y) * padW + x] = 32;
            } else {
                const unsigned v = 16u + ((sx * 5u + sy * 11u + ((sx ^ sy) & 31u) * 3u) % 220u);
                yImg[size_t(y) * padW + x] = uint8_t(v);
            }
        }
    }
    for (unsigned y = 0; y < cH; ++y) {
        for (unsigned x = 0; x < cW; ++x) {
            if (opt.skewed && y < cH / 2u) {
                uImg[size_t(y) * cW + x] = 128;
                vImg[size_t(y) * cW + x] = 128;
            } else {
                uImg[size_t(y) * cW + x] = uint8_t(40u + ((x * 7u + y * 13u) % 180u));
                vImg[size_t(y) * cW + x] = uint8_t(30u + ((x * 11u + y * 3u) % 190u));
            }
        }
    }

    SynthFrame out;
    out.expY.resize(size_t(opt.width) * opt.height);
    for (unsigned y = 0; y < opt.height; ++y) {
        std::memcpy(out.expY.data() + size_t(y) * opt.width, yImg.data() + size_t(y) * padW, opt.width);
    }
    out.expUV.resize(size_t(opt.width) * (opt.height / 2u));
    for (unsigned r = 0; r < opt.height / 2u; ++r) {
        uint8_t* dst = out.expUV.data() + size_t(r) * opt.width;
        for (unsigned c = 0; c < opt.width / 2u; ++c) {
            if (opt.subsampling == 420) {
                dst[2 * c] = uImg[size_t(r) * cW + c];
                dst[2 * c + 1] = vImg[size_t(r) * cW + c];
            } else if (opt.subsampling == 422) {
                dst[2 * c] = uint8_t((unsigned(uImg[size_t(2 * r) * cW + c]) + uImg[size_t(2 * r + 1) * cW + c] + 1u) >> 1);
                dst[2 * c + 1] = uint8_t((unsigned(vImg[size_t(2 * r) * cW + c]) + vImg[size_t(2 * r + 1) * cW + c] + 1u) >> 1);
            } else {
                const unsigned uSum = uImg[size_t(2 * r) * cW + 2 * c] + uImg[size_t(2 * r) * cW + 2 * c + 1] +
                                      uImg[size_t(2 * r + 1) * cW + 2 * c] + uImg[size_t(2 * r + 1) * cW + 2 * c + 1];
                const unsigned vSum = vImg[size_t(2 * r) * cW + 2 * c] + vImg[size_t(2 * r) * cW + 2 * c + 1] +
                                      vImg[size_t(2 * r + 1) * cW + 2 * c] + vImg[size_t(2 * r + 1) * cW + 2 * c + 1];
                dst[2 * c] = uint8_t((uSum + 2u) >> 2);
                dst[2 * c + 1] = uint8_t((vSum + 2u) >> 2);
            }
        }
    }

    auto& jpg = out.jpeg;
    jpg.push_back(0xFF); jpg.push_back(0xD8); // SOI
    if (opt.includeDqt) {
        appendDqt(jpg, 0, opt.qVal);
        appendDqt(jpg, 1, opt.qVal);
    }
    // SOF0
    jpg.push_back(0xFF); jpg.push_back(0xC0);
    jpg.push_back(0x00); jpg.push_back(0x11);
    jpg.push_back(8);
    jpg.push_back(uint8_t(opt.height >> 8)); jpg.push_back(uint8_t(opt.height & 0xFF));
    jpg.push_back(uint8_t(opt.width >> 8));  jpg.push_back(uint8_t(opt.width & 0xFF));
    jpg.push_back(3);
    const uint8_t ySamp = (opt.subsampling == 420) ? 0x22u : (opt.subsampling == 422) ? 0x21u : 0x11u;
    jpg.push_back(1); jpg.push_back(ySamp); jpg.push_back(0);
    jpg.push_back(2); jpg.push_back(0x11);  jpg.push_back(1);
    jpg.push_back(3); jpg.push_back(0x11);  jpg.push_back(1);

    if (opt.includeDht) {
        appendDht(jpg, 0x00, kStdDcLumBits, kStdDcLumVals, uint16_t(sizeof(kStdDcLumVals)));
        appendDht(jpg, 0x01, kStdDcChrBits, kStdDcChrVals, uint16_t(sizeof(kStdDcChrVals)));
        appendDht(jpg, 0x10, kStdAcLumBits, kStdAcLumVals, uint16_t(sizeof(kStdAcLumVals)));
        appendDht(jpg, 0x11, kStdAcChrBits, kStdAcChrVals, uint16_t(sizeof(kStdAcChrVals)));
    }
    if (opt.dri > 0) {
        jpg.push_back(0xFF); jpg.push_back(0xDD);
        jpg.push_back(0x00); jpg.push_back(0x04);
        jpg.push_back(uint8_t(opt.dri >> 8)); jpg.push_back(uint8_t(opt.dri & 0xFF));
    }
    // SOS
    jpg.push_back(0xFF); jpg.push_back(0xDA);
    jpg.push_back(0x00); jpg.push_back(0x0C);
    jpg.push_back(3);
    jpg.push_back(1); jpg.push_back(0x00);
    jpg.push_back(2); jpg.push_back(0x11);
    jpg.push_back(3); jpg.push_back(0x11);
    jpg.push_back(0); jpg.push_back(63); jpg.push_back(0);

    auto extract8x8 = [](const std::vector<uint8_t>& img, unsigned stride, unsigned bx, unsigned by, uint8_t dst[64]) {
        for (unsigned r = 0; r < 8; ++r)
            std::memcpy(dst + r * 8, img.data() + size_t(by + r) * stride + bx, 8);
    };

    BitWriter bw{jpg};
    int predY = 0, predU = 0, predV = 0;
    unsigned mcuIdx = 0;
    unsigned rstMod = 0;
    uint8_t blk[64];
    int16_t zz[64];
    for (unsigned mr = 0; mr < mcuRows; ++mr) {
        for (unsigned mc = 0; mc < mcuCols; ++mc) {
            if (opt.subsampling == 422) {
                extract8x8(yImg, padW, mc * 16,     mr * 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predY, dcL, acL);
                extract8x8(yImg, padW, mc * 16 + 8, mr * 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predY, dcL, acL);
                extract8x8(uImg, cW,   mc * 8,      mr * 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predU, dcC, acC);
                extract8x8(vImg, cW,   mc * 8,      mr * 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predV, dcC, acC);
            } else if (opt.subsampling == 420) {
                extract8x8(yImg, padW, mc * 16,     mr * 16,     blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predY, dcL, acL);
                extract8x8(yImg, padW, mc * 16 + 8, mr * 16,     blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predY, dcL, acL);
                extract8x8(yImg, padW, mc * 16,     mr * 16 + 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predY, dcL, acL);
                extract8x8(yImg, padW, mc * 16 + 8, mr * 16 + 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predY, dcL, acL);
                extract8x8(uImg, cW,   mc * 8,      mr * 8,      blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predU, dcC, acC);
                extract8x8(vImg, cW,   mc * 8,      mr * 8,      blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predV, dcC, acC);
            } else {
                extract8x8(yImg, padW, mc * 8, mr * 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predY, dcL, acL);
                extract8x8(uImg, cW,   mc * 8, mr * 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predU, dcC, acC);
                extract8x8(vImg, cW,   mc * 8, mr * 8, blk); fdctBlock(blk, opt.qVal, zz); encodeBlock(bw, zz, predV, dcC, acC);
            }
            ++mcuIdx;
            if (opt.dri > 0 && (mcuIdx % opt.dri) == 0 && mcuIdx < totalMcus) {
                bw.flushOnes();
                jpg.push_back(0xFF);
                jpg.push_back(uint8_t(0xD0u + (rstMod++ & 7u)));
                predY = predU = predV = 0;
            }
        }
    }
    bw.flushOnes();
    jpg.push_back(0xFF); jpg.push_back(0xD9); // EOI
    return out;
}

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

    // Odd target dimensions must be rejected cleanly (NV12 requires even dims).
    const uint8_t oddJpg[] = {
        0xFF, 0xD8,
        0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x10, 0x00, 0x11, 0x03,
        0x01, 0x21, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01,
        0xFF, 0xD9
    };
    FastMjpegTarget oddT = t;
    oddT.width = 17; oddT.height = 16;
    if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), oddT)) { std::cerr << "Expected false on odd width\n"; return false; }
    oddT.width = 16; oddT.height = 17;
    if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), oddT)) { std::cerr << "Expected false on odd height\n"; return false; }

    // Target geometry & stride validation (including huge width that would wrap signed int).
    {
        FastMjpegTarget badT = t;
        badT.width = 0xFFFFFFFFu; badT.height = 16; badT.yStride = 0; badT.uvStride = 0;
        if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), badT)) { std::cerr << "Expected false on wrapped width\n"; return false; }
        badT = t; badT.yStride = -64;
        if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), badT)) { std::cerr << "Expected false on negative yStride\n"; return false; }
        badT = t; badT.uvStride = 32;
        if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), badT)) { std::cerr << "Expected false on short uvStride\n"; return false; }
        badT = t; badT.yPlane = nullptr;
        if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), badT)) { std::cerr << "Expected false on null yPlane\n"; return false; }
        badT = t; badT.uvPlane = nullptr;
        if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), badT)) { std::cerr << "Expected false on null uvPlane\n"; return false; }
        badT = t; badT.width = 0; badT.height = 0;
        if (dec.decodeToNv12(oddJpg, sizeof(oddJpg), badT)) { std::cerr << "Expected false on 0x0 target\n"; return false; }
        if (dec.decodeToNv12(oddJpg, 0, t)) { std::cerr << "Expected false on 0-byte payload\n"; return false; }
    }

    // Worker count clamping & immediate destruction without decoding.
    {
        FastMjpegDecoder autoDec(0);
        if (autoDec.maxWorkers() < 1u || autoDec.maxWorkers() > 8u) {
            std::cerr << "Unexpected auto maxWorkers=" << autoDec.maxWorkers() << "\n"; return false;
        }
        FastMjpegDecoder bigDec(99);
        if (bigDec.maxWorkers() != 16u) {
            std::cerr << "Expected maxWorkers clamped to 16, got " << bigDec.maxWorkers() << "\n"; return false;
        }
    }

    // Helper: tiny valid 16x16 4:2:2 baseline frame we can mutate per marker.
    const SynthFrame base = makeSyntheticJpeg({64, 64, 422, 1, true, true, 2, false});
    const auto findMarker = [](const std::vector<uint8_t>& buf, uint8_t marker) -> size_t {
        size_t p = 2;
        while (p + 2 <= buf.size()) {
            if (buf[p] != 0xFF) return std::string::npos;
            while (p < buf.size() && buf[p] == 0xFF) ++p;
            if (p >= buf.size()) return std::string::npos;
            const uint8_t m = buf[p++];
            if (m == marker) return p;
            if (m == 0xD9) return std::string::npos;
            if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;
            if (p + 2 > buf.size()) return std::string::npos;
            const size_t len = (size_t(buf[p]) << 8) | buf[p + 1];
            if (len < 2 || p + len > buf.size()) return std::string::npos;
            p += len;
        }
        return std::string::npos;
    };

    // Duplicate SOI and stuffed 0xFF 0x00 inside header must be rejected.
    {
        std::vector<uint8_t> dupSoi = base.jpeg;
        dupSoi.insert(dupSoi.begin() + 2, { 0xFF, 0xD8, 0x00, 0x02 });
        if (dec.decodeToNv12(dupSoi.data(), dupSoi.size(), t)) { std::cerr << "Expected false on duplicate SOI\n"; return false; }

        std::vector<uint8_t> stuffedHdr = base.jpeg;
        stuffedHdr.insert(stuffedHdr.begin() + 2, { 0xFF, 0x00, 0x00, 0x02 });
        if (dec.decodeToNv12(stuffedHdr.data(), stuffedHdr.size(), t)) { std::cerr << "Expected false on FF 00 in header\n"; return false; }
    }

    // Zero quantization entry and 16-bit DQT must be rejected.
    {
        std::vector<uint8_t> zeroQ = base.jpeg;
        const size_t dqt = findMarker(zeroQ, 0xDB);
        if (dqt != std::string::npos) {
            zeroQ[dqt + 3] = 0; // first quant entry
            if (dec.decodeToNv12(zeroQ.data(), zeroQ.size(), t)) { std::cerr << "Expected false on zero DQT entry\n"; return false; }
        }
        std::vector<uint8_t> q16 = base.jpeg;
        if (dqt != std::string::npos) {
            q16[dqt + 2] = 0x10; // pq=1
            if (dec.decodeToNv12(q16.data(), q16.size(), t)) { std::cerr << "Expected false on 16-bit DQT\n"; return false; }
        }
    }

    // Corrupt DHT (over-subscribed Huffman tree) must be rejected.
    {
        std::vector<uint8_t> badDht = base.jpeg;
        const size_t dht = findMarker(badDht, 0xC4);
        if (dht != std::string::npos) {
            badDht[dht + 3] = 3; // 3 codes of length 1 (max 2)
            if (dec.decodeToNv12(badDht.data(), badDht.size(), t)) { std::cerr << "Expected false on oversubscribed DHT\n"; return false; }
        }
    }

    // Duplicate component IDs in SOF0 (even when SOS matches), 4:0:0, 4:4:0, out-of-range SOS ID, corrupt DRI/SOS.
    {
        std::vector<uint8_t> dupId = base.jpeg;
        const size_t sof = findMarker(dupId, 0xC0);
        const size_t sos = findMarker(dupId, 0xDA);
        if (sof != std::string::npos && sos != std::string::npos) {
            dupId[sof + 11] = 1; // comp[1].id = 1 (same as comp[0])
            dupId[sos + 5] = 1;  // match in SOS
            if (dec.decodeToNv12(dupId.data(), dupId.size(), t)) { std::cerr << "Expected false on duplicate component ID\n"; return false; }

            std::vector<uint8_t> badSub = base.jpeg;
            badSub[sof + 9] = 0x12; // 4:4:0 unsupported
            if (dec.decodeToNv12(badSub.data(), badSub.size(), t)) { std::cerr << "Expected false on 4:4:0 subsampling\n"; return false; }

            std::vector<uint8_t> badPrec = base.jpeg;
            badPrec[sof + 2] = 12; // 12-bit precision
            if (dec.decodeToNv12(badPrec.data(), badPrec.size(), t)) { std::cerr << "Expected false on 12-bit SOF0\n"; return false; }

            std::vector<uint8_t> badCs = base.jpeg;
            badCs[sos + 7] = 99; // unknown component ID
            if (dec.decodeToNv12(badCs.data(), badCs.size(), t)) { std::cerr << "Expected false on out-of-range SOS component ID\n"; return false; }

            std::vector<uint8_t> badSs = base.jpeg;
            badSs[sos + 9] = 1; // Ss != 0
            if (dec.decodeToNv12(badSs.data(), badSs.size(), t)) { std::cerr << "Expected false on nonzero SOS Ss\n"; return false; }
        }
        const uint8_t gray400[] = {
            0xFF, 0xD8,
            0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x40, 0x00, 0x40, 0x01, 0x01, 0x11, 0x00,
            0xFF, 0xD9
        };
        if (dec.decodeToNv12(gray400, sizeof(gray400), t)) { std::cerr << "Expected false on 4:0:0 grayscale\n"; return false; }

        std::vector<uint8_t> badDri = base.jpeg;
        const size_t dri = findMarker(badDri, 0xDD);
        if (dri != std::string::npos) {
            badDri[dri + 1] = 3; // invalid DRI segment length
            if (dec.decodeToNv12(badDri.data(), badDri.size(), t)) { std::cerr << "Expected false on corrupt DRI length\n"; return false; }
        }
    }

    // Wrong RST marker sequence and trailing RST marker after EOI/last interval (serial & parallel).
    {
        std::vector<uint8_t> badRst = base.jpeg;
        for (size_t i = findMarker(badRst, 0xDA); i + 1 < badRst.size(); ++i) {
            if (badRst[i] == 0xFF && badRst[i + 1] == 0xD0) { badRst[i + 1] = 0xD2; break; }
        }
        if (dec.decodeToNv12(badRst.data(), badRst.size(), t)) { std::cerr << "Expected false on out-of-order RST\n"; return false; }

        std::vector<uint8_t> extraRst = base.jpeg;
        extraRst.insert(extraRst.end() - 2, { 0xFF, 0xD0 });
        if (dec.decodeToNv12(extraRst.data(), extraRst.size(), t)) { std::cerr << "Expected false on extra trailing RST\n"; return false; }
    }

    // Adversarial RST marker flood (200k markers vs 8 expected intervals) must fail fast with bounded memory.
    {
        const SynthFrame parBase = makeSyntheticJpeg({512, 256, 422, 128, true, true, 2, false});
        std::vector<uint8_t> flood;
        const size_t sos = findMarker(parBase.jpeg, 0xDA);
        const size_t scanStart = sos + 12;
        flood.assign(parBase.jpeg.begin(), parBase.jpeg.begin() + ptrdiff_t(scanStart));
        flood.reserve(flood.size() + 400004);
        for (unsigned i = 0; i < 200000u; ++i) {
            flood.push_back(0xFF);
            flood.push_back(uint8_t(0xD0u + (i & 7u)));
        }
        flood.push_back(0xFF); flood.push_back(0xD9);
        std::vector<uint8_t> py(512u * 256u, 0), puv(512u * 128u, 0);
        FastMjpegTarget pt{py.data(), 512, puv.data(), 512, 512, 256, nullptr, 0, 0};
        if (dec.decodeToNv12(flood.data(), flood.size(), pt)) { std::cerr << "Expected false on RST flood\n"; return false; }
    }

    // Deterministic PRNG mutation/truncation/random-byte fuzz corpus (must never crash or hang).
    {
        uint32_t rng = 0x13579BDFu;
        const auto nextRng = [&]() -> uint32_t {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            return rng;
        };
        const SynthFrame seeds[3] = {
            base,
            makeSyntheticJpeg({64, 64, 420, 0, true, true, 2, false}),
            makeSyntheticJpeg({64, 64, 444, 4, false, true, 2, false}),
        };
        // Exhaustive header/prefix truncations on first 200 bytes.
        for (size_t cut = 0; cut < std::min<size_t>(base.jpeg.size(), 200); ++cut) {
            (void)dec.decodeToNv12(base.jpeg.data(), cut, t);
        }
        for (int iter = 0; iter < 200; ++iter) {
            std::vector<uint8_t> buf;
            if ((iter & 3) == 0) {
                const size_t len = 2 + (nextRng() % 512);
                buf.resize(len);
                buf[0] = 0xFF; buf[1] = 0xD8;
                for (size_t i = 2; i < len; ++i) buf[i] = uint8_t(nextRng());
            } else {
                buf = seeds[iter % 3].jpeg;
                const unsigned flips = 1u + (nextRng() % 8u);
                for (unsigned f = 0; f < flips; ++f) {
                    const size_t idx = nextRng() % buf.size();
                    buf[idx] ^= uint8_t(1u << (nextRng() & 7u));
                }
                if ((nextRng() & 3u) == 0u && buf.size() > 4) {
                    buf.resize(nextRng() % buf.size());
                }
            }
            (void)dec.decodeToNv12(buf.data(), buf.size(), t);
        }
    }

    return true;
}

bool testSyntheticRoundTrip(const SynthOptions& opt, const char* label, bool expectParallel = false)
{
    const SynthFrame sf = makeSyntheticJpeg(opt);
    const int stride = int((opt.width + 255u) & ~255u);
    std::vector<uint8_t> refY(size_t(stride) * opt.height, 0xCD);
    std::vector<uint8_t> refUV(size_t(stride) * (opt.height / 2u), 0xCD);
    std::vector<uint8_t> refProxy(64 * 36, 0xCD);

    FastMjpegTarget refT{};
    refT.yPlane = refY.data(); refT.yStride = stride;
    refT.uvPlane = refUV.data(); refT.uvStride = stride;
    refT.width = opt.width; refT.height = opt.height;
    refT.proxy = refProxy.data(); refT.proxyWidth = 64; refT.proxyHeight = 36;

    FastMjpegDecoder dec1(1);
    FastMjpegFrameInfo info1{};
    if (!dec1.decodeToNv12(sf.jpeg.data(), sf.jpeg.size(), refT, &info1)) {
        std::cerr << label << ": decode(1) failed\n";
        return false;
    }
    if (info1.width != opt.width || info1.height != opt.height ||
        info1.chromaSubsampling != opt.subsampling || info1.restartInterval != opt.dri ||
        info1.workersUsed != 1u) {
        std::cerr << label << ": unexpected FrameInfo\n";
        return false;
    }
    if (!verifyProxyParity(refY.data(), stride, opt.width, opt.height, refProxy.data(), 64, 36)) {
        std::cerr << label << ": proxy parity failed\n";
        return false;
    }
    // Check decoded pixels closely match source (qVal=1..2 -> <= 2 LSB).
    const int maxTol = int(opt.qVal) + 2;
    for (unsigned y = 0; y < opt.height; ++y) {
        for (unsigned x = 0; x < opt.width; ++x) {
            const int diff = std::abs(int(refY[size_t(y) * size_t(stride) + x]) - int(sf.expY[size_t(y) * opt.width + x]));
            if (diff > maxTol) {
                std::cerr << label << ": Y mismatch at (" << x << "," << y << ") diff=" << diff << "\n";
                return false;
            }
        }
        // Padding past width must remain untouched (0xCD).
        for (unsigned x = opt.width; x < unsigned(stride); ++x) {
            if (refY[size_t(y) * size_t(stride) + x] != 0xCD) {
                std::cerr << label << ": Y stride overwrite at (" << x << "," << y << ")\n";
                return false;
            }
        }
    }
    for (unsigned r = 0; r < opt.height / 2u; ++r) {
        for (unsigned x = 0; x < opt.width; ++x) {
            const int diff = std::abs(int(refUV[size_t(r) * size_t(stride) + x]) - int(sf.expUV[size_t(r) * opt.width + x]));
            if (diff > maxTol) {
                std::cerr << label << ": UV mismatch at (" << x << "," << r << ") diff=" << diff << "\n";
                return false;
            }
        }
        for (unsigned x = opt.width; x < unsigned(stride); ++x) {
            if (refUV[size_t(r) * size_t(stride) + x] != 0xCD) {
                std::cerr << label << ": UV stride overwrite at (" << x << "," << r << ")\n";
                return false;
            }
        }
    }

    // Multi-worker bit-exact parity (including workerCount > usedWorkers case with 16).
    bool sawParallel = false;
    std::vector<uint8_t> yBuf(refY.size()), uvBuf(refUV.size()), pBuf(refProxy.size());
    for (unsigned w : { 2u, 4u, 8u, 16u }) {
        std::fill(yBuf.begin(), yBuf.end(), uint8_t(0xCD));
        std::fill(uvBuf.begin(), uvBuf.end(), uint8_t(0xCD));
        std::fill(pBuf.begin(), pBuf.end(), uint8_t(0xCD));
        FastMjpegTarget t = refT;
        t.yPlane = yBuf.data(); t.uvPlane = uvBuf.data(); t.proxy = pBuf.data();
        FastMjpegDecoder dec(w);
        FastMjpegFrameInfo info{};
        if (!dec.decodeToNv12(sf.jpeg.data(), sf.jpeg.size(), t, &info)) {
            std::cerr << label << ": decode(" << w << ") failed\n";
            return false;
        }
        if (info.workersUsed > 1u) sawParallel = true;
        if (dec.lastDecodeWasParallel() != (info.workersUsed > 1u)) {
            std::cerr << label << ": lastDecodeWasParallel mismatch\n";
            return false;
        }
        if (yBuf != refY || uvBuf != refUV || pBuf != refProxy) {
            std::cerr << label << ": parity failed for workers=" << w << "\n";
            return false;
        }
    }
    if (expectParallel && !sawParallel) {
        std::cerr << label << ": expected parallel decode path to run\n";
        return false;
    }
    return true;
}

bool testOmittedDhtParity()
{
    SynthOptions base{};
    base.width = 64; base.height = 48; base.subsampling = 422; base.dri = 2; base.qVal = 1; base.includeDht = true;
    SynthOptions noDht = base;
    noDht.includeDht = false;
    const SynthFrame f1 = makeSyntheticJpeg(base);
    const SynthFrame f2 = makeSyntheticJpeg(noDht);

    std::vector<uint8_t> y1(256 * 48, 0), uv1(256 * 24, 0), y2(256 * 48, 0), uv2(256 * 24, 0);
    FastMjpegTarget t1{y1.data(), 256, uv1.data(), 256, 64, 48, nullptr, 0, 0};
    FastMjpegTarget t2{y2.data(), 256, uv2.data(), 256, 64, 48, nullptr, 0, 0};
    FastMjpegDecoder d1(4), d2(4);
    if (!d1.decodeToNv12(f1.jpeg.data(), f1.jpeg.size(), t1)) { std::cerr << "omitted-DHT: ref decode failed\n"; return false; }
    if (!d2.decodeToNv12(f2.jpeg.data(), f2.jpeg.size(), t2)) { std::cerr << "omitted-DHT: no-DHT decode failed\n"; return false; }
    if (y1 != y2 || uv1 != uv2) { std::cerr << "omitted-DHT: output mismatch\n"; return false; }
    return true;
}

// Regression: a malformed frame containing modified DQT/DHT before failing
// header parsing must NOT overwrite the decoder's persistent tables.
bool testTableIsolationOnFailedHeader()
{
    SynthOptions opt{};
    opt.width = 64; opt.height = 48; opt.subsampling = 422; opt.dri = 0; opt.qVal = 2;
    opt.includeDqt = true; opt.includeDht = true;
    const SynthFrame good = makeSyntheticJpeg(opt);

    SynthOptions reuse = opt;
    reuse.includeDqt = false;
    reuse.includeDht = false;
    const SynthFrame goodReuse = makeSyntheticJpeg(reuse);

    // Malformed frame: valid SOI, poisoned DQT (qVal=25), poisoned DHT (swapped DC codes), then truncated before SOS.
    std::vector<uint8_t> bad;
    bad.push_back(0xFF); bad.push_back(0xD8);
    appendDqt(bad, 0, 25);
    appendDqt(bad, 1, 25);
    uint8_t badDcVals[12] = {11,10,9,8,7,6,5,4,3,2,1,0};
    appendDht(bad, 0x00, kStdDcLumBits, badDcVals, 12);
    appendDht(bad, 0x01, kStdDcChrBits, badDcVals, 12);
    // Truncated progressive SOF2 marker (declined cleanly).
    bad.push_back(0xFF); bad.push_back(0xC2);
    bad.push_back(0x00); bad.push_back(0x11);
    bad.push_back(8); bad.push_back(0); bad.push_back(48); bad.push_back(0); bad.push_back(64);
    bad.push_back(3);
    bad.push_back(1); bad.push_back(0x21); bad.push_back(0);
    bad.push_back(2); bad.push_back(0x11); bad.push_back(1);
    bad.push_back(3); bad.push_back(0x11); bad.push_back(1);
    bad.push_back(0xFF); bad.push_back(0xD9);

    std::vector<uint8_t> y1(256 * 48, 0), uv1(256 * 24, 0), y2(256 * 48, 0), uv2(256 * 24, 0);
    FastMjpegTarget t1{y1.data(), 256, uv1.data(), 256, 64, 48, nullptr, 0, 0};
    FastMjpegTarget t2{y2.data(), 256, uv2.data(), 256, 64, 48, nullptr, 0, 0};
    FastMjpegDecoder dec(1);
    if (!dec.decodeToNv12(good.jpeg.data(), good.jpeg.size(), t1)) {
        std::cerr << "table-isolation: initial valid decode failed\n";
        return false;
    }
    if (dec.decodeToNv12(bad.data(), bad.size(), t2)) {
        std::cerr << "table-isolation: poisoned frame unexpectedly succeeded\n";
        return false;
    }
    if (!dec.decodeToNv12(goodReuse.jpeg.data(), goodReuse.jpeg.size(), t2)) {
        std::cerr << "table-isolation: follow-up decode failed (DHT/DQT corrupted)\n";
        return false;
    }
    if (y1 != y2 || uv1 != uv2) {
        std::cerr << "table-isolation: follow-up pixels changed (DQT/DHT leaked from failed frame)\n";
        return false;
    }
    return true;
}

// Exercises shrinking/growing usedWorkers on a single decoder instance across
// both single-barrier and two-barrier (parallelScan >= 256 KiB) paths, ending
// with idle workers parked at a stale epoch to verify ~FastMjpegDecoder joins.
bool testWorkerShrinkGrow()
{
    const SynthFrame fAll = makeSyntheticJpeg({512, 256, 422, 1, true, true, 2, false});
    const SynthFrame fHalf = makeSyntheticJpeg({512, 256, 422, 128, true, true, 2, false});
    const SynthFrame fOne = makeSyntheticJpeg({512, 256, 422, 0, true, true, 2, false});

    std::vector<uint8_t> fAllBig = fAll.jpeg;
    std::vector<uint8_t> fHalfBig = fHalf.jpeg;
    fAllBig.resize(fAllBig.size() + 280u * 1024u, 0u);
    fHalfBig.resize(fHalfBig.size() + 280u * 1024u, 0u);

    std::vector<uint8_t> refY(512u * 256u, 0), refUV(512u * 128u, 0);
    std::vector<uint8_t> y(refY.size(), 0), uv(refUV.size(), 0);
    FastMjpegTarget refT{refY.data(), 512, refUV.data(), 512, 512, 256, nullptr, 0, 0};
    FastMjpegTarget t{y.data(), 512, uv.data(), 512, 512, 256, nullptr, 0, 0};
    {
        FastMjpegDecoder refDec(1);
        if (!refDec.decodeToNv12(fAll.jpeg.data(), fAll.jpeg.size(), refT)) {
            std::cerr << "worker-shrink-grow: reference decode failed\n";
            return false;
        }
    }

    const struct Step { const std::vector<uint8_t>* buf; unsigned expectWorkers; } steps[] = {
        { &fAll.jpeg, 16u }, { &fHalf.jpeg, 8u }, { &fOne.jpeg, 1u },
        { &fAllBig, 16u }, { &fHalfBig, 8u }, { &fOne.jpeg, 1u },
        { &fAllBig, 16u }, { &fHalf.jpeg, 8u },
    };
    {
        FastMjpegDecoder dec(16);
        for (int round = 0; round < 3; ++round) {
            for (const Step& s : steps) {
                std::fill(y.begin(), y.end(), uint8_t(0));
                std::fill(uv.begin(), uv.end(), uint8_t(0));
                FastMjpegFrameInfo info{};
                if (!dec.decodeToNv12(s.buf->data(), s.buf->size(), t, &info)) {
                    std::cerr << "worker-shrink-grow: decode failed round=" << round
                              << " expectWorkers=" << s.expectWorkers << "\n";
                    return false;
                }
                if (info.workersUsed != s.expectWorkers) {
                    std::cerr << "worker-shrink-grow: workersUsed=" << info.workersUsed
                              << " expected=" << s.expectWorkers << "\n";
                    return false;
                }
                if (y != refY || uv != refUV) {
                    std::cerr << "worker-shrink-grow: pixel mismatch expectWorkers="
                              << s.expectWorkers << "\n";
                    return false;
                }
            }
        }
    }
    return true;
}

bool testAllSynthetic()
{
    if (!testSyntheticRoundTrip({64, 48, 422, 0, true, true, 1, false}, "422-nodri")) return false;
    if (!testSyntheticRoundTrip({64, 48, 420, 0, true, true, 1, false}, "420-nodri")) return false;
    if (!testSyntheticRoundTrip({64, 48, 444, 0, true, true, 1, false}, "444-nodri")) return false;
    if (!testSyntheticRoundTrip({18, 10, 422, 0, true, true, 1, false}, "422-edge-18x10")) return false;
    if (!testSyntheticRoundTrip({34, 26, 420, 0, true, true, 1, false}, "420-edge-34x26")) return false;
    if (!testSyntheticRoundTrip({18, 10, 444, 0, true, true, 1, false}, "444-edge-18x10")) return false;
    // Large enough (>= 512 MCUs) to exercise parallel slicing across workers.
    if (!testSyntheticRoundTrip({512, 256, 422, 1, true, true, 2, false}, "422-dri1-par", true)) return false;
    if (!testSyntheticRoundTrip({514, 258, 422, 1, true, true, 2, false}, "422-dri1-edge-par", true)) return false;
    // mcuCols = 32, dri = 7 -> non-divisible interval count (32*32=1024 -> 147 intervals).
    if (!testSyntheticRoundTrip({512, 256, 422, 7, true, true, 2, false}, "422-dri7-nondiv-par", true)) return false;
    // totalIntervals = 8, workerCount = 16 -> exercises usedWorkers < workerCount.
    if (!testSyntheticRoundTrip({512, 256, 422, 128, true, true, 2, false}, "422-8intervals-par", true)) return false;
    // 4:2:0 parallel (512x512 -> 32x32 = 1024 MCUs).
    if (!testSyntheticRoundTrip({512, 512, 420, 1, true, true, 2, false}, "420-dri1-par", true)) return false;
    // 4:4:4 parallel (256x128 -> 32x16 = 512 MCUs).
    if (!testSyntheticRoundTrip({256, 128, 444, 1, true, true, 2, false}, "444-dri1-par", true)) return false;
    // Skewed complexity (top half flat, bottom half dense AC).
    if (!testSyntheticRoundTrip({512, 256, 422, 1, true, true, 2, true}, "422-dri1-skewed-par", true)) return false;
    if (!testOmittedDhtParity()) return false;
    if (!testTableIsolationOnFailedHeader()) return false;
    if (!testWorkerShrinkGrow()) return false;
    return true;
}

void printBenchStats(const char* tag, unsigned workers, unsigned used, std::vector<double>& times)
{
    std::sort(times.begin(), times.end());
    double sum = 0;
    for (double v : times) sum += v;
    const double mean = sum / double(times.size());
    const double p50 = times[times.size() / 2];
    const double p95 = times[std::min(times.size() - 1, size_t(double(times.size()) * 0.95))];
    const double p99 = times[std::min(times.size() - 1, size_t(double(times.size()) * 0.99))];
    std::printf("  [%s] workers=%u (used=%u)  mean=%.3f ms  p50=%.3f ms  p95=%.3f ms  p99=%.3f ms  fps=%.1f\n",
        tag, workers, used, mean, p50, p95, p99, 1000.0 / mean);
}

int runBench(const std::string& path, unsigned width, unsigned height, int iterations,
    const std::string& dumpPath, bool includeWc)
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
        for (int w = 0; w < 5; ++w) {
            if (!dec.decodeToNv12(jpg.data(), jpg.size(), t, &info)) {
                std::cerr << "Warmup failed for workers=" << workers << "\n";
                return 6;
            }
        }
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
        printBenchStats("cached", workers, info.workersUsed, times);
    }

    if (includeWc) {
#if defined(_WIN32)
        const size_t yBytes = refY.size();
        const size_t uvOffset = (yBytes + 511u) & ~size_t(511u);
        const size_t totalBytes = uvOffset + refUV.size();
        auto* wc = static_cast<uint8_t*>(VirtualAlloc(nullptr, totalBytes,
            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_WRITECOMBINE));
        if (!wc) {
            std::cout << "  [wc] VirtualAlloc(PAGE_WRITECOMBINE) unavailable (err=" << GetLastError() << ")\n";
        } else {
            FastMjpegTarget wcT = refTarget;
            wcT.yPlane = wc;
            wcT.uvPlane = wc + uvOffset;
            wcT.proxy = proxy.data();
            for (unsigned workers : { 1u, 2u, 4u, 8u }) {
                FastMjpegDecoder dec(workers);
                FastMjpegFrameInfo info{};
                for (int w = 0; w < 5; ++w) {
                    if (!dec.decodeToNv12(jpg.data(), jpg.size(), wcT, &info)) {
                        std::cerr << "WC warmup failed for workers=" << workers << "\n";
                        VirtualFree(wc, 0, MEM_RELEASE);
                        return 9;
                    }
                }
                std::memcpy(y.data(), wc, yBytes);
                std::memcpy(uv.data(), wc + uvOffset, refUV.size());
                for (unsigned r = 0; r < height; ++r) {
                    if (std::memcmp(y.data() + size_t(r) * size_t(stride),
                                    refY.data() + size_t(r) * size_t(stride), width) != 0) {
                        std::cerr << "WC Y parity FAILED for workers=" << workers << "\n";
                        VirtualFree(wc, 0, MEM_RELEASE);
                        return 10;
                    }
                }
                for (unsigned r = 0; r < height / 2u; ++r) {
                    if (std::memcmp(uv.data() + size_t(r) * size_t(stride),
                                    refUV.data() + size_t(r) * size_t(stride), width) != 0) {
                        std::cerr << "WC UV parity FAILED for workers=" << workers << "\n";
                        VirtualFree(wc, 0, MEM_RELEASE);
                        return 10;
                    }
                }
                if (proxy != refProxy) {
                    std::cerr << "WC proxy parity FAILED for workers=" << workers << "\n";
                    VirtualFree(wc, 0, MEM_RELEASE);
                    return 10;
                }
                std::vector<double> times;
                times.reserve(size_t(iterations));
                for (int i = 0; i < iterations; ++i) {
                    const auto t0 = std::chrono::steady_clock::now();
                    const bool ok = dec.decodeToNv12(jpg.data(), jpg.size(), wcT, &info);
                    const auto t1 = std::chrono::steady_clock::now();
                    if (!ok) {
                        std::cerr << "WC decode failed on iter " << i << " workers=" << workers << "\n";
                        VirtualFree(wc, 0, MEM_RELEASE);
                        return 11;
                    }
                    times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
                }
                printBenchStats("wc", workers, info.workersUsed, times);
            }
            VirtualFree(wc, 0, MEM_RELEASE);
        }
#else
        std::cout << "  [wc] unsupported on non-Windows\n";
#endif
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    if (!testMalformedInputs()) return 1;
    if (argc >= 5 && (std::string(argv[1]) == "--bench" || std::string(argv[1]) == "--bench-wc")) {
        const bool includeWc = std::string(argv[1]) == "--bench-wc";
        const std::string path = argv[2];
        const unsigned w = unsigned(std::strtoul(argv[3], nullptr, 10));
        const unsigned h = unsigned(std::strtoul(argv[4], nullptr, 10));
        const int iters = argc >= 6 ? std::atoi(argv[5]) : 60;
        const std::string dump = argc >= 7 ? argv[6] : "";
        return runBench(path, w, h, iters, dump, includeWc);
    }
    if (!testAllSynthetic()) return 12;
    std::cout << "veyra_fast_mjpeg_tests: PASS (malformed + synthetic 422/420/444/edge/DRI/no-DHT/table-isolation/shrink-grow checks passed)\n";
    return 0;
}
