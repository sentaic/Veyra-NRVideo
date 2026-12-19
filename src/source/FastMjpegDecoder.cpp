#include "veyra/source/FastMjpegDecoder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <immintrin.h>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace veyra::source {

namespace {

constexpr int kFastHuffBits = 10;
constexpr int kFastHuffSize = 1 << kFastHuffBits;

// Per-worker L1-cached strip buffer width in pixels (16 MCUs for 4:2:2/4:2:0,
// 32 MCUs for 4:4:4). 256 bytes aligns cleanly with D3D12 upload row pitch and
// flushes 4 full 64-byte write-combining cache lines per row sequentially so
// x86 write-combining buffers are never thrashed by strided per-MCU writes.
constexpr unsigned kStripWidth = 256;

// Below this entropy-coded payload size, scanning once on the calling thread
// avoids a second cross-thread barrier when dispatching parallel decode.
constexpr size_t kParallelScanMinBytes = 256 * 1024;

// Bounded spin counts before yielding/parking on std::atomic::wait so a
// preempted worker never stalls peers at 100% CPU.
constexpr int kBarrierSpinIters = 512;
constexpr int kBarrierYieldIters = 4;

// Standard JPEG zigzag order mapped directly into TRANSPOSED 8x8 layout
// (natural index = col * 8 + row). Pass 1 transforms horizontal rows across
// lanes, one SSE2 8x8 transpose swaps axes, and Pass 2 produces row-major pixels.
constexpr uint8_t kZigzagTransposed[64] = {
     0,  8,  1,  2,  9, 16, 24, 17,
    10,  3,  4, 11, 18, 25, 32, 40,
    33, 26, 19, 12,  5,  6, 13, 20,
    27, 34, 41, 48, 56, 49, 42, 35,
    28, 21, 14,  7, 15, 22, 29, 36,
    43, 50, 57, 58, 51, 44, 37, 30,
    23, 31, 38, 45, 52, 59, 60, 53,
    46, 39, 47, 54, 61, 62, 55, 63,
};

// ITU-T T.81 Annex K standard Huffman tables used by UVC MJPEG cameras that
// omit DHT segments.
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

bool detectAvx2()
{
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    int regs[4] = {};
    __cpuid(regs, 0);
    if (regs[0] < 7) return false;
    __cpuid(regs, 1);
    const bool hasOsxsave = (regs[2] & (1 << 27)) != 0;
    const bool hasAvx = (regs[2] & (1 << 28)) != 0;
    if (!hasOsxsave || !hasAvx) return false;
    const unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ull) != 0x6ull) return false;
    __cpuidex(regs, 7, 0);
    return (regs[1] & (1 << 5)) != 0;
#else
    return false;
#endif
}

bool hasAvx2()
{
    static const bool supported = detectAvx2();
    return supported;
}

bool validateHuffSpec(const uint8_t bits[16], uint16_t count)
{
    if (count > 256) return false;
    int32_t code = 0;
    int32_t idx = 0;
    for (int len = 1; len <= 16; ++len) {
        const int n = bits[len - 1];
        if (idx + n > count) return false;
        if (code + n > (1 << len)) return false;
        if (len <= kFastHuffBits && n > 0) {
            const int shift = kFastHuffBits - len;
            const int repeat = 1 << shift;
            const int lastBase = (code + n - 1) << shift;
            if (lastBase + repeat > kFastHuffSize) return false;
        }
        code = (code + n) << 1;
        idx += n;
    }
    return idx == count;
}

struct HuffTable {
    bool valid = false;
    uint8_t rawBits[16] = {};
    uint8_t rawVals[256] = {};
    uint16_t rawValCount = 0;

    // Fast kFastHuffBits-bit lookup: (len << 8) | symbol; 0 means code > kFastHuffBits bits.
    uint16_t fast[kFastHuffSize] = {};
    // Fused AC lookup (symbol + magnitude extension when len + size <= kFastHuffBits):
    //   0             -> miss (fall back to fast/slow Huffman + receiveExtend)
    //   (val<<16)     -> signed AC value; 0 means EOB
    //   (total<<4)    -> bits consumed (len + size, or len for EOB)
    //   (run)         -> zero run length (0..15)
    int32_t fastAc[kFastHuffSize] = {};
    int32_t maxCode[18] = {};
    int32_t valOffset[18] = {};
    uint8_t values[256] = {};

    bool build(const uint8_t bits[16], const uint8_t* vals, uint16_t count)
    {
        if (count > 256) return false;
        if (valid && rawValCount == count &&
            std::memcmp(rawBits, bits, 16) == 0 &&
            (count == 0 || std::memcmp(rawVals, vals, count) == 0)) {
            return true;
        }
        if (!validateHuffSpec(bits, count)) return false;

        std::memset(fast, 0, sizeof(fast));
        std::memset(fastAc, 0, sizeof(fastAc));
        std::memcpy(rawBits, bits, 16);
        if (count) {
            std::memcpy(rawVals, vals, count);
            std::memcpy(values, vals, count);
        }
        rawValCount = count;

        int32_t code = 0;
        int32_t idx = 0;
        for (int len = 1; len <= 16; ++len) {
            const int n = bits[len - 1];
            if (n == 0) {
                maxCode[len] = -1;
                valOffset[len] = 0;
            } else {
                valOffset[len] = idx - code;
                if (len <= kFastHuffBits) {
                    const int shift = kFastHuffBits - len;
                    const int repeat = 1 << shift;
                    for (int i = 0; i < n; ++i) {
                        const uint8_t sym = vals[idx + i];
                        const uint16_t entry = uint16_t((len << 8) | sym);
                        const int base = (code + i) << shift;
                        for (int r = 0; r < repeat; ++r) fast[base + r] = entry;
                        if (sym == 0x00u) {
                            const int32_t acEntry = len << 4;
                            for (int r = 0; r < repeat; ++r) fastAc[base + r] = acEntry;
                        } else {
                            const int run = sym >> 4;
                            const int size = sym & 0x0F;
                            const int total = len + size;
                            if (size != 0 && total <= kFastHuffBits) {
                                const int acShift = kFastHuffBits - total;
                                const int acRepeat = 1 << acShift;
                                const int half = 1 << (size - 1);
                                const int nExtra = 1 << size;
                                for (int extra = 0; extra < nExtra; ++extra) {
                                    const int val = extra < half ? (extra + (int(~0u << size) + 1)) : extra;
                                    const int32_t acEntry = int32_t(uint32_t(val) << 16) | (total << 4) | run;
                                    const int acBase = (((code + i) << size) | extra) << acShift;
                                    for (int r = 0; r < acRepeat; ++r) fastAc[acBase + r] = acEntry;
                                }
                            }
                        }
                    }
                }
                code += n;
                idx += n;
                maxCode[len] = code - 1;
            }
            code <<= 1;
        }
        maxCode[17] = 0x7FFFFFFF;
        valid = true;
        return true;
    }
};

struct QuantTable {
    bool valid = false;
    int16_t zigzag[64] = {};
};

inline uint32_t bswap32(uint32_t v)
{
#if defined(_MSC_VER)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
}

inline uint64_t bswap64(uint64_t v)
{
#if defined(_MSC_VER)
    return _byteswap_uint64(v);
#else
    return __builtin_bswap64(v);
#endif
}

// MSB-first JPEG entropy bit reader.
// Invariant: valid bits occupy the top `bitCount` bits of `bitBuf`; all lower
// `64 - bitCount` bits are zero. `ptr` never advances past a non-stuffed
// `0xFF` marker byte and always rests on a whole entropy-coded byte boundary.
struct BitReader {
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    const uint8_t* safeEnd8 = nullptr;
    uint64_t bitBuf = 0;
    int bitCount = 0;
    bool eof = false;

    BitReader(const uint8_t* begin, const uint8_t* finish)
        : ptr(begin), end(finish),
          safeEnd8(size_t(finish - begin) >= 8u ? (finish - 7) : begin) {}

#if defined(_MSC_VER)
    __declspec(noinline)
#endif
    void refillSlow()
    {
        if (eof) return;
        if (bitCount <= 32 && ptr + 4 <= end) {
            uint32_t w;
            std::memcpy(&w, ptr, 4);
            const uint32_t inv = ~w;
            if (((inv - 0x01010101u) & ~inv & 0x80808080u) == 0u) {
                bitBuf |= uint64_t(bswap32(w)) << (32 - bitCount);
                bitCount += 32;
                ptr += 4;
                return;
            }
        }
        while (bitCount <= 56) {
            if (ptr >= end) { eof = true; safeEnd8 = ptr; return; }
            const uint8_t b = *ptr++;
            if (b == 0xFFu) {
                if (ptr >= end) { eof = true; safeEnd8 = ptr; return; }
                const uint8_t next = *ptr++;
                if (next != 0x00u) { ptr -= 2; eof = true; safeEnd8 = ptr; return; }
            }
            bitBuf |= uint64_t(b) << (56 - bitCount);
            bitCount += 8;
        }
    }

    __forceinline void refill()
    {
        if (bitCount > 32 || eof) return;
        if (ptr + 4 <= end) {
            uint32_t w;
            std::memcpy(&w, ptr, 4);
            const uint32_t inv = ~w;
            if (((inv - 0x01010101u) & ~inv & 0x80808080u) == 0u) {
                bitBuf |= uint64_t(bswap32(w)) << (32 - bitCount);
                bitCount += 32;
                ptr += 4;
                return;
            }
        }
        refillSlow();
    }

    #if defined(_MSC_VER)
    __declspec(noinline)
    #endif
    static int decodeHuffSlow(const HuffTable& table, uint64_t& buf, int& count)
    {
        const uint32_t code16 = uint32_t(buf >> 48);
        for (int len = kFastHuffBits + 1; len <= 16; ++len) {
            const int32_t c = int32_t(code16 >> (16 - len));
            if (c <= table.maxCode[len]) {
                if (len > count) return -1;
                buf <<= len;
                count -= len;
                const int idx = c + table.valOffset[len];
                if (unsigned(idx) >= 256u) return -1;
                return table.values[idx];
            }
        }
        return -1;
    }

    __forceinline int decodeHuff(const HuffTable& table)
    {
        if (bitCount < 16) refill();
        const uint16_t entry = table.fast[bitBuf >> (64 - kFastHuffBits)];
        if (entry) {
            const int len = entry >> 8;
            if (len > bitCount) return -1;
            bitBuf <<= len;
            bitCount -= len;
            return entry & 0xFF;
        }
        return decodeHuffSlow(table, bitBuf, bitCount);
    }

    __forceinline bool receiveExtendChecked(int nbits, int& out)
    {
        if (nbits == 0) { out = 0; return true; }
        if (bitCount < nbits) refill();
        if (bitCount < nbits) return false;
        const int32_t negMask = ~int32_t(int64_t(bitBuf) >> 63);
        const int v = int(bitBuf >> (64 - nbits));
        bitBuf <<= nbits;
        bitCount -= nbits;
        out = v + (negMask & (int(~0u << nbits) + 1));
        return true;
    }

    // Advance past the expected RSTn marker after finishing a restart interval.
    __forceinline bool consumeRestartMarker(uint8_t expectedMod)
    {
        const uint8_t wanted = uint8_t(0xD0u + expectedMod);
        if (ptr + 2 <= end && ptr[0] == 0xFFu && ptr[1] == wanted) {
            ptr += 2;
            bitBuf = 0;
            bitCount = 0;
            eof = false;
            safeEnd8 = size_t(end - ptr) >= 8u ? (end - 7) : ptr;
            return true;
        }
        while (ptr < end) {
            if (*ptr != 0xFFu) { ++ptr; continue; }
            while (ptr < end && *ptr == 0xFFu) ++ptr;
            if (ptr >= end) return false;
            const uint8_t m = *ptr++;
            if (m == 0x00u) continue;
            if (m != wanted) return false;
            bitBuf = 0;
            bitCount = 0;
            eof = false;
            safeEnd8 = size_t(end - ptr) >= 8u ? (end - 7) : ptr;
            return true;
        }
        return false;
    }

    // After the final restart interval in single-pass mode, verify no extra
    // RST or unexpected marker appears before EOI / end-of-buffer.
    bool verifyNoExtraMarkersBeforeEoi()
    {
        while (ptr < end) {
            if (*ptr != 0xFFu) { ++ptr; continue; }
            while (ptr < end && *ptr == 0xFFu) ++ptr;
            if (ptr >= end) return true;
            const uint8_t m = *ptr++;
            if (m == 0x00u) continue;
            return m == 0xD9u;
        }
        return true;
    }
};

// Pack two int16 constants (lo, hi) for _mm_madd_epi16.
constexpr int32_t packPair(int16_t a, int16_t b)
{
    return int32_t(uint32_t(uint16_t(a)) | (uint32_t(uint16_t(b)) << 16));
}

// Fast IEEE-1180-precision 8-point 1D IDCT across 8 parallel int16 lanes using
// SSE2 _mm_madd_epi16 pairwise dot products (~4x fewer instructions than 32-bit
// scalar/mul_epu32 widens, exact 32-bit accumulation, <= 1 LSB vs FFmpeg).
template <int Shift, bool Add128>
__forceinline void idct1d8(
    __m128i& r0, __m128i& r1, __m128i& r2, __m128i& r3,
    __m128i& r4, __m128i& r5, __m128i& r6, __m128i& r7)
{
    // Exact 13-bit orthonormal DCT-II basis constants: round(sqrt(2) * 8192 * cos(m*pi/16))
    const __m128i c04_p = _mm_set1_epi32(packPair( 8192,  8192));
    const __m128i c04_m = _mm_set1_epi32(packPair( 8192, -8192));
    const __m128i c26_a = _mm_set1_epi32(packPair(10703,  4433));
    const __m128i c26_b = _mm_set1_epi32(packPair( 4433,-10703));

    const __m128i c13_0 = _mm_set1_epi32(packPair(11363,  9633));
    const __m128i c57_0 = _mm_set1_epi32(packPair( 6436,  2260));
    const __m128i c13_1 = _mm_set1_epi32(packPair( 9633, -2260));
    const __m128i c57_1 = _mm_set1_epi32(packPair(-11363,-6436));
    const __m128i c13_2 = _mm_set1_epi32(packPair( 6436,-11363));
    const __m128i c57_2 = _mm_set1_epi32(packPair( 2260,  9633));
    const __m128i c13_3 = _mm_set1_epi32(packPair( 2260, -6436));
    const __m128i c57_3 = _mm_set1_epi32(packPair( 9633,-11363));

    const __m128i round = _mm_set1_epi32((1 << (Shift - 1)) + (Add128 ? (128 << Shift) : 0));

    const __m128i x04_lo = _mm_unpacklo_epi16(r0, r4);
    const __m128i x04_hi = _mm_unpackhi_epi16(r0, r4);
    const __m128i x26_lo = _mm_unpacklo_epi16(r2, r6);
    const __m128i x26_hi = _mm_unpackhi_epi16(r2, r6);

    const __m128i x13_lo = _mm_unpacklo_epi16(r1, r3);
    const __m128i x13_hi = _mm_unpackhi_epi16(r1, r3);
    const __m128i x57_lo = _mm_unpacklo_epi16(r5, r7);
    const __m128i x57_hi = _mm_unpackhi_epi16(r5, r7);

    const __m128i s0_lo = _mm_add_epi32(_mm_madd_epi16(x04_lo, c04_p), round);
    const __m128i s1_lo = _mm_add_epi32(_mm_madd_epi16(x04_lo, c04_m), round);
    const __m128i t3_lo = _mm_madd_epi16(x26_lo, c26_a);
    const __m128i t2_lo = _mm_madd_epi16(x26_lo, c26_b);
    const __m128i e0_lo = _mm_add_epi32(s0_lo, t3_lo);
    const __m128i e3_lo = _mm_sub_epi32(s0_lo, t3_lo);
    const __m128i e1_lo = _mm_add_epi32(s1_lo, t2_lo);
    const __m128i e2_lo = _mm_sub_epi32(s1_lo, t2_lo);

    const __m128i s0_hi = _mm_add_epi32(_mm_madd_epi16(x04_hi, c04_p), round);
    const __m128i s1_hi = _mm_add_epi32(_mm_madd_epi16(x04_hi, c04_m), round);
    const __m128i t3_hi = _mm_madd_epi16(x26_hi, c26_a);
    const __m128i t2_hi = _mm_madd_epi16(x26_hi, c26_b);
    const __m128i e0_hi = _mm_add_epi32(s0_hi, t3_hi);
    const __m128i e3_hi = _mm_sub_epi32(s0_hi, t3_hi);
    const __m128i e1_hi = _mm_add_epi32(s1_hi, t2_hi);
    const __m128i e2_hi = _mm_sub_epi32(s1_hi, t2_hi);

    const __m128i o0_lo = _mm_add_epi32(_mm_madd_epi16(x13_lo, c13_0), _mm_madd_epi16(x57_lo, c57_0));
    const __m128i o1_lo = _mm_add_epi32(_mm_madd_epi16(x13_lo, c13_1), _mm_madd_epi16(x57_lo, c57_1));
    const __m128i o2_lo = _mm_add_epi32(_mm_madd_epi16(x13_lo, c13_2), _mm_madd_epi16(x57_lo, c57_2));
    const __m128i o3_lo = _mm_add_epi32(_mm_madd_epi16(x13_lo, c13_3), _mm_madd_epi16(x57_lo, c57_3));

    const __m128i o0_hi = _mm_add_epi32(_mm_madd_epi16(x13_hi, c13_0), _mm_madd_epi16(x57_hi, c57_0));
    const __m128i o1_hi = _mm_add_epi32(_mm_madd_epi16(x13_hi, c13_1), _mm_madd_epi16(x57_hi, c57_1));
    const __m128i o2_hi = _mm_add_epi32(_mm_madd_epi16(x13_hi, c13_2), _mm_madd_epi16(x57_hi, c57_2));
    const __m128i o3_hi = _mm_add_epi32(_mm_madd_epi16(x13_hi, c13_3), _mm_madd_epi16(x57_hi, c57_3));

    r0 = _mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(e0_lo, o0_lo), Shift),
                         _mm_srai_epi32(_mm_add_epi32(e0_hi, o0_hi), Shift));
    r7 = _mm_packs_epi32(_mm_srai_epi32(_mm_sub_epi32(e0_lo, o0_lo), Shift),
                         _mm_srai_epi32(_mm_sub_epi32(e0_hi, o0_hi), Shift));
    r1 = _mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(e1_lo, o1_lo), Shift),
                         _mm_srai_epi32(_mm_add_epi32(e1_hi, o1_hi), Shift));
    r6 = _mm_packs_epi32(_mm_srai_epi32(_mm_sub_epi32(e1_lo, o1_lo), Shift),
                         _mm_srai_epi32(_mm_sub_epi32(e1_hi, o1_hi), Shift));
    r2 = _mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(e2_lo, o2_lo), Shift),
                         _mm_srai_epi32(_mm_add_epi32(e2_hi, o2_hi), Shift));
    r5 = _mm_packs_epi32(_mm_srai_epi32(_mm_sub_epi32(e2_lo, o2_lo), Shift),
                         _mm_srai_epi32(_mm_sub_epi32(e2_hi, o2_hi), Shift));
    r3 = _mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(e3_lo, o3_lo), Shift),
                         _mm_srai_epi32(_mm_add_epi32(e3_hi, o3_hi), Shift));
    r4 = _mm_packs_epi32(_mm_srai_epi32(_mm_sub_epi32(e3_lo, o3_lo), Shift),
                         _mm_srai_epi32(_mm_sub_epi32(e3_hi, o3_hi), Shift));
}

__forceinline void transpose8x8_epi16(
    __m128i& r0, __m128i& r1, __m128i& r2, __m128i& r3,
    __m128i& r4, __m128i& r5, __m128i& r6, __m128i& r7)
{
    const __m128i t0 = _mm_unpacklo_epi16(r0, r1);
    const __m128i t1 = _mm_unpackhi_epi16(r0, r1);
    const __m128i t2 = _mm_unpacklo_epi16(r2, r3);
    const __m128i t3 = _mm_unpackhi_epi16(r2, r3);
    const __m128i t4 = _mm_unpacklo_epi16(r4, r5);
    const __m128i t5 = _mm_unpackhi_epi16(r4, r5);
    const __m128i t6 = _mm_unpacklo_epi16(r6, r7);
    const __m128i t7 = _mm_unpackhi_epi16(r6, r7);

    const __m128i s0 = _mm_unpacklo_epi32(t0, t2);
    const __m128i s1 = _mm_unpackhi_epi32(t0, t2);
    const __m128i s2 = _mm_unpacklo_epi32(t1, t3);
    const __m128i s3 = _mm_unpackhi_epi32(t1, t3);
    const __m128i s4 = _mm_unpacklo_epi32(t4, t6);
    const __m128i s5 = _mm_unpackhi_epi32(t4, t6);
    const __m128i s6 = _mm_unpacklo_epi32(t5, t7);
    const __m128i s7 = _mm_unpackhi_epi32(t5, t7);

    r0 = _mm_unpacklo_epi64(s0, s4);
    r1 = _mm_unpackhi_epi64(s0, s4);
    r2 = _mm_unpacklo_epi64(s1, s5);
    r3 = _mm_unpackhi_epi64(s1, s5);
    r4 = _mm_unpacklo_epi64(s2, s6);
    r5 = _mm_unpackhi_epi64(s2, s6);
    r6 = _mm_unpacklo_epi64(s3, s7);
    r7 = _mm_unpackhi_epi64(s3, s7);
}

// Force-inlined 64-bit refill operating on caller's local register variables
// (avoids MSVC lambda closure spills and BitReader store-forwarding stalls).
__forceinline void fastRefill64(
    BitReader& br, const uint8_t*& ptr, const uint8_t*& safeEnd8, uint64_t& bitBuf, int& bitCount)
{
    if (ptr < safeEnd8) {
        uint64_t w;
        std::memcpy(&w, ptr, 8);
        const uint64_t inv = ~w;
        if (((inv - 0x0101010101010101ull) & w & 0x8080808080808080ull) == 0ull) {
            const int newCount = bitCount | 56;
            const int shiftMask = 64 - newCount;
            bitBuf |= (bswap64(w) >> bitCount) & (~0ull << shiftMask);
            ptr += 7 - (bitCount >> 3);
            bitCount = newCount;
            return;
        }
    }
    br.ptr = ptr;
    br.bitBuf = bitBuf;
    br.bitCount = bitCount;
    br.refillSlow();
    ptr = br.ptr;
    safeEnd8 = br.safeEnd8;
    bitBuf = br.bitBuf;
    bitCount = br.bitCount;
}

__forceinline int fastDecodeHuff(
    BitReader& br, const uint8_t*& ptr, const uint8_t*& safeEnd8, uint64_t& bitBuf, int& bitCount,
    const HuffTable& table)
{
    if (bitCount < 16) fastRefill64(br, ptr, safeEnd8, bitBuf, bitCount);
    const uint16_t entry = table.fast[bitBuf >> (64 - kFastHuffBits)];
    if (entry) {
        const int len = entry >> 8;
        if (len > bitCount) return -1;
        bitBuf <<= len;
        bitCount -= len;
        return entry & 0xFF;
    }
    return BitReader::decodeHuffSlow(table, bitBuf, bitCount);
}

__forceinline bool fastReceiveExtend(
    BitReader& br, const uint8_t*& ptr, const uint8_t*& safeEnd8, uint64_t& bitBuf, int& bitCount,
    int nbits, int& out)
{
    if (nbits == 0) { out = 0; return true; }
    if (bitCount < nbits) fastRefill64(br, ptr, safeEnd8, bitBuf, bitCount);
    if (bitCount < nbits) return false;
    const int32_t negMask = ~int32_t(int64_t(bitBuf) >> 63);
    const int v = int(bitBuf >> (64 - nbits));
    bitBuf <<= nbits;
    bitCount -= nbits;
    out = v + (negMask & (int(~0u << nbits) + 1));
    return true;
}

// Decode one 8x8 block's entropy stream into `coeff` (transposed zigzag order)
// while keeping hot BitReader state in local registers with 64-bit fast refills.
// Returns -1 on corrupt/truncated input, 0 for DC-only (dcValOut written, coeff
// untouched), or 1 when AC coefficients are present (coeff[0..63] populated).
template <bool UseAvx2 = false>
__forceinline int decodeEntropyBlock(
    BitReader& br,
    const HuffTable& dcTable,
    const HuffTable& acTable,
    const QuantTable& quant,
    int& dcPred,
    int16_t* coeff,
    int16_t& dcValOut)
{
    const uint8_t* ptr = br.ptr;
    const uint8_t* safeEnd8 = br.safeEnd8;
    uint64_t bitBuf = br.bitBuf;
    int bitCount = br.bitCount;

    const int dcSym = fastDecodeHuff(br, ptr, safeEnd8, bitBuf, bitCount, dcTable);
    if (dcSym < 0 || dcSym > 11) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
    int dcDiff = 0;
    if (!fastReceiveExtend(br, ptr, safeEnd8, bitBuf, bitCount, dcSym, dcDiff)) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
    // Wrap in uint32_t to prevent signed overflow UB on corrupt streams.
    dcPred = int(uint32_t(dcPred) + uint32_t(dcDiff));
    const int16_t dcVal = int16_t(uint32_t(dcPred) * uint32_t(uint16_t(quant.zigzag[0])));

    if (bitCount < kFastHuffBits) fastRefill64(br, ptr, safeEnd8, bitBuf, bitCount);
    const int32_t firstFa = acTable.fastAc[bitBuf >> (64 - kFastHuffBits)];
    int firstAc = 0;
    bool haveFirstFa = false;
    if (firstFa != 0) {
        const int total = (firstFa >> 4) & 0x0F;
        if (total > bitCount) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
        bitBuf <<= total;
        bitCount -= total;
        if ((firstFa >> 16) == 0) {
            dcValOut = dcVal;
            br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount;
            return 0;
        }
        haveFirstFa = true;
    } else {
        firstAc = fastDecodeHuff(br, ptr, safeEnd8, bitBuf, bitCount, acTable);
        if (firstAc < 0) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
        if (firstAc == 0) {
            dcValOut = dcVal;
            br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount;
            return 0;
        }
    }

    if constexpr (UseAvx2) {
        const __m256i z = _mm256_setzero_si256();
        _mm256_store_si256(reinterpret_cast<__m256i*>(coeff +  0), z);
        _mm256_store_si256(reinterpret_cast<__m256i*>(coeff + 16), z);
        _mm256_store_si256(reinterpret_cast<__m256i*>(coeff + 32), z);
        _mm256_store_si256(reinterpret_cast<__m256i*>(coeff + 48), z);
    } else {
        const __m128i z = _mm_setzero_si128();
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff +  0), z);
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff +  8), z);
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 16), z);
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 24), z);
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 32), z);
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 40), z);
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 48), z);
        _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 56), z);
    }
    coeff[0] = dcVal;

    int k = 1;
    if (haveFirstFa) {
        k += firstFa & 0x0F;
        if (k >= 64) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
        coeff[kZigzagTransposed[k]] = int16_t((firstFa >> 16) * quant.zigzag[k]);
        ++k;
    } else {
        const int run = firstAc >> 4;
        const int size = firstAc & 0x0F;
        if (size == 0) {
            if (run == 15) {
                if (k + 16 > 64) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
                k += 16;
            } else {
                k = 64; // EOB
            }
        } else {
            k += run;
            if (k >= 64) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
            int ac = 0;
            if (!fastReceiveExtend(br, ptr, safeEnd8, bitBuf, bitCount, size, ac)) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
            coeff[kZigzagTransposed[k]] = int16_t(ac * quant.zigzag[k]);
            ++k;
        }
    }

    while (k < 64) {
        if (bitCount < kFastHuffBits) fastRefill64(br, ptr, safeEnd8, bitBuf, bitCount);
        const int32_t fa = acTable.fastAc[bitBuf >> (64 - kFastHuffBits)];
        if (fa != 0) {
            const int total = (fa >> 4) & 0x0F;
            if (total > bitCount) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
            bitBuf <<= total;
            bitCount -= total;
            const int val = fa >> 16;
            if (val == 0) break; // EOB
            k += fa & 0x0F;
            if (k >= 64) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
            coeff[kZigzagTransposed[k]] = int16_t(val * quant.zigzag[k]);
            ++k;
            continue;
        }
        const int sym = fastDecodeHuff(br, ptr, safeEnd8, bitBuf, bitCount, acTable);
        if (sym < 0) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
        const int run = sym >> 4;
        const int size = sym & 0x0F;
        if (size == 0) {
            if (run == 15) {
                if (k + 16 > 64) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
                k += 16;
                continue;
            }
            break; // EOB
        }
        k += run;
        if (k >= 64) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
        int ac = 0;
        if (!fastReceiveExtend(br, ptr, safeEnd8, bitBuf, bitCount, size, ac)) { br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount; return -1; }
        coeff[kZigzagTransposed[k]] = int16_t(ac * quant.zigzag[k]);
        ++k;
    }

    br.ptr = ptr; br.bitBuf = bitBuf; br.bitCount = bitCount;
    return 1;
}

template <unsigned OutStride>
__forceinline void fillDcBlock8x8(int16_t dcVal, uint8_t* out)
{
    const uint8_t v = uint8_t(std::clamp(((int(dcVal) + 4) >> 3) + 128, 0, 255));
    const uint64_t fill = uint64_t(v) * 0x0101010101010101ull;
    for (unsigned r = 0; r < 8u; ++r) {
        std::memcpy(out + r * OutStride, &fill, 8);
    }
}

template <unsigned OutStride>
__forceinline void idct8x8StoreSse2(const int16_t* coeff, uint8_t* out)
{
    __m128i r0 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff +  0));
    __m128i r1 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff +  8));
    __m128i r2 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff + 16));
    __m128i r3 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff + 24));
    __m128i r4 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff + 32));
    __m128i r5 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff + 40));
    __m128i r6 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff + 48));
    __m128i r7 = _mm_load_si128(reinterpret_cast<const __m128i*>(coeff + 56));

    idct1d8<11, false>(r0, r1, r2, r3, r4, r5, r6, r7);
    transpose8x8_epi16(r0, r1, r2, r3, r4, r5, r6, r7);
    idct1d8<18, true>(r0, r1, r2, r3, r4, r5, r6, r7);

    const __m128i p01 = _mm_packus_epi16(r0, r1);
    const __m128i p23 = _mm_packus_epi16(r2, r3);
    const __m128i p45 = _mm_packus_epi16(r4, r5);
    const __m128i p67 = _mm_packus_epi16(r6, r7);
    if constexpr (OutStride == 8u) {
        _mm_store_si128(reinterpret_cast<__m128i*>(out +  0), p01);
        _mm_store_si128(reinterpret_cast<__m128i*>(out + 16), p23);
        _mm_store_si128(reinterpret_cast<__m128i*>(out + 32), p45);
        _mm_store_si128(reinterpret_cast<__m128i*>(out + 48), p67);
    } else {
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 0 * OutStride), p01);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 1 * OutStride), _mm_srli_si128(p01, 8));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 2 * OutStride), p23);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 3 * OutStride), _mm_srli_si128(p23, 8));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 4 * OutStride), p45);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 5 * OutStride), _mm_srli_si128(p45, 8));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 6 * OutStride), p67);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 7 * OutStride), _mm_srli_si128(p67, 8));
    }
}

// Decode one 8x8 block and emit 8x8 uint8 pixels into `out` with row stride `OutStride`.
template <unsigned OutStride>
__forceinline bool decodeBlock8x8(
    BitReader& br,
    const HuffTable& dcTable,
    const HuffTable& acTable,
    const QuantTable& quant,
    int& dcPred,
    uint8_t* out)
{
    alignas(16) int16_t coeff[64];
    int16_t dcVal = 0;
    const int kind = decodeEntropyBlock(br, dcTable, acTable, quant, dcPred, coeff, dcVal);
    if (kind < 0) [[unlikely]] return false;
    if (kind == 0) {
        fillDcBlock8x8<OutStride>(dcVal, out);
    } else {
        idct8x8StoreSse2<OutStride>(coeff, out);
    }
    return true;
}

// Runtime-dispatched AVX2 paired 8x8 IDCT (lower 128-bit lane = block A,
// upper 128-bit lane = block B). Every operation runs in-lane with the exact
// same constants/shifts as idct1d8 / transpose8x8_epi16, guaranteeing
// bit-exact parity with SSE2. Only invoked inside noinline *Avx2 entry points
// guarded by hasAvx2() and exited via ZeroUpperGuardAvx2.
struct ZeroUpperGuardAvx2 {
    __forceinline ~ZeroUpperGuardAvx2() { _mm256_zeroupper(); }
};

template <int Shift, bool Add128>
__forceinline void idct1d8Avx2(
    __m256i& r0, __m256i& r1, __m256i& r2, __m256i& r3,
    __m256i& r4, __m256i& r5, __m256i& r6, __m256i& r7)
{
    const __m256i c04_p = _mm256_set1_epi32(packPair( 8192,  8192));
    const __m256i c04_m = _mm256_set1_epi32(packPair( 8192, -8192));
    const __m256i c26_a = _mm256_set1_epi32(packPair(10703,  4433));
    const __m256i c26_b = _mm256_set1_epi32(packPair( 4433,-10703));

    const __m256i c13_0 = _mm256_set1_epi32(packPair(11363,  9633));
    const __m256i c57_0 = _mm256_set1_epi32(packPair( 6436,  2260));
    const __m256i c13_1 = _mm256_set1_epi32(packPair( 9633, -2260));
    const __m256i c57_1 = _mm256_set1_epi32(packPair(-11363,-6436));
    const __m256i c13_2 = _mm256_set1_epi32(packPair( 6436,-11363));
    const __m256i c57_2 = _mm256_set1_epi32(packPair( 2260,  9633));
    const __m256i c13_3 = _mm256_set1_epi32(packPair( 2260, -6436));
    const __m256i c57_3 = _mm256_set1_epi32(packPair( 9633,-11363));

    const __m256i round = _mm256_set1_epi32((1 << (Shift - 1)) + (Add128 ? (128 << Shift) : 0));

    const __m256i x04_lo = _mm256_unpacklo_epi16(r0, r4);
    const __m256i x04_hi = _mm256_unpackhi_epi16(r0, r4);
    const __m256i x26_lo = _mm256_unpacklo_epi16(r2, r6);
    const __m256i x26_hi = _mm256_unpackhi_epi16(r2, r6);

    const __m256i x13_lo = _mm256_unpacklo_epi16(r1, r3);
    const __m256i x13_hi = _mm256_unpackhi_epi16(r1, r3);
    const __m256i x57_lo = _mm256_unpacklo_epi16(r5, r7);
    const __m256i x57_hi = _mm256_unpackhi_epi16(r5, r7);

    const __m256i s0_lo = _mm256_add_epi32(_mm256_madd_epi16(x04_lo, c04_p), round);
    const __m256i s1_lo = _mm256_add_epi32(_mm256_madd_epi16(x04_lo, c04_m), round);
    const __m256i t3_lo = _mm256_madd_epi16(x26_lo, c26_a);
    const __m256i t2_lo = _mm256_madd_epi16(x26_lo, c26_b);
    const __m256i e0_lo = _mm256_add_epi32(s0_lo, t3_lo);
    const __m256i e3_lo = _mm256_sub_epi32(s0_lo, t3_lo);
    const __m256i e1_lo = _mm256_add_epi32(s1_lo, t2_lo);
    const __m256i e2_lo = _mm256_sub_epi32(s1_lo, t2_lo);

    const __m256i s0_hi = _mm256_add_epi32(_mm256_madd_epi16(x04_hi, c04_p), round);
    const __m256i s1_hi = _mm256_add_epi32(_mm256_madd_epi16(x04_hi, c04_m), round);
    const __m256i t3_hi = _mm256_madd_epi16(x26_hi, c26_a);
    const __m256i t2_hi = _mm256_madd_epi16(x26_hi, c26_b);
    const __m256i e0_hi = _mm256_add_epi32(s0_hi, t3_hi);
    const __m256i e3_hi = _mm256_sub_epi32(s0_hi, t3_hi);
    const __m256i e1_hi = _mm256_add_epi32(s1_hi, t2_hi);
    const __m256i e2_hi = _mm256_sub_epi32(s1_hi, t2_hi);

    const __m256i o0_lo = _mm256_add_epi32(_mm256_madd_epi16(x13_lo, c13_0), _mm256_madd_epi16(x57_lo, c57_0));
    const __m256i o1_lo = _mm256_add_epi32(_mm256_madd_epi16(x13_lo, c13_1), _mm256_madd_epi16(x57_lo, c57_1));
    const __m256i o2_lo = _mm256_add_epi32(_mm256_madd_epi16(x13_lo, c13_2), _mm256_madd_epi16(x57_lo, c57_2));
    const __m256i o3_lo = _mm256_add_epi32(_mm256_madd_epi16(x13_lo, c13_3), _mm256_madd_epi16(x57_lo, c57_3));

    const __m256i o0_hi = _mm256_add_epi32(_mm256_madd_epi16(x13_hi, c13_0), _mm256_madd_epi16(x57_hi, c57_0));
    const __m256i o1_hi = _mm256_add_epi32(_mm256_madd_epi16(x13_hi, c13_1), _mm256_madd_epi16(x57_hi, c57_1));
    const __m256i o2_hi = _mm256_add_epi32(_mm256_madd_epi16(x13_hi, c13_2), _mm256_madd_epi16(x57_hi, c57_2));
    const __m256i o3_hi = _mm256_add_epi32(_mm256_madd_epi16(x13_hi, c13_3), _mm256_madd_epi16(x57_hi, c57_3));

    r0 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(e0_lo, o0_lo), Shift),
                            _mm256_srai_epi32(_mm256_add_epi32(e0_hi, o0_hi), Shift));
    r7 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_sub_epi32(e0_lo, o0_lo), Shift),
                            _mm256_srai_epi32(_mm256_sub_epi32(e0_hi, o0_hi), Shift));
    r1 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(e1_lo, o1_lo), Shift),
                            _mm256_srai_epi32(_mm256_add_epi32(e1_hi, o1_hi), Shift));
    r6 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_sub_epi32(e1_lo, o1_lo), Shift),
                            _mm256_srai_epi32(_mm256_sub_epi32(e1_hi, o1_hi), Shift));
    r2 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(e2_lo, o2_lo), Shift),
                            _mm256_srai_epi32(_mm256_add_epi32(e2_hi, o2_hi), Shift));
    r5 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_sub_epi32(e2_lo, o2_lo), Shift),
                            _mm256_srai_epi32(_mm256_sub_epi32(e2_hi, o2_hi), Shift));
    r3 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(e3_lo, o3_lo), Shift),
                            _mm256_srai_epi32(_mm256_add_epi32(e3_hi, o3_hi), Shift));
    r4 = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_sub_epi32(e3_lo, o3_lo), Shift),
                            _mm256_srai_epi32(_mm256_sub_epi32(e3_hi, o3_hi), Shift));
}

__forceinline void transpose8x8Avx2(
    __m256i& r0, __m256i& r1, __m256i& r2, __m256i& r3,
    __m256i& r4, __m256i& r5, __m256i& r6, __m256i& r7)
{
    const __m256i t0 = _mm256_unpacklo_epi16(r0, r1);
    const __m256i t1 = _mm256_unpackhi_epi16(r0, r1);
    const __m256i t2 = _mm256_unpacklo_epi16(r2, r3);
    const __m256i t3 = _mm256_unpackhi_epi16(r2, r3);
    const __m256i t4 = _mm256_unpacklo_epi16(r4, r5);
    const __m256i t5 = _mm256_unpackhi_epi16(r4, r5);
    const __m256i t6 = _mm256_unpacklo_epi16(r6, r7);
    const __m256i t7 = _mm256_unpackhi_epi16(r6, r7);

    const __m256i s0 = _mm256_unpacklo_epi32(t0, t2);
    const __m256i s1 = _mm256_unpackhi_epi32(t0, t2);
    const __m256i s2 = _mm256_unpacklo_epi32(t1, t3);
    const __m256i s3 = _mm256_unpackhi_epi32(t1, t3);
    const __m256i s4 = _mm256_unpacklo_epi32(t4, t6);
    const __m256i s5 = _mm256_unpackhi_epi32(t4, t6);
    const __m256i s6 = _mm256_unpacklo_epi32(t5, t7);
    const __m256i s7 = _mm256_unpackhi_epi32(t5, t7);

    r0 = _mm256_unpacklo_epi64(s0, s4);
    r1 = _mm256_unpackhi_epi64(s0, s4);
    r2 = _mm256_unpacklo_epi64(s1, s5);
    r3 = _mm256_unpackhi_epi64(s1, s5);
    r4 = _mm256_unpacklo_epi64(s2, s6);
    r5 = _mm256_unpackhi_epi64(s2, s6);
    r6 = _mm256_unpacklo_epi64(s3, s7);
    r7 = _mm256_unpackhi_epi64(s3, s7);
}

__forceinline void idctPair2dAvx2(
    const int16_t* coeffA, const int16_t* coeffB,
    __m256i& p01, __m256i& p23, __m256i& p45, __m256i& p67)
{
    const __m256i a01 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffA +  0));
    const __m256i b01 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffB +  0));
    const __m256i a23 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffA + 16));
    const __m256i b23 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffB + 16));
    const __m256i a45 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffA + 32));
    const __m256i b45 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffB + 32));
    const __m256i a67 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffA + 48));
    const __m256i b67 = _mm256_load_si256(reinterpret_cast<const __m256i*>(coeffB + 48));

    __m256i r0 = _mm256_permute2x128_si256(a01, b01, 0x20);
    __m256i r1 = _mm256_permute2x128_si256(a01, b01, 0x31);
    __m256i r2 = _mm256_permute2x128_si256(a23, b23, 0x20);
    __m256i r3 = _mm256_permute2x128_si256(a23, b23, 0x31);
    __m256i r4 = _mm256_permute2x128_si256(a45, b45, 0x20);
    __m256i r5 = _mm256_permute2x128_si256(a45, b45, 0x31);
    __m256i r6 = _mm256_permute2x128_si256(a67, b67, 0x20);
    __m256i r7 = _mm256_permute2x128_si256(a67, b67, 0x31);

    idct1d8Avx2<11, false>(r0, r1, r2, r3, r4, r5, r6, r7);
    transpose8x8Avx2(r0, r1, r2, r3, r4, r5, r6, r7);
    idct1d8Avx2<18, true>(r0, r1, r2, r3, r4, r5, r6, r7);

    p01 = _mm256_packus_epi16(r0, r1);
    p23 = _mm256_packus_epi16(r2, r3);
    p45 = _mm256_packus_epi16(r4, r5);
    p67 = _mm256_packus_epi16(r6, r7);
}

__forceinline void storeLo128Avx2(uint8_t* dst, const __m256i v)
{
    const __m128i lo = _mm256_extracti128_si256(v, 0);
    _mm_store_si128(reinterpret_cast<__m128i*>(dst), lo);
}

__forceinline void storeHi128Avx2(uint8_t* dst, const __m256i v)
{
    const __m128i hi = _mm256_extracti128_si256(v, 1);
    _mm_store_si128(reinterpret_cast<__m128i*>(dst), hi);
}

__forceinline void storeLumaRowPairAvx2(const __m256i p, uint8_t* row0)
{
    const __m256i q = _mm256_permute4x64_epi64(p, _MM_SHUFFLE(3, 1, 2, 0));
    storeLo128Avx2(row0, q);
    storeHi128Avx2(row0 + kStripWidth, q);
}

__forceinline void idctPairStoreLumaAvx2(const int16_t* coeffL, const int16_t* coeffR, uint8_t* dst)
{
    __m256i p01, p23, p45, p67;
    idctPair2dAvx2(coeffL, coeffR, p01, p23, p45, p67);
    storeLumaRowPairAvx2(p01, dst + 0 * kStripWidth);
    storeLumaRowPairAvx2(p23, dst + 2 * kStripWidth);
    storeLumaRowPairAvx2(p45, dst + 4 * kStripWidth);
    storeLumaRowPairAvx2(p67, dst + 6 * kStripWidth);
}

__forceinline void idctPairPackChroma422Avx2(const int16_t* coeffU, const int16_t* coeffV, uint8_t* dstUV)
{
    __m256i p01, p23, p45, p67;
    idctPair2dAvx2(coeffU, coeffV, p01, p23, p45, p67);
    const __m256i avg01 = _mm256_avg_epu8(p01, _mm256_srli_si256(p01, 8));
    const __m256i avg23 = _mm256_avg_epu8(p23, _mm256_srli_si256(p23, 8));
    const __m256i avg45 = _mm256_avg_epu8(p45, _mm256_srli_si256(p45, 8));
    const __m256i avg67 = _mm256_avg_epu8(p67, _mm256_srli_si256(p67, 8));
    const __m256i u01 = _mm256_unpacklo_epi64(avg01, avg23); // [uA0 uA1 | vA0 vA1]
    const __m256i v01 = _mm256_permute2x128_si256(u01, u01, 0x01);
    const __m256i u23 = _mm256_unpacklo_epi64(avg45, avg67); // [uA2 uA3 | vA2 vA3]
    const __m256i v23 = _mm256_permute2x128_si256(u23, u23, 0x01);
    storeLo128Avx2(dstUV + 0 * kStripWidth, _mm256_unpacklo_epi8(u01, v01));
    storeLo128Avx2(dstUV + 1 * kStripWidth, _mm256_unpackhi_epi8(u01, v01));
    storeLo128Avx2(dstUV + 2 * kStripWidth, _mm256_unpacklo_epi8(u23, v23));
    storeLo128Avx2(dstUV + 3 * kStripWidth, _mm256_unpackhi_epi8(u23, v23));
}

__forceinline void storeChromaRowPairAvx2(const __m256i p, uint8_t* row0)
{
    const __m256i v = _mm256_permute2x128_si256(p, p, 0x01);
    storeLo128Avx2(row0, _mm256_unpacklo_epi8(p, v));
    storeLo128Avx2(row0 + kStripWidth, _mm256_unpackhi_epi8(p, v));
}

__forceinline void idctPairPackChroma420Avx2(const int16_t* coeffU, const int16_t* coeffV, uint8_t* dstUV)
{
    __m256i p01, p23, p45, p67;
    idctPair2dAvx2(coeffU, coeffV, p01, p23, p45, p67);
    storeChromaRowPairAvx2(p01, dstUV + 0 * kStripWidth);
    storeChromaRowPairAvx2(p23, dstUV + 2 * kStripWidth);
    storeChromaRowPairAvx2(p45, dstUV + 4 * kStripWidth);
    storeChromaRowPairAvx2(p67, dstUV + 6 * kStripWidth);
}

__forceinline bool decodeLumaPairAvx2(
    BitReader& br, const HuffTable& dcY, const HuffTable& acY, const QuantTable& qY,
    int& pred, int16_t* coeffA, int16_t* coeffB, int16_t* coeffDc, uint8_t* dst)
{
    int16_t dc0 = 0, dc1 = 0;
    const int k0 = decodeEntropyBlock<true>(br, dcY, acY, qY, pred, coeffA, dc0);
    if (k0 < 0) return false;
    const int k1 = decodeEntropyBlock<true>(br, dcY, acY, qY, pred, coeffB, dc1);
    if (k1 < 0) return false;
    if ((k0 | k1) == 0) {
        fillDcBlock8x8<kStripWidth>(dc0, dst);
        fillDcBlock8x8<kStripWidth>(dc1, dst + 8u);
    } else {
        const int16_t* pA = coeffA;
        const int16_t* pB = coeffB;
        if (k0 == 0) { coeffDc[0] = dc0; pA = coeffDc; }
        else if (k1 == 0) { coeffDc[0] = dc1; pB = coeffDc; }
        idctPairStoreLumaAvx2(pA, pB, dst);
    }
    return true;
}

__forceinline uint8_t dcToPixel(int16_t dcVal)
{
    return uint8_t(std::clamp(((int(dcVal) + 4) >> 3) + 128, 0, 255));
}

struct ComponentInfo {
    uint8_t id = 0;
    uint8_t hSamp = 0;
    uint8_t vSamp = 0;
    uint8_t qSel = 0;
    uint8_t dcSel = 0;
    uint8_t acSel = 0;
};

struct FrameHeader {
    unsigned width = 0;
    unsigned height = 0;
    unsigned subsampling = 0;
    unsigned mcuW = 0;
    unsigned mcuH = 0;
    unsigned mcuCols = 0;
    unsigned mcuRows = 0;
    unsigned totalMcus = 0;
    unsigned dri = 0;
    size_t scanStart = 0;
    ComponentInfo comp[3] = {};
    bool seenDht = false;
};

struct ProxyLookup {
    bool enabled = false;
    uint8_t* dst = nullptr;
    unsigned width = 0;
    unsigned height = 0;
    unsigned cachedW = 0;
    unsigned cachedH = 0;
    unsigned cachedPw = 0;
    unsigned cachedPh = 0;
    unsigned cachedMcuH = 0;
    unsigned cachedMcuRows = 0;
    std::array<uint16_t, 64> srcX = {};
    std::array<uint16_t, 36> srcY = {};
    std::vector<uint8_t> rowFirstPy;
    std::vector<uint8_t> rowCountPy;
};

void buildProxyLookup(ProxyLookup& lookup, const FastMjpegTarget& target, unsigned mcuH, unsigned mcuRows)
{
    if (!target.proxy || !target.proxyWidth || !target.proxyHeight ||
        target.proxyWidth > lookup.srcX.size() || target.proxyHeight > lookup.srcY.size()) {
        lookup.enabled = false;
        return;
    }
    lookup.enabled = true;
    lookup.dst = target.proxy;
    if (lookup.cachedW == target.width && lookup.cachedH == target.height &&
        lookup.cachedPw == target.proxyWidth && lookup.cachedPh == target.proxyHeight &&
        lookup.cachedMcuH == mcuH && lookup.cachedMcuRows == mcuRows) {
        return;
    }
    lookup.width = target.proxyWidth;
    lookup.height = target.proxyHeight;
    lookup.cachedW = target.width;
    lookup.cachedH = target.height;
    lookup.cachedPw = target.proxyWidth;
    lookup.cachedPh = target.proxyHeight;
    lookup.cachedMcuH = mcuH;
    lookup.cachedMcuRows = mcuRows;
    for (unsigned px = 0; px < target.proxyWidth; ++px)
        lookup.srcX[px] = uint16_t(px * target.width / target.proxyWidth);
    lookup.rowFirstPy.assign(mcuRows, 0);
    lookup.rowCountPy.assign(mcuRows, 0);
    for (unsigned py = 0; py < target.proxyHeight; ++py) {
        const unsigned y = py * target.height / target.proxyHeight;
        lookup.srcY[py] = uint16_t(y);
        const unsigned mcuRow = y / mcuH;
        if (mcuRow < mcuRows) {
            if (lookup.rowCountPy[mcuRow] == 0) lookup.rowFirstPy[mcuRow] = uint8_t(py);
            ++lookup.rowCountPy[mcuRow];
        }
    }
}

__forceinline void sampleProxyForSpan(
    const ProxyLookup& proxy,
    unsigned x0,
    unsigned spanW,
    unsigned mcuRow,
    unsigned mcuH,
    const uint8_t* stripY)
{
    const unsigned x1 = x0 + spanW;
    unsigned px = 0;
    while (px < proxy.width && proxy.srcX[px] < x0) ++px;
    if (px >= proxy.width || proxy.srcX[px] >= x1) return;
    const unsigned pxBegin = px;
    while (px < proxy.width && proxy.srcX[px] < x1) ++px;
    const unsigned pxEnd = px;
    const unsigned y0 = mcuRow * mcuH;
    const unsigned pyBegin = proxy.rowFirstPy[mcuRow];
    const unsigned pyEnd = pyBegin + proxy.rowCountPy[mcuRow];
    for (unsigned py = pyBegin; py < pyEnd; ++py) {
        const uint8_t* row = stripY + size_t(proxy.srcY[py] - y0) * kStripWidth;
        uint8_t* out = proxy.dst + size_t(py) * proxy.width;
        for (unsigned c = pxBegin; c < pxEnd; ++c)
            out[c] = row[proxy.srcX[c] - x0];
    }
}

template <bool UseAvx2 = false>
__forceinline void copyRowCoalesced(uint8_t* dst, const uint8_t* src, unsigned bytes)
{
    unsigned i = 0;
    if constexpr (UseAvx2) {
        for (; i + 32u <= bytes; i += 32u) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i)));
        }
    } else {
        for (; i + 16u <= bytes; i += 16u) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i),
                             _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
        }
    }
    while (bytes - i >= 8u) { uint64_t v; std::memcpy(&v, src + i, 8); std::memcpy(dst + i, &v, 8); i += 8u; }
    if (bytes - i >= 4u) { uint32_t v; std::memcpy(&v, src + i, 4); std::memcpy(dst + i, &v, 4); i += 4u; }
    if (bytes - i >= 2u) { uint16_t v; std::memcpy(&v, src + i, 2); std::memcpy(dst + i, &v, 2); i += 2u; }
    if (i < bytes) { dst[i] = src[i]; }
}

// Per-worker L1-cached strip tile: holds up to kStripWidth (256) pixels across
// one MCU row (4:2:2/4:4:4 = 8 Y + 4 UV rows; 4:2:0 = 16 Y + 8 UV rows).
// Flushed sequentially row-by-row so write-combined upload buffers receive
// full contiguous 64-byte bursts instead of strided per-MCU partial writes.
template <unsigned McuW, unsigned McuH, bool UseAvx2 = false>
struct StripWriter {
    static_assert(kStripWidth % McuW == 0);
    static constexpr unsigned kMcusPerStrip = kStripWidth / McuW;
    static constexpr unsigned kChromaH = McuH / 2;

    alignas(64) uint8_t yBuf[McuH * kStripWidth];
    alignas(64) uint8_t uvBuf[kChromaH * kStripWidth];
    unsigned startCol = 0;
    unsigned curRow = 0;
    unsigned count = 0;

    __forceinline void flush(const FastMjpegTarget& target, const ProxyLookup& proxy)
    {
        if (count == 0) return;
        const unsigned x0 = startCol * McuW;
        const unsigned y0 = curRow * McuH;
        const unsigned validW = std::min(count * McuW, target.width - x0);
        const unsigned validH = std::min(McuH, target.height - y0);

        uint8_t* dstY = target.yPlane + ptrdiff_t(y0) * target.yStride + x0;
        const uint8_t* srcY = yBuf + size_t(x0 & (kStripWidth - 1u));
        for (unsigned r = 0; r < validH; ++r) {
            copyRowCoalesced<UseAvx2>(dstY, srcY, validW);
            dstY += target.yStride;
            srcY += kStripWidth;
        }

        const unsigned validChromaH = validH / 2u;
        uint8_t* dstUV = target.uvPlane + ptrdiff_t(y0 / 2u) * target.uvStride + x0;
        const uint8_t* srcUV = uvBuf + size_t(x0 & (kStripWidth - 1u));
        for (unsigned r = 0; r < validChromaH; ++r) {
            copyRowCoalesced<UseAvx2>(dstUV, srcUV, validW);
            dstUV += target.uvStride;
            srcUV += kStripWidth;
        }

        if (proxy.enabled && proxy.rowCountPy[curRow]) {
            sampleProxyForSpan(proxy, x0, validW, curRow, McuH,
                yBuf + size_t(x0 & (kStripWidth - 1u)));
        }
        count = 0;
    }

    __forceinline unsigned beginMcu(unsigned mcuCol, unsigned mcuRow,
        const FastMjpegTarget& target, const ProxyLookup& proxy)
    {
        const unsigned slot = mcuCol & (kMcusPerStrip - 1u);
        if (count == 0) {
            startCol = mcuCol;
            curRow = mcuRow;
        } else if (mcuRow != curRow || slot == 0) {
            flush(target, proxy);
            startCol = mcuCol;
            curRow = mcuRow;
        }
        ++count;
        return slot * McuW;
    }
};

struct RstSample {
    uint32_t markerIdx; // 0-based index of RST marker (separates interval markerIdx and markerIdx+1)
    uint32_t markerPos; // offset of first 0xFF byte
    uint32_t nextStart; // offset immediately after FF D0..FF D7
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct alignas(64) ChunkScanResult {
    uint32_t count = 0;
    uint32_t eoiPos = UINT32_MAX;
    uint8_t firstRstMod = 0;
    uint8_t lastRstMod = 0;
    bool invalid = false;
    std::vector<RstSample> samples; // sparse: <= ~128 entries across the whole frame
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

constexpr size_t kMaxSamplesPerChunk = 256;

__forceinline bool recordMarkerAt(
    const uint8_t* data,
    size_t totalBytes,
    size_t scanStart,
    size_t p,
    uint32_t sampleMask,
    uint32_t maxMarkers,
    ChunkScanResult& out,
    size_t& nextPos)
{
    if (p > scanStart && data[p - 1] == 0xFFu) {
        nextPos = p + 1;
        return true;
    }
    const size_t markerStart = p;
    while (p + 1 < totalBytes && data[p + 1] == 0xFFu) ++p;
    if (p + 1 >= totalBytes) {
        nextPos = totalBytes;
        return false;
    }
    const uint8_t m = data[p + 1];
    nextPos = p + 2;
    if (m == 0x00u) return true;
    if (m >= 0xD0u && m <= 0xD7u) {
        if (out.count >= maxMarkers) {
            out.invalid = true;
            return false;
        }
        const uint8_t mod = uint8_t(m - 0xD0u);
        if (out.count == 0u) {
            out.firstRstMod = mod;
        } else if (mod != ((out.lastRstMod + 1u) & 7u)) {
            out.invalid = true;
            return false;
        }
        out.lastRstMod = mod;
        if ((out.count & sampleMask) == 0u && out.samples.size() < kMaxSamplesPerChunk) {
            out.samples.push_back({ out.count, uint32_t(markerStart), uint32_t(nextPos) });
        }
        ++out.count;
        return true;
    }
    if (m == 0xD9u) {
        out.eoiPos = uint32_t(markerStart);
        return false;
    }
    out.invalid = true;
    return false;
}

// Scan a byte sub-range [rangeBegin, rangeEnd) for RST0..RST7 and EOI markers.
// Boundary rule: a run of 0xFF fill bytes belongs strictly to the chunk
// containing its FIRST 0xFF byte (i == scanStart || data[i-1] != 0xFF).
void scanMarkerChunkSse2(
    const uint8_t* data,
    size_t totalBytes,
    size_t scanStart,
    size_t rangeBegin,
    size_t rangeEnd,
    uint32_t sampleMask,
    uint32_t maxMarkers,
    ChunkScanResult& out)
{
    out.count = 0;
    out.eoiPos = UINT32_MAX;
    out.firstRstMod = 0;
    out.lastRstMod = 0;
    out.invalid = false;
    out.samples.clear();

    const __m128i ffVec = _mm_set1_epi8(static_cast<char>(-1));
    size_t i = rangeBegin;
    while (i + 16 <= rangeEnd) {
        const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        uint32_t mask = uint32_t(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, ffVec)));
        const size_t base = i;
        i += 16;
        while (mask != 0) {
            const unsigned bit = unsigned(std::countr_zero(mask));
            mask &= mask - 1u;
            size_t nextPos = 0;
            if (!recordMarkerAt(data, totalBytes, scanStart, base + bit, sampleMask, maxMarkers, out, nextPos)) {
                return;
            }
        }
    }
    while (i < rangeEnd) {
        if (data[i] != 0xFFu) { ++i; continue; }
        size_t nextPos = 0;
        if (!recordMarkerAt(data, totalBytes, scanStart, i, sampleMask, maxMarkers, out, nextPos)) {
            return;
        }
        i = nextPos;
    }
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
void scanMarkerChunkAvx2(
    const uint8_t* data,
    size_t totalBytes,
    size_t scanStart,
    size_t rangeBegin,
    size_t rangeEnd,
    uint32_t sampleMask,
    uint32_t maxMarkers,
    ChunkScanResult& out)
{
    out.count = 0;
    out.eoiPos = UINT32_MAX;
    out.firstRstMod = 0;
    out.lastRstMod = 0;
    out.invalid = false;
    out.samples.clear();

    const __m256i ffVec = _mm256_set1_epi8(static_cast<char>(-1));
    size_t i = rangeBegin;
    while (i + 32 <= rangeEnd) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        uint32_t mask = uint32_t(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, ffVec)));
        const size_t base = i;
        i += 32;
        while (mask != 0) {
            const unsigned bit = unsigned(std::countr_zero(mask));
            mask &= mask - 1u;
            size_t nextPos = 0;
            if (!recordMarkerAt(data, totalBytes, scanStart, base + bit, sampleMask, maxMarkers, out, nextPos)) {
                _mm256_zeroupper();
                return;
            }
        }
    }
    _mm256_zeroupper();
    while (i < rangeEnd) {
        if (data[i] != 0xFFu) { ++i; continue; }
        size_t nextPos = 0;
        if (!recordMarkerAt(data, totalBytes, scanStart, i, sampleMask, maxMarkers, out, nextPos)) {
            return;
        }
        i = nextPos;
    }
}

void scanMarkerChunk(
    const uint8_t* data,
    size_t totalBytes,
    size_t scanStart,
    size_t rangeBegin,
    size_t rangeEnd,
    uint32_t sampleMask,
    uint32_t maxMarkers,
    ChunkScanResult& out)
{
    if (hasAvx2()) {
        scanMarkerChunkAvx2(data, totalBytes, scanStart, rangeBegin, rangeEnd, sampleMask, maxMarkers, out);
    } else {
        scanMarkerChunkSse2(data, totalBytes, scanStart, rangeBegin, rangeEnd, sampleMask, maxMarkers, out);
    }
}

struct WorkerSlice {
    uint32_t iv = 0;        // first interval owned by this boundary
    uint32_t markerPos = 0; // exclusive byte end for previous worker (0xFF of RST or EOI)
    uint32_t startOff = 0;  // inclusive byte start for this worker
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct alignas(64) WorkerWakeSlot {
    std::atomic<uint64_t> wakeEpoch{0};
};
static_assert(sizeof(WorkerWakeSlot) == 64);

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

struct StagedHuffSpec {
    bool present = false;
    const uint8_t* bits = nullptr;
    const uint8_t* vals = nullptr;
    uint16_t count = 0;
};

struct StagedTables {
    bool hasQuant[4] = {};
    QuantTable quant[4];
    StagedHuffSpec dc[4];
    StagedHuffSpec ac[4];
};

} // namespace

struct FastMjpegDecoder::Impl {
    QuantTable quant[4];
    HuffTable dcHuff[4];
    HuffTable acHuff[4];
    bool stdTablesInstalled = false;

    std::vector<ChunkScanResult> scanChunks;
    std::vector<RstSample> mergedSamples;
    std::array<WorkerSlice, 17> slices = {};
    ProxyLookup proxyLookup;

    unsigned workerCount = 1;
    bool lastParallel = false;

    struct Job {
        const uint8_t* data = nullptr;
        size_t bytes = 0;
        const FrameHeader* hdr = nullptr;
        const FastMjpegTarget* target = nullptr;
        unsigned activeWorkers = 1;
        uint32_t sampleMask = 0;
        uint32_t maxMarkers = 0;
        bool parallelScan = false;
        bool scanValid = false;
        std::atomic<bool> failed{false};
    };

    Job job;
    std::vector<std::thread> workers;
    std::array<WorkerWakeSlot, 16> wakeSlots; // indexed by workerIndex

    std::atomic<uint32_t> scanDone{0};
    std::atomic<bool> scanDoneWaiting{false};
    uint8_t padScanDone[59] = {};

    std::atomic<uint64_t> scanReadyEpoch{0};
    std::atomic<uint32_t> scanReadyWaiters{0};
    uint8_t padScanReady[52] = {};

    std::atomic<uint32_t> pendingWorkers{0};
    std::atomic<bool> pendingWaiting{false};
    uint8_t padPending[59] = {};

    uint64_t dispatchEpoch = 0;
    std::atomic<bool> stopping{false};

    explicit Impl(unsigned requestedThreads)
    {
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        // Default to physical-core count (hw/2 on SMT CPUs, clamped [1, 8]) to
        // maximize throughput without SMT contention against Veyra's render thread.
        const unsigned autoThreads = hw >= 4 ? std::clamp(hw / 2u, 2u, 8u) : hw;
        workerCount = requestedThreads == 0
            ? autoThreads
            : std::clamp(requestedThreads, 1u, 16u);
        scanChunks.resize(workerCount);
        for (auto& chunk : scanChunks) chunk.samples.reserve(kMaxSamplesPerChunk);
        mergedSamples.reserve(kMaxSamplesPerChunk * workerCount);
        if (workerCount > 1) {
            workers.reserve(workerCount - 1);
            try {
                for (unsigned id = 1; id < workerCount; ++id) {
                    workers.emplace_back([this, id] { workerMain(id); });
                }
            } catch (...) {
                shutdownWorkers();
                throw;
            }
        }
    }

    void shutdownWorkers() noexcept
    {
        if (!workers.empty()) {
            stopping.store(true, std::memory_order_release);
            ++dispatchEpoch;
            scanReadyEpoch.store(dispatchEpoch, std::memory_order_seq_cst);
            scanReadyEpoch.notify_all();
            for (unsigned id = 1; id <= workers.size(); ++id) {
                auto& slot = wakeSlots[id];
                slot.wakeEpoch.store(dispatchEpoch, std::memory_order_release);
                slot.wakeEpoch.notify_one();
            }
            for (auto& t : workers) {
                if (t.joinable()) t.join();
            }
            workers.clear();
        }
    }

    ~Impl()
    {
        shutdownWorkers();
    }

    void runScanChunk(unsigned workerIndex) noexcept
    {
        const size_t scanStart = job.hdr->scanStart;
        const uint64_t scanLen = job.bytes > scanStart ? uint64_t(job.bytes - scanStart) : 0ull;
        const size_t b0 = scanStart + size_t((scanLen * workerIndex) / job.activeWorkers);
        const size_t b1 = scanStart + size_t((scanLen * (workerIndex + 1u)) / job.activeWorkers);
        try {
            scanMarkerChunk(job.data, job.bytes, scanStart, b0, b1, job.sampleMask, job.maxMarkers, scanChunks[workerIndex]);
        } catch (...) {
            scanChunks[workerIndex].invalid = true;
        }
    }

    void waitForScanReady(uint64_t seenEpoch) noexcept
    {
        for (int s = 0; s < kBarrierSpinIters; ++s) {
            if (scanReadyEpoch.load(std::memory_order_acquire) == seenEpoch ||
                stopping.load(std::memory_order_acquire)) return;
            _mm_pause();
        }
        for (int y = 0; y < kBarrierYieldIters; ++y) {
            if (scanReadyEpoch.load(std::memory_order_acquire) == seenEpoch ||
                stopping.load(std::memory_order_acquire)) return;
            std::this_thread::yield();
        }
        scanReadyWaiters.fetch_add(1, std::memory_order_seq_cst);
        for (;;) {
            const uint64_t cur = scanReadyEpoch.load(std::memory_order_seq_cst);
            if (cur == seenEpoch || stopping.load(std::memory_order_acquire)) break;
            scanReadyEpoch.wait(cur, std::memory_order_acquire);
        }
        scanReadyWaiters.fetch_sub(1, std::memory_order_relaxed);
    }

    void workerMain(unsigned workerIndex)
    {
        auto& slot = wakeSlots[workerIndex];
        uint64_t seenEpoch = 0;
        for (;;) {
            slot.wakeEpoch.wait(seenEpoch, std::memory_order_acquire);
            seenEpoch = slot.wakeEpoch.load(std::memory_order_acquire);
            if (stopping.load(std::memory_order_acquire)) return;

            if (job.parallelScan) {
                runScanChunk(workerIndex);
                const uint32_t done = scanDone.fetch_add(1, std::memory_order_seq_cst) + 1u;
                if (done == job.activeWorkers - 1u && scanDoneWaiting.load(std::memory_order_seq_cst)) {
                    scanDone.notify_one();
                }
                waitForScanReady(seenEpoch);
            }
            if (job.scanValid && !decodeWorkerSlice(workerIndex)) {
                job.failed.store(true, std::memory_order_relaxed);
            }
            if (pendingWorkers.fetch_sub(1, std::memory_order_seq_cst) == 1u &&
                pendingWaiting.load(std::memory_order_seq_cst)) {
                pendingWorkers.notify_one();
            }
        }
    }

    bool finalizeScanAndSlice(size_t scanStart, size_t totalBytes, unsigned activeChunks,
        unsigned expectedIntervals, unsigned usedWorkers) noexcept
    {
        mergedSamples.clear();
        const unsigned expectedMarkers = expectedIntervals - 1u;
        unsigned totalMarkers = 0;
        uint32_t frameEoiPos = uint32_t(totalBytes);
        for (unsigned c = 0; c < activeChunks; ++c) {
            const auto& chunk = scanChunks[c];
            if (chunk.invalid) return false;
            if (chunk.count > 0u) {
                if (chunk.count > expectedMarkers - totalMarkers) return false;
                if (chunk.firstRstMod != (totalMarkers & 7u)) return false;
                const unsigned lastIdx = totalMarkers + chunk.count - 1u;
                if (chunk.lastRstMod != (lastIdx & 7u)) return false;
                for (const auto& s : chunk.samples) {
                    mergedSamples.push_back({ totalMarkers + s.markerIdx, s.markerPos, s.nextStart });
                }
                totalMarkers += chunk.count;
            }
            if (chunk.eoiPos != UINT32_MAX) {
                frameEoiPos = chunk.eoiPos;
                break; // ignore anything after EOI
            }
        }
        if (totalMarkers != expectedMarkers) return false;

        // Partition by compressed byte position so sparse/dense regions stay balanced.
        slices[0] = { 0u, uint32_t(scanStart), uint32_t(scanStart) };
        const uint64_t scanLen = frameEoiPos > scanStart ? uint64_t(frameEoiPos - scanStart) : 0ull;
        for (unsigned w = 1; w < usedWorkers; ++w) {
            const uint32_t targetByte = uint32_t(scanStart + (scanLen * w) / usedWorkers);
            const auto it = std::lower_bound(mergedSamples.begin(), mergedSamples.end(), targetByte,
                [](const RstSample& s, uint32_t pos) { return s.nextStart < pos; });
            WorkerSlice bound{};
            if (it != mergedSamples.end()) {
                bound = { it->markerIdx + 1u, it->markerPos, it->nextStart };
            } else {
                bound = { expectedIntervals, frameEoiPos, frameEoiPos };
            }
            if (bound.iv < slices[w - 1].iv) {
                bound = slices[w - 1];
            }
            slices[w] = bound;
        }
        slices[usedWorkers] = { expectedIntervals, frameEoiPos, frameEoiPos };
        return true;
    }

    void installStandardHuffmanTables()
    {
        dcHuff[0].build(kStdDcLumBits, kStdDcLumVals, uint16_t(sizeof(kStdDcLumVals)));
        dcHuff[1].build(kStdDcChrBits, kStdDcChrVals, uint16_t(sizeof(kStdDcChrVals)));
        acHuff[0].build(kStdAcLumBits, kStdAcLumVals, uint16_t(sizeof(kStdAcLumVals)));
        acHuff[1].build(kStdAcChrBits, kStdAcChrVals, uint16_t(sizeof(kStdAcChrVals)));
        stdTablesInstalled = true;
    }

    // Parse and validate all JPEG headers into `staged` before mutating the
    // decoder's persistent quantization/Huffman tables, so any malformed or
    // unsupported frame leaves existing tables completely intact.
    bool parseHeaders(const uint8_t* data, size_t bytes, const FastMjpegTarget& target, FrameHeader& hdr)
    {
        if (!data || bytes < 16 || data[0] != 0xFFu || data[1] != 0xD8u) return false;
        size_t pos = 2;
        bool seenSof = false;
        StagedTables staged;

        while (pos + 2 <= bytes) {
            if (data[pos] != 0xFFu) return false;
            while (pos < bytes && data[pos] == 0xFFu) ++pos;
            if (pos >= bytes) return false;
            const uint8_t marker = data[pos++];

            if (marker == 0xD9u || marker == 0x00u || marker == 0xD8u) return false;
            if (marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u)) continue;

            if (pos + 2 > bytes) return false;
            const size_t segLen = (size_t(data[pos]) << 8) | data[pos + 1];
            if (segLen < 2 || pos + segLen > bytes) return false;
            const uint8_t* seg = data + pos + 2;
            const size_t segPayload = segLen - 2;
            pos += segLen;

            if (marker == 0xDBu) {
                size_t off = 0;
                while (off < segPayload) {
                    const uint8_t pqTq = seg[off++];
                    const uint8_t pq = pqTq >> 4;
                    const uint8_t tq = pqTq & 0x0Fu;
                    if (pq != 0 || tq >= 4 || off + 64 > segPayload) return false;
                    for (int i = 0; i < 64; ++i) {
                        if (seg[off + i] == 0) return false;
                        staged.quant[tq].zigzag[i] = int16_t(seg[off + i]);
                    }
                    staged.quant[tq].valid = true;
                    staged.hasQuant[tq] = true;
                    off += 64;
                }
            } else if (marker == 0xC4u) {
                hdr.seenDht = true;
                size_t off = 0;
                while (off < segPayload) {
                    if (off + 17 > segPayload) return false;
                    const uint8_t tcTh = seg[off++];
                    const uint8_t tc = tcTh >> 4;
                    const uint8_t th = tcTh & 0x0Fu;
                    if (tc > 1 || th >= 4) return false;
                    const uint8_t* bits = seg + off;
                    off += 16;
                    uint16_t count = 0;
                    for (int i = 0; i < 16; ++i) count = uint16_t(count + bits[i]);
                    if (count > 256 || off + count > segPayload) return false;
                    if (!validateHuffSpec(bits, count)) return false;
                    StagedHuffSpec& spec = (tc == 0) ? staged.dc[th] : staged.ac[th];
                    spec = { true, bits, seg + off, count };
                    off += count;
                }
            } else if (marker == 0xDDu) {
                if (segPayload != 2) return false;
                hdr.dri = (unsigned(seg[0]) << 8) | seg[1];
            } else if (marker == 0xC0u) {
                if (seenSof || segPayload < 6) return false;
                const uint8_t precision = seg[0];
                hdr.height = (unsigned(seg[1]) << 8) | seg[2];
                hdr.width = (unsigned(seg[3]) << 8) | seg[4];
                const uint8_t nf = seg[5];
                if (precision != 8 || nf != 3 || segPayload != 6 + 3 * 3) return false;
                if (hdr.width != target.width || hdr.height != target.height ||
                    hdr.width < 2 || hdr.height < 2 || (hdr.width & 1u) || (hdr.height & 1u)) {
                    return false;
                }
                for (int c = 0; c < 3; ++c) {
                    hdr.comp[c].id = seg[6 + c * 3];
                    hdr.comp[c].hSamp = seg[7 + c * 3] >> 4;
                    hdr.comp[c].vSamp = seg[7 + c * 3] & 0x0Fu;
                    hdr.comp[c].qSel = seg[8 + c * 3];
                    if (hdr.comp[c].qSel >= 4) return false;
                }
                if (hdr.comp[0].id == hdr.comp[1].id ||
                    hdr.comp[0].id == hdr.comp[2].id ||
                    hdr.comp[1].id == hdr.comp[2].id) {
                    return false;
                }
                if (hdr.comp[0].hSamp == 2 && hdr.comp[0].vSamp == 1 &&
                    hdr.comp[1].hSamp == 1 && hdr.comp[1].vSamp == 1 &&
                    hdr.comp[2].hSamp == 1 && hdr.comp[2].vSamp == 1) {
                    hdr.subsampling = 422;
                    hdr.mcuW = 16;
                    hdr.mcuH = 8;
                } else if (hdr.comp[0].hSamp == 2 && hdr.comp[0].vSamp == 2 &&
                           hdr.comp[1].hSamp == 1 && hdr.comp[1].vSamp == 1 &&
                           hdr.comp[2].hSamp == 1 && hdr.comp[2].vSamp == 1) {
                    hdr.subsampling = 420;
                    hdr.mcuW = 16;
                    hdr.mcuH = 16;
                } else if (hdr.comp[0].hSamp == 1 && hdr.comp[0].vSamp == 1 &&
                           hdr.comp[1].hSamp == 1 && hdr.comp[1].vSamp == 1 &&
                           hdr.comp[2].hSamp == 1 && hdr.comp[2].vSamp == 1) {
                    hdr.subsampling = 444;
                    hdr.mcuW = 8;
                    hdr.mcuH = 8;
                } else {
                    return false;
                }
                hdr.mcuCols = (hdr.width + hdr.mcuW - 1) / hdr.mcuW;
                hdr.mcuRows = (hdr.height + hdr.mcuH - 1) / hdr.mcuH;
                hdr.totalMcus = hdr.mcuCols * hdr.mcuRows;
                seenSof = true;
            } else if ((marker >= 0xC1u && marker <= 0xC3u) ||
                       (marker >= 0xC5u && marker <= 0xC7u) ||
                       (marker >= 0xC9u && marker <= 0xCBu) ||
                       (marker >= 0xCDu && marker <= 0xCFu)) {
                return false;
            } else if (marker == 0xDAu) {
                if (!seenSof || segPayload != 1 + 3 * 2 + 3) return false;
                if (seg[0] != 3) return false;
                for (int s = 0; s < 3; ++s) {
                    const uint8_t cs = seg[1 + s * 2];
                    const uint8_t tdTa = seg[2 + s * 2];
                    const uint8_t td = tdTa >> 4;
                    const uint8_t ta = tdTa & 0x0Fu;
                    if (td >= 4 || ta >= 4) return false;
                    if (cs != hdr.comp[s].id) return false;
                    hdr.comp[s].dcSel = td;
                    hdr.comp[s].acSel = ta;
                }
                if (seg[7] != 0 || seg[8] != 63 || seg[9] != 0) return false;
                hdr.scanStart = pos;

                const bool willInstallStd = !hdr.seenDht && !dcHuff[0].valid && !stdTablesInstalled;
                for (int c = 0; c < 3; ++c) {
                    const uint8_t qs = hdr.comp[c].qSel;
                    const uint8_t ds = hdr.comp[c].dcSel;
                    const uint8_t as = hdr.comp[c].acSel;
                    const bool qOk = staged.hasQuant[qs] || quant[qs].valid;
                    const bool dOk = staged.dc[ds].present || dcHuff[ds].valid || (willInstallStd && ds < 2);
                    const bool aOk = staged.ac[as].present || acHuff[as].valid || (willInstallStd && as < 2);
                    if (!qOk || !dOk || !aOk) return false;
                }

                // All header checks passed: commit staged tables atomically.
                for (int t = 0; t < 4; ++t) {
                    if (staged.hasQuant[t]) quant[t] = staged.quant[t];
                }
                if (willInstallStd) {
                    installStandardHuffmanTables();
                } else {
                    for (int t = 0; t < 4; ++t) {
                        if (staged.dc[t].present) {
                            dcHuff[t].build(staged.dc[t].bits, staged.dc[t].vals, staged.dc[t].count);
                        }
                        if (staged.ac[t].present) {
                            acHuff[t].build(staged.ac[t].bits, staged.ac[t].vals, staged.ac[t].count);
                        }
                    }
                }
                return true;
            }
        }
        return false;
    }

    static __forceinline void packChroma422(uint8_t* dstUV, const uint8_t u[64], const uint8_t v[64])
    {
        for (unsigned r = 0; r < 4u; ++r) {
            const __m128i u0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u + (r * 2u) * 8u));
            const __m128i u1 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u + (r * 2u + 1u) * 8u));
            const __m128i v0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v + (r * 2u) * 8u));
            const __m128i v1 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v + (r * 2u + 1u) * 8u));
            const __m128i uAvg = _mm_avg_epu8(u0, u1);
            const __m128i vAvg = _mm_avg_epu8(v0, v1);
            _mm_store_si128(reinterpret_cast<__m128i*>(dstUV), _mm_unpacklo_epi8(uAvg, vAvg));
            dstUV += kStripWidth;
        }
    }

    static __forceinline void packChroma420(uint8_t* dstUV, const uint8_t u[64], const uint8_t v[64])
    {
        for (unsigned r = 0; r < 8u; ++r) {
            const __m128i ur = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u + r * 8u));
            const __m128i vr = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v + r * 8u));
            _mm_store_si128(reinterpret_cast<__m128i*>(dstUV), _mm_unpacklo_epi8(ur, vr));
            dstUV += kStripWidth;
        }
    }

    static __forceinline void packChroma444(uint8_t* dstUV, const uint8_t u[64], const uint8_t v[64])
    {
        for (unsigned r = 0; r < 4u; ++r) {
            const uint8_t* u0p = u + (r * 2u) * 8u;
            const uint8_t* u1p = u + (r * 2u + 1u) * 8u;
            const uint8_t* v0p = v + (r * 2u) * 8u;
            const uint8_t* v1p = v + (r * 2u + 1u) * 8u;
            for (unsigned c = 0; c < 4u; ++c) {
                dstUV[2 * c]     = uint8_t((unsigned(u0p[2*c]) + u0p[2*c+1] + u1p[2*c] + u1p[2*c+1] + 2u) >> 2);
                dstUV[2 * c + 1] = uint8_t((unsigned(v0p[2*c]) + v0p[2*c+1] + v1p[2*c] + v1p[2*c+1] + 2u) >> 2);
            }
            dstUV += kStripWidth;
        }
    }

    template <unsigned Subsampling>
    bool decodeIntervalRangeTyped(
        const uint8_t* data,
        const FrameHeader& hdr,
        const FastMjpegTarget& target,
        uint32_t ivBegin,
        uint32_t ivEnd,
        uint32_t startOff,
        uint32_t endOff,
        bool checkTrailingMarkers) const
    {
        const HuffTable& dcY = dcHuff[hdr.comp[0].dcSel];
        const HuffTable& acY = acHuff[hdr.comp[0].acSel];
        const QuantTable& qY = quant[hdr.comp[0].qSel];
        const HuffTable& dcU = dcHuff[hdr.comp[1].dcSel];
        const HuffTable& acU = acHuff[hdr.comp[1].acSel];
        const QuantTable& qU = quant[hdr.comp[1].qSel];
        const HuffTable& dcV = dcHuff[hdr.comp[2].dcSel];
        const HuffTable& acV = acHuff[hdr.comp[2].acSel];
        const QuantTable& qV = quant[hdr.comp[2].qSel];

        constexpr unsigned kMcuW = (Subsampling == 444u) ? 8u : 16u;
        constexpr unsigned kMcuH = (Subsampling == 420u) ? 16u : 8u;
        StripWriter<kMcuW, kMcuH> strip;
        alignas(16) uint8_t bu[64], bv[64];

        BitReader br(data + startOff, data + endOff);
        unsigned mcuIdx = ivBegin * hdr.dri;
        unsigned mcuRow = mcuIdx / hdr.mcuCols;
        unsigned mcuCol = mcuIdx - mcuRow * hdr.mcuCols;

        for (uint32_t iv = ivBegin; iv < ivEnd; ++iv) {
            int predY = 0, predU = 0, predV = 0;
            const unsigned mcuStop = std::min(hdr.totalMcus, mcuIdx + hdr.dri);
            for (; mcuIdx < mcuStop; ++mcuIdx) {
                const unsigned lx = strip.beginMcu(mcuCol, mcuRow, target, proxyLookup);
                if constexpr (Subsampling == 422u) {
                    if (!decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx + 8u) ||
                        !decodeBlock8x8<8u>(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8<8u>(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    packChroma422(strip.uvBuf + lx, bu, bv);
                } else if constexpr (Subsampling == 420u) {
                    if (!decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx + 8u) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + 8u * kStripWidth + lx) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + 8u * kStripWidth + lx + 8u) ||
                        !decodeBlock8x8<8u>(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8<8u>(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    packChroma420(strip.uvBuf + lx, bu, bv);
                } else {
                    if (!decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx) ||
                        !decodeBlock8x8<8u>(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8<8u>(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    packChroma444(strip.uvBuf + lx, bu, bv);
                }
                if (++mcuCol == hdr.mcuCols) { mcuCol = 0; ++mcuRow; }
            }
            if (iv + 1u < ivEnd) {
                if (!br.consumeRestartMarker(uint8_t(iv & 7u))) return false;
            }
        }
        if (checkTrailingMarkers && !br.verifyNoExtraMarkersBeforeEoi()) return false;
        strip.flush(target, proxyLookup);
        return true;
    }

    template <unsigned Subsampling>
    #if defined(_MSC_VER)
    __declspec(noinline)
    #endif
    bool decodeIntervalRangeAvx2(
        const uint8_t* data,
        const FrameHeader& hdr,
        const FastMjpegTarget& target,
        uint32_t ivBegin,
        uint32_t ivEnd,
        uint32_t startOff,
        uint32_t endOff,
        bool checkTrailingMarkers) const
    {
        ZeroUpperGuardAvx2 zu;
        const HuffTable& dcY = dcHuff[hdr.comp[0].dcSel];
        const HuffTable& acY = acHuff[hdr.comp[0].acSel];
        const QuantTable& qY = quant[hdr.comp[0].qSel];
        const HuffTable& dcU = dcHuff[hdr.comp[1].dcSel];
        const HuffTable& acU = acHuff[hdr.comp[1].acSel];
        const QuantTable& qU = quant[hdr.comp[1].qSel];
        const HuffTable& dcV = dcHuff[hdr.comp[2].dcSel];
        const HuffTable& acV = acHuff[hdr.comp[2].acSel];
        const QuantTable& qV = quant[hdr.comp[2].qSel];

        constexpr unsigned kMcuW = 16u;
        constexpr unsigned kMcuH = (Subsampling == 420u) ? 16u : 8u;
        StripWriter<kMcuW, kMcuH, true> strip;
        alignas(32) int16_t coeffA[64], coeffB[64];
        alignas(32) int16_t coeffDc[64] = {};

        BitReader br(data + startOff, data + endOff);
        unsigned mcuIdx = ivBegin * hdr.dri;
        unsigned mcuRow = mcuIdx / hdr.mcuCols;
        unsigned mcuCol = mcuIdx - mcuRow * hdr.mcuCols;

        for (uint32_t iv = ivBegin; iv < ivEnd; ++iv) {
            int predY = 0, predU = 0, predV = 0;
            const unsigned mcuStop = std::min(hdr.totalMcus, mcuIdx + hdr.dri);
            for (; mcuIdx < mcuStop; ++mcuIdx) {
                const unsigned lx = strip.beginMcu(mcuCol, mcuRow, target, proxyLookup);
                if (!decodeLumaPairAvx2(br, dcY, acY, qY, predY, coeffA, coeffB, coeffDc, strip.yBuf + lx)) return false;
                if constexpr (Subsampling == 420u) {
                    if (!decodeLumaPairAvx2(br, dcY, acY, qY, predY, coeffA, coeffB, coeffDc, strip.yBuf + 8u * kStripWidth + lx)) return false;
                }
                int16_t dcU0 = 0, dcV0 = 0;
                const int ku = decodeEntropyBlock<true>(br, dcU, acU, qU, predU, coeffA, dcU0);
                if (ku < 0) return false;
                const int kv = decodeEntropyBlock<true>(br, dcV, acV, qV, predV, coeffB, dcV0);
                if (kv < 0) return false;
                if ((ku | kv) == 0) {
                    const uint16_t pair = uint16_t(dcToPixel(dcU0) | (uint16_t(dcToPixel(dcV0)) << 8));
                    const uint64_t fill = uint64_t(pair) * 0x0001000100010001ull;
                    constexpr unsigned kRows = (Subsampling == 420u) ? 8u : 4u;
                    uint8_t* dstUV = strip.uvBuf + lx;
                    for (unsigned r = 0; r < kRows; ++r) {
                        std::memcpy(dstUV + r * kStripWidth, &fill, 8);
                        std::memcpy(dstUV + r * kStripWidth + 8u, &fill, 8);
                    }
                } else {
                    const int16_t* pU = coeffA;
                    const int16_t* pV = coeffB;
                    if (ku == 0) { coeffDc[0] = dcU0; pU = coeffDc; }
                    else if (kv == 0) { coeffDc[0] = dcV0; pV = coeffDc; }
                    if constexpr (Subsampling == 422u) {
                        idctPairPackChroma422Avx2(pU, pV, strip.uvBuf + lx);
                    } else {
                        idctPairPackChroma420Avx2(pU, pV, strip.uvBuf + lx);
                    }
                }
                if (++mcuCol == hdr.mcuCols) { mcuCol = 0; ++mcuRow; }
            }
            if (iv + 1u < ivEnd) {
                if (!br.consumeRestartMarker(uint8_t(iv & 7u))) return false;
            }
        }
        if (checkTrailingMarkers && !br.verifyNoExtraMarkersBeforeEoi()) return false;
        strip.flush(target, proxyLookup);
        return true;
    }

    bool decodeIntervalRange(
        const uint8_t* data,
        const FrameHeader& hdr,
        const FastMjpegTarget& target,
        uint32_t ivBegin,
        uint32_t ivEnd,
        uint32_t startOff,
        uint32_t endOff,
        bool checkTrailingMarkers) const
    {
        if (ivBegin >= ivEnd) return true;
        if (hdr.subsampling == 422u) {
            if (hasAvx2()) {
                return decodeIntervalRangeAvx2<422u>(data, hdr, target, ivBegin, ivEnd, startOff, endOff, checkTrailingMarkers);
            }
            return decodeIntervalRangeTyped<422u>(data, hdr, target, ivBegin, ivEnd, startOff, endOff, checkTrailingMarkers);
        }
        if (hdr.subsampling == 420u) {
            if (hasAvx2()) {
                return decodeIntervalRangeAvx2<420u>(data, hdr, target, ivBegin, ivEnd, startOff, endOff, checkTrailingMarkers);
            }
            return decodeIntervalRangeTyped<420u>(data, hdr, target, ivBegin, ivEnd, startOff, endOff, checkTrailingMarkers);
        }
        return decodeIntervalRangeTyped<444u>(data, hdr, target, ivBegin, ivEnd, startOff, endOff, checkTrailingMarkers);
    }

    bool decodeWorkerSlice(unsigned workerIndex) const
    {
        const WorkerSlice& begin = slices[workerIndex];
        const WorkerSlice& end = slices[workerIndex + 1];
        if (begin.iv >= end.iv) return true;
        return decodeIntervalRange(job.data, *job.hdr, *job.target,
            begin.iv, end.iv, begin.startOff, end.markerPos, false);
    }

    template <unsigned Subsampling>
    bool decodeSerialNoDriTyped(const uint8_t* data, size_t bytes, const FrameHeader& hdr,
        const FastMjpegTarget& target) const
    {
        const HuffTable& dcY = dcHuff[hdr.comp[0].dcSel];
        const HuffTable& acY = acHuff[hdr.comp[0].acSel];
        const QuantTable& qY = quant[hdr.comp[0].qSel];
        const HuffTable& dcU = dcHuff[hdr.comp[1].dcSel];
        const HuffTable& acU = acHuff[hdr.comp[1].acSel];
        const QuantTable& qU = quant[hdr.comp[1].qSel];
        const HuffTable& dcV = dcHuff[hdr.comp[2].dcSel];
        const HuffTable& acV = acHuff[hdr.comp[2].acSel];
        const QuantTable& qV = quant[hdr.comp[2].qSel];

        constexpr unsigned kMcuW = (Subsampling == 444u) ? 8u : 16u;
        constexpr unsigned kMcuH = (Subsampling == 420u) ? 16u : 8u;
        StripWriter<kMcuW, kMcuH> strip;
        alignas(16) uint8_t bu[64], bv[64];

        BitReader br(data + hdr.scanStart, data + bytes);
        int predY = 0, predU = 0, predV = 0;

        for (unsigned mcuRow = 0; mcuRow < hdr.mcuRows; ++mcuRow) {
            for (unsigned mcuCol = 0; mcuCol < hdr.mcuCols; ++mcuCol) {
                const unsigned lx = strip.beginMcu(mcuCol, mcuRow, target, proxyLookup);
                if constexpr (Subsampling == 422u) {
                    if (!decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx + 8u) ||
                        !decodeBlock8x8<8u>(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8<8u>(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    packChroma422(strip.uvBuf + lx, bu, bv);
                } else if constexpr (Subsampling == 420u) {
                    if (!decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx + 8u) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + 8u * kStripWidth + lx) ||
                        !decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + 8u * kStripWidth + lx + 8u) ||
                        !decodeBlock8x8<8u>(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8<8u>(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    packChroma420(strip.uvBuf + lx, bu, bv);
                } else {
                    if (!decodeBlock8x8<kStripWidth>(br, dcY, acY, qY, predY, strip.yBuf + lx) ||
                        !decodeBlock8x8<8u>(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8<8u>(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    packChroma444(strip.uvBuf + lx, bu, bv);
                }
            }
        }
        strip.flush(target, proxyLookup);
        return true;
    }

    template <unsigned Subsampling>
    #if defined(_MSC_VER)
    __declspec(noinline)
    #endif
    bool decodeSerialNoDriAvx2(const uint8_t* data, size_t bytes, const FrameHeader& hdr,
        const FastMjpegTarget& target) const
    {
        ZeroUpperGuardAvx2 zu;
        const HuffTable& dcY = dcHuff[hdr.comp[0].dcSel];
        const HuffTable& acY = acHuff[hdr.comp[0].acSel];
        const QuantTable& qY = quant[hdr.comp[0].qSel];
        const HuffTable& dcU = dcHuff[hdr.comp[1].dcSel];
        const HuffTable& acU = acHuff[hdr.comp[1].acSel];
        const QuantTable& qU = quant[hdr.comp[1].qSel];
        const HuffTable& dcV = dcHuff[hdr.comp[2].dcSel];
        const HuffTable& acV = acHuff[hdr.comp[2].acSel];
        const QuantTable& qV = quant[hdr.comp[2].qSel];

        constexpr unsigned kMcuW = 16u;
        constexpr unsigned kMcuH = (Subsampling == 420u) ? 16u : 8u;
        StripWriter<kMcuW, kMcuH, true> strip;
        alignas(32) int16_t coeffA[64], coeffB[64];
        alignas(32) int16_t coeffDc[64] = {};

        BitReader br(data + hdr.scanStart, data + bytes);
        int predY = 0, predU = 0, predV = 0;

        for (unsigned mcuRow = 0; mcuRow < hdr.mcuRows; ++mcuRow) {
            for (unsigned mcuCol = 0; mcuCol < hdr.mcuCols; ++mcuCol) {
                const unsigned lx = strip.beginMcu(mcuCol, mcuRow, target, proxyLookup);
                if (!decodeLumaPairAvx2(br, dcY, acY, qY, predY, coeffA, coeffB, coeffDc, strip.yBuf + lx)) return false;
                if constexpr (Subsampling == 420u) {
                    if (!decodeLumaPairAvx2(br, dcY, acY, qY, predY, coeffA, coeffB, coeffDc, strip.yBuf + 8u * kStripWidth + lx)) return false;
                }
                int16_t dcU0 = 0, dcV0 = 0;
                const int ku = decodeEntropyBlock<true>(br, dcU, acU, qU, predU, coeffA, dcU0);
                if (ku < 0) return false;
                const int kv = decodeEntropyBlock<true>(br, dcV, acV, qV, predV, coeffB, dcV0);
                if (kv < 0) return false;
                if ((ku | kv) == 0) {
                    const uint16_t pair = uint16_t(dcToPixel(dcU0) | (uint16_t(dcToPixel(dcV0)) << 8));
                    const uint64_t fill = uint64_t(pair) * 0x0001000100010001ull;
                    constexpr unsigned kRows = (Subsampling == 420u) ? 8u : 4u;
                    uint8_t* dstUV = strip.uvBuf + lx;
                    for (unsigned r = 0; r < kRows; ++r) {
                        std::memcpy(dstUV + r * kStripWidth, &fill, 8);
                        std::memcpy(dstUV + r * kStripWidth + 8u, &fill, 8);
                    }
                } else {
                    const int16_t* pU = coeffA;
                    const int16_t* pV = coeffB;
                    if (ku == 0) { coeffDc[0] = dcU0; pU = coeffDc; }
                    else if (kv == 0) { coeffDc[0] = dcV0; pV = coeffDc; }
                    if constexpr (Subsampling == 422u) {
                        idctPairPackChroma422Avx2(pU, pV, strip.uvBuf + lx);
                    } else {
                        idctPairPackChroma420Avx2(pU, pV, strip.uvBuf + lx);
                    }
                }
            }
        }
        strip.flush(target, proxyLookup);
        return true;
    }

    bool decodeSerialNoDri(const uint8_t* data, size_t bytes, const FrameHeader& hdr,
        const FastMjpegTarget& target) const
    {
        if (hdr.subsampling == 422u) {
            if (hasAvx2()) return decodeSerialNoDriAvx2<422u>(data, bytes, hdr, target);
            return decodeSerialNoDriTyped<422u>(data, bytes, hdr, target);
        }
        if (hdr.subsampling == 420u) {
            if (hasAvx2()) return decodeSerialNoDriAvx2<420u>(data, bytes, hdr, target);
            return decodeSerialNoDriTyped<420u>(data, bytes, hdr, target);
        }
        return decodeSerialNoDriTyped<444u>(data, bytes, hdr, target);
    }

    void waitForPendingWorkers()
    {
        for (int s = 0; s < kBarrierSpinIters; ++s) {
            if (pendingWorkers.load(std::memory_order_acquire) == 0u) return;
            _mm_pause();
        }
        for (int y = 0; y < kBarrierYieldIters; ++y) {
            if (pendingWorkers.load(std::memory_order_acquire) == 0u) return;
            std::this_thread::yield();
        }
        pendingWaiting.store(true, std::memory_order_seq_cst);
        for (;;) {
            const uint32_t rem = pendingWorkers.load(std::memory_order_seq_cst);
            if (rem == 0u) break;
            pendingWorkers.wait(rem, std::memory_order_acquire);
        }
        pendingWaiting.store(false, std::memory_order_relaxed);
    }

    bool decode(const uint8_t* data, size_t bytes, const FastMjpegTarget& target, FastMjpegFrameInfo* infoOut)
    {
        if (!target.yPlane || !target.uvPlane ||
            target.width < 2u || target.height < 2u ||
            target.width > 65535u || target.height > 65535u ||
            target.yStride < 0 || target.uvStride < 0 ||
            unsigned(target.yStride) < target.width || unsigned(target.uvStride) < target.width ||
            bytes > UINT32_MAX) {
            return false;
        }
        FrameHeader hdr;
        if (!parseHeaders(data, bytes, target, hdr)) return false;

        buildProxyLookup(proxyLookup, target, hdr.mcuH, hdr.mcuRows);

        bool ok = false;
        unsigned usedWorkers = 1;

        if (hdr.dri > 0) {
            const unsigned totalIntervals = (hdr.totalMcus + hdr.dri - 1) / hdr.dri;
            usedWorkers = (totalIntervals >= 8 && hdr.totalMcus >= 512)
                ? std::min(workerCount, totalIntervals)
                : 1u;

            if (usedWorkers > 1) {
                // Keep sparse sample count around ~128 across the entire frame
                // (power-of-two mask avoids integer division in the scan loop).
                uint32_t sampleStride = 1u;
                while ((totalIntervals / sampleStride) > 128u && sampleStride < (1u << 20)) {
                    sampleStride <<= 1;
                }
                const uint32_t sampleMask = sampleStride - 1u;
                const size_t scanLen = bytes > hdr.scanStart ? (bytes - hdr.scanStart) : 0;
                const bool parallelScan = scanLen >= kParallelScanMinBytes;

                const uint32_t maxMarkers = totalIntervals - 1u;
                job.data = data;
                job.bytes = bytes;
                job.hdr = &hdr;
                job.target = &target;
                job.activeWorkers = usedWorkers;
                job.sampleMask = sampleMask;
                job.maxMarkers = maxMarkers;
                job.parallelScan = parallelScan;
                job.failed.store(false, std::memory_order_relaxed);

                if (parallelScan) {
                    job.scanValid = false;
                    scanDone.store(0u, std::memory_order_release);
                    scanDoneWaiting.store(false, std::memory_order_release);
                    pendingWorkers.store(usedWorkers - 1u, std::memory_order_release);
                    pendingWaiting.store(false, std::memory_order_release);
                    const uint64_t nextEpoch = ++dispatchEpoch;
                    for (unsigned id = 1; id < usedWorkers; ++id) {
                        auto& slot = wakeSlots[id];
                        slot.wakeEpoch.store(nextEpoch, std::memory_order_release);
                        slot.wakeEpoch.notify_one();
                    }

                    runScanChunk(0);
                    const uint32_t targetDone = usedWorkers - 1u;
                    bool doneFast = false;
                    for (int s = 0; s < kBarrierSpinIters; ++s) {
                        if (scanDone.load(std::memory_order_acquire) >= targetDone) { doneFast = true; break; }
                        _mm_pause();
                    }
                    if (!doneFast) {
                        for (int y = 0; y < kBarrierYieldIters; ++y) {
                            if (scanDone.load(std::memory_order_acquire) >= targetDone) { doneFast = true; break; }
                            std::this_thread::yield();
                        }
                    }
                    if (!doneFast) {
                        scanDoneWaiting.store(true, std::memory_order_seq_cst);
                        for (;;) {
                            const uint32_t cur = scanDone.load(std::memory_order_seq_cst);
                            if (cur >= targetDone) break;
                            scanDone.wait(cur, std::memory_order_acquire);
                        }
                        scanDoneWaiting.store(false, std::memory_order_relaxed);
                    }

                    job.scanValid = finalizeScanAndSlice(hdr.scanStart, bytes, usedWorkers, totalIntervals, usedWorkers);
                    scanReadyEpoch.store(nextEpoch, std::memory_order_seq_cst);
                    if (scanReadyWaiters.load(std::memory_order_seq_cst) > 0u) {
                        scanReadyEpoch.notify_all();
                    }

                    if (job.scanValid && !decodeWorkerSlice(0)) {
                        job.failed.store(true, std::memory_order_relaxed);
                    }
                    waitForPendingWorkers();
                    ok = job.scanValid && !job.failed.load(std::memory_order_relaxed);
                } else {
                    // Single-thread scan avoids a second barrier on small payloads.
                    scanMarkerChunk(data, bytes, hdr.scanStart, hdr.scanStart, bytes, sampleMask, maxMarkers, scanChunks[0]);
                    if (!finalizeScanAndSlice(hdr.scanStart, bytes, 1u, totalIntervals, usedWorkers)) {
                        return false;
                    }
                    job.scanValid = true;
                    pendingWorkers.store(usedWorkers - 1u, std::memory_order_release);
                    pendingWaiting.store(false, std::memory_order_release);
                    const uint64_t nextEpoch = ++dispatchEpoch;
                    for (unsigned id = 1; id < usedWorkers; ++id) {
                        auto& slot = wakeSlots[id];
                        slot.wakeEpoch.store(nextEpoch, std::memory_order_release);
                        slot.wakeEpoch.notify_one();
                    }

                    if (!decodeWorkerSlice(0)) {
                        job.failed.store(true, std::memory_order_relaxed);
                    }
                    waitForPendingWorkers();
                    ok = !job.failed.load(std::memory_order_relaxed);
                }
            } else {
                // Single-worker DRI > 0: decode in one streaming pass without a
                // separate marker-scan pass or marker array.
                ok = decodeIntervalRange(data, hdr, target, 0u, totalIntervals,
                    uint32_t(hdr.scanStart), uint32_t(bytes), true);
            }
        } else {
            ok = decodeSerialNoDri(data, bytes, hdr, target);
        }

        if (ok) {
            lastParallel = usedWorkers > 1;
            if (infoOut) {
                infoOut->width = hdr.width;
                infoOut->height = hdr.height;
                infoOut->chromaSubsampling = hdr.subsampling;
                infoOut->restartInterval = hdr.dri;
                infoOut->workersUsed = usedWorkers;
            }
        }
        return ok;
    }
};

FastMjpegDecoder::FastMjpegDecoder(unsigned workerThreads)
    : p_(std::make_unique<Impl>(workerThreads)) {}

FastMjpegDecoder::~FastMjpegDecoder() = default;

bool FastMjpegDecoder::decodeToNv12(const uint8_t* data, size_t bytes,
    const FastMjpegTarget& target, FastMjpegFrameInfo* infoOut)
{
    return p_->decode(data, bytes, target, infoOut);
}

unsigned FastMjpegDecoder::maxWorkers() const
{
    return p_->workerCount;
}

bool FastMjpegDecoder::lastDecodeWasParallel() const
{
    return p_->lastParallel;
}

} // namespace veyra::source
