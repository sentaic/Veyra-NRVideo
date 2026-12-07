#include "veyra/source/FastMjpegDecoder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <emmintrin.h>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace veyra::source {

namespace {

constexpr int kFastHuffBits = 10;
constexpr int kFastHuffSize = 1 << kFastHuffBits;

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

struct HuffTable {
    bool valid = false;
    uint8_t rawBits[16] = {};
    uint8_t rawVals[256] = {};
    uint16_t rawValCount = 0;

    // Fast 10-bit lookup: (len << 8) | symbol; 0 means code > 10 bits.
    uint16_t fast[kFastHuffSize] = {};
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
        std::memset(fast, 0, sizeof(fast));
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
            if (idx + n > count) { valid = false; return false; }
            if (n == 0) {
                maxCode[len] = -1;
                valOffset[len] = 0;
            } else {
                valOffset[len] = idx - code;
                if (len <= kFastHuffBits) {
                    const int shift = kFastHuffBits - len;
                    const int repeat = 1 << shift;
                    for (int i = 0; i < n; ++i) {
                        const uint16_t entry = uint16_t((len << 8) | vals[idx + i]);
                        const int base = (code + i) << shift;
                        if (base + repeat > kFastHuffSize) { valid = false; return false; }
                        for (int r = 0; r < repeat; ++r) fast[base + r] = entry;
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

struct BitReader {
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    uint64_t bitBuf = 0;
    int bitCount = 0;
    bool eof = false;

    BitReader(const uint8_t* begin, const uint8_t* finish)
        : ptr(begin), end(finish) {}

    __forceinline void refill()
    {
        if (bitCount > 32 || eof) return;
        // Fast path: load 4 bytes at once if none of them is 0xFF.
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
        // Slow path: handle 0xFF 0x00 byte stuffing and end of interval.
        while (bitCount <= 56) {
            if (ptr >= end) {
                eof = true;
                return;
            }
            const uint8_t b = *ptr++;
            if (b == 0xFF) {
                if (ptr >= end) {
                    eof = true;
                    return;
                }
                const uint8_t next = *ptr++;
                if (next != 0x00) {
                    ptr -= 2;
                    eof = true;
                    return;
                }
            }
            bitBuf |= uint64_t(b) << (56 - bitCount);
            bitCount += 8;
        }
    }

    __forceinline int decodeHuff(const HuffTable& table)
    {
        if (bitCount < 16) refill();
        const uint32_t peek = uint32_t(bitBuf >> (64 - kFastHuffBits));
        const uint16_t entry = table.fast[peek];
        if (entry) {
            const int len = entry >> 8;
            if (len > bitCount) return -1;
            bitBuf <<= len;
            bitCount -= len;
            return entry & 0xFF;
        }
        const uint32_t code16 = uint32_t(bitBuf >> 48);
        for (int len = kFastHuffBits + 1; len <= 16; ++len) {
            const int32_t c = int32_t(code16 >> (16 - len));
            if (c <= table.maxCode[len]) {
                if (len > bitCount) return -1;
                bitBuf <<= len;
                bitCount -= len;
                const int idx = c + table.valOffset[len];
                if (unsigned(idx) >= 256u) return -1;
                return table.values[idx];
            }
        }
        return -1;
    }

    __forceinline bool receiveExtendChecked(int nbits, int& out)
    {
        if (nbits == 0) { out = 0; return true; }
        if (bitCount < nbits) refill();
        if (bitCount < nbits) return false;
        const int v = int(bitBuf >> (64 - nbits));
        bitBuf <<= nbits;
        bitCount -= nbits;
        const int half = 1 << (nbits - 1);
        out = v < half ? (v + ((-1 << nbits) + 1)) : v;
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
    // Even: m=4 -> 8192, m=2 -> 10703, m=6 -> 4433
    // Odd:  m=1 -> 11363, m=3 -> 9633, m=5 -> 6436, m=7 -> 2260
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

    // Interleave pairs for 4-lane _mm_madd_epi16
    const __m128i x04_lo = _mm_unpacklo_epi16(r0, r4);
    const __m128i x04_hi = _mm_unpackhi_epi16(r0, r4);
    const __m128i x26_lo = _mm_unpacklo_epi16(r2, r6);
    const __m128i x26_hi = _mm_unpackhi_epi16(r2, r6);

    const __m128i x13_lo = _mm_unpacklo_epi16(r1, r3);
    const __m128i x13_hi = _mm_unpackhi_epi16(r1, r3);
    const __m128i x57_lo = _mm_unpacklo_epi16(r5, r7);
    const __m128i x57_hi = _mm_unpackhi_epi16(r5, r7);

    // Even terms (low 4 lanes & high 4 lanes)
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

    // Odd terms (exact 4x4 DCT-IV dot products)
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

// Decode one 8x8 block (stored in transposed zigzag order during entropy decode)
// and emit 8x8 uint8 pixels into `out[64]` (row-major, stride 8).
__forceinline bool decodeBlock8x8(
    BitReader& br,
    const HuffTable& dcTable,
    const HuffTable& acTable,
    const QuantTable& quant,
    int& dcPred,
    uint8_t out[64])
{
    const int dcSym = br.decodeHuff(dcTable);
    if (dcSym < 0 || dcSym > 11) return false;
    int dcDiff = 0;
    if (!br.receiveExtendChecked(dcSym, dcDiff)) return false;
    dcPred += dcDiff;
    const int16_t dcVal = int16_t(dcPred * quant.zigzag[0]);

    const int firstAc = br.decodeHuff(acTable);
    if (firstAc < 0) return false;
    if (firstAc == 0) {
        const int v = std::clamp(((int(dcVal) + 4) >> 3) + 128, 0, 255);
        std::memset(out, v, 64);
        return true;
    }

    alignas(16) int16_t coeff[64];
    const __m128i z = _mm_setzero_si128();
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff +  0), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff +  8), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 16), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 24), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 32), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 40), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 48), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coeff + 56), z);
    coeff[0] = dcVal;

    int k = 1;
    int sym = firstAc;
    for (;;) {
        const int run = sym >> 4;
        const int size = sym & 0x0F;
        if (size == 0) {
            if (run == 15) {
                k += 16;
                if (k >= 64) break;
            } else {
                break; // EOB
            }
        } else {
            k += run;
            if (k >= 64) return false;
            int ac = 0;
            if (!br.receiveExtendChecked(size, ac)) return false;
            coeff[kZigzagTransposed[k]] = int16_t(ac * quant.zigzag[k]);
            ++k;
            if (k >= 64) break;
        }
        sym = br.decodeHuff(acTable);
        if (sym < 0) return false;
    }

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

    _mm_storeu_si128(reinterpret_cast<__m128i*>(out +  0), _mm_packus_epi16(r0, r1));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 16), _mm_packus_epi16(r2, r3));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 32), _mm_packus_epi16(r4, r5));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 48), _mm_packus_epi16(r6, r7));
    return true;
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
    std::array<uint16_t, 64> srcX = {};
    std::array<uint16_t, 36> srcY = {};
    std::vector<uint8_t> rowFirstPy;
    std::vector<uint8_t> rowCountPy;
};

void buildProxyLookup(ProxyLookup& lookup, const FastMjpegTarget& target, unsigned mcuH, unsigned mcuRows)
{
    lookup.enabled = false;
    if (!target.proxy || !target.proxyWidth || !target.proxyHeight ||
        target.proxyWidth > lookup.srcX.size() || target.proxyHeight > lookup.srcY.size()) {
        return;
    }
    lookup.enabled = true;
    lookup.dst = target.proxy;
    lookup.width = target.proxyWidth;
    lookup.height = target.proxyHeight;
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

__forceinline void sampleProxyForMcu(
    const ProxyLookup& proxy,
    unsigned mcuCol,
    unsigned mcuRow,
    unsigned mcuW,
    unsigned mcuH,
    const uint8_t* lumaMcu,
    unsigned lumaMcuStride)
{
    if (!proxy.enabled || proxy.rowCountPy[mcuRow] == 0) return;
    const unsigned x0 = mcuCol * mcuW;
    const unsigned x1 = x0 + mcuW;
    const unsigned y0 = mcuRow * mcuH;
    const unsigned pyBegin = proxy.rowFirstPy[mcuRow];
    const unsigned pyEnd = pyBegin + proxy.rowCountPy[mcuRow];
    unsigned px = 0;
    while (px < proxy.width && proxy.srcX[px] < x0) ++px;
    if (px >= proxy.width || proxy.srcX[px] >= x1) return;
    const unsigned pxBegin = px;
    while (px < proxy.width && proxy.srcX[px] < x1) ++px;
    const unsigned pxEnd = px;
    for (unsigned py = pyBegin; py < pyEnd; ++py) {
        const unsigned ly = proxy.srcY[py] - y0;
        const uint8_t* row = lumaMcu + size_t(ly) * lumaMcuStride;
        uint8_t* out = proxy.dst + size_t(py) * proxy.width;
        for (unsigned c = pxBegin; c < pxEnd; ++c)
            out[c] = row[proxy.srcX[c] - x0];
    }
}

struct RstMarkerEntry {
    uint32_t markerPos; // offset of first 0xFF byte (end of previous interval)
    uint32_t nextStart; // offset right after FF D0..FF D7 (start of next interval)
    uint8_t  rstMod;    // 0..7
};

struct ChunkScanResult {
    std::vector<RstMarkerEntry> markers;
    uint32_t eoiPos = UINT32_MAX;
    bool invalid = false;
};

// Scan a byte sub-range [rangeBegin, rangeEnd) for RST0..RST7 and EOI markers.
// Boundary rule: a run of 0xFF fill bytes belongs strictly to the chunk
// containing its FIRST 0xFF byte (i == scanStart || data[i-1] != 0xFF).
void scanMarkerChunk(
    const uint8_t* data,
    size_t totalBytes,
    size_t scanStart,
    size_t rangeBegin,
    size_t rangeEnd,
    ChunkScanResult& out)
{
    out.markers.clear();
    out.eoiPos = UINT32_MAX;
    out.invalid = false;

    const __m128i ffVec = _mm_set1_epi8(static_cast<char>(-1));
    size_t i = rangeBegin;

    while (i < rangeEnd) {
        if (i + 16 <= rangeEnd) {
            const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
            uint32_t mask = uint32_t(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, ffVec)));
            if (mask == 0) {
                i += 16;
                continue;
            }
            const size_t base = i;
            i += 16;
            while (mask != 0) {
                const unsigned bit = unsigned(std::countr_zero(mask));
                mask &= mask - 1u;
                size_t p = base + bit;
                if (p > scanStart && data[p - 1] == 0xFF) continue;
                const size_t markerStart = p;
                while (p + 1 < totalBytes && data[p + 1] == 0xFF) ++p;
                if (p + 1 >= totalBytes) { i = rangeEnd; break; }
                const uint8_t m = data[p + 1];
                if (m == 0x00) continue;
                if (m >= 0xD0 && m <= 0xD7) {
                    out.markers.push_back({ uint32_t(markerStart), uint32_t(p + 2), uint8_t(m - 0xD0) });
                } else if (m == 0xD9) {
                    out.eoiPos = uint32_t(markerStart);
                    return;
                } else {
                    out.invalid = true;
                    return;
                }
            }
            continue;
        }
        // Tail < 16 bytes
        if (data[i] != 0xFF) { ++i; continue; }
        if (i > scanStart && data[i - 1] == 0xFF) { ++i; continue; }
        const size_t markerStart = i;
        size_t p = i;
        while (p + 1 < totalBytes && data[p + 1] == 0xFF) ++p;
        if (p + 1 >= totalBytes) break;
        const uint8_t m = data[p + 1];
        i = p + 2;
        if (m == 0x00) continue;
        if (m >= 0xD0 && m <= 0xD7) {
            out.markers.push_back({ uint32_t(markerStart), uint32_t(p + 2), uint8_t(m - 0xD0) });
        } else if (m == 0xD9) {
            out.eoiPos = uint32_t(markerStart);
            return;
        } else {
            out.invalid = true;
            return;
        }
    }
}

} // namespace

struct FastMjpegDecoder::Impl {
    QuantTable quant[4];
    HuffTable dcHuff[4];
    HuffTable acHuff[4];
    bool stdTablesInstalled = false;

    std::vector<ChunkScanResult> scanChunks;
    std::array<unsigned, 17> chunkPrefix = {}; // cumulative RST marker count before chunk c
    uint32_t frameEoiPos = 0;
    ProxyLookup proxyLookup;

    unsigned workerCount = 1;
    bool lastParallel = false;

    struct Job {
        const uint8_t* data = nullptr;
        size_t bytes = 0;
        const FrameHeader* hdr = nullptr;
        const FastMjpegTarget* target = nullptr;
        unsigned totalIntervals = 0;
        unsigned activeWorkers = 1;
        bool scanValid = false;
        std::atomic<bool> failed{false};
    };

    Job job;
    std::vector<std::thread> workers;
    std::atomic<uint32_t> epoch{0};
    uint8_t padEpoch[60] = {};
    std::atomic<uint32_t> scanDone{0};
    uint8_t padScanDone[60] = {};
    std::atomic<uint32_t> scanReadyEpoch{0};
    uint8_t padScanReady[60] = {};
    std::atomic<uint32_t> pendingWorkers{0};
    uint8_t padPending[60] = {};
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
        if (workerCount > 1) {
            workers.reserve(workerCount - 1);
            for (unsigned id = 1; id < workerCount; ++id) {
                workers.emplace_back([this, id] { workerMain(id); });
            }
        }
    }

    ~Impl()
    {
        if (!workers.empty()) {
            stopping.store(true, std::memory_order_release);
            epoch.fetch_add(1, std::memory_order_release);
            epoch.notify_all();
            for (auto& t : workers) {
                if (t.joinable()) t.join();
            }
        }
    }

    void runScanChunk(unsigned workerIndex)
    {
        const size_t scanStart = job.hdr->scanStart;
        const size_t scanLen = job.bytes > scanStart ? (job.bytes - scanStart) : 0;
        const size_t b0 = scanStart + (scanLen * workerIndex) / job.activeWorkers;
        const size_t b1 = scanStart + (scanLen * (workerIndex + 1)) / job.activeWorkers;
        scanMarkerChunk(job.data, job.bytes, scanStart, b0, b1, scanChunks[workerIndex]);
    }

    void workerMain(unsigned workerIndex)
    {
        uint32_t seenEpoch = 0;
        for (;;) {
            epoch.wait(seenEpoch, std::memory_order_acquire);
            seenEpoch = epoch.load(std::memory_order_acquire);
            if (stopping.load(std::memory_order_acquire)) return;
            if (workerIndex < job.activeWorkers) {
                runScanChunk(workerIndex);
                scanDone.fetch_add(1, std::memory_order_release);
                // Spin-wait briefly for thread 0's tiny O(activeWorkers) prefix sum.
                while (scanReadyEpoch.load(std::memory_order_acquire) != seenEpoch) {
                    _mm_pause();
                }
                if (job.scanValid && !decodeWorkerSlice(workerIndex)) {
                    job.failed.store(true, std::memory_order_relaxed);
                }
            }
            if (pendingWorkers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                pendingWorkers.notify_one();
            }
        }
    }

    bool finalizeScanPrefix(size_t totalBytes, unsigned activeChunks, unsigned expectedIntervals)
    {
        unsigned totalMarkers = 0;
        frameEoiPos = uint32_t(totalBytes);
        for (unsigned c = 0; c < activeChunks; ++c) {
            chunkPrefix[c] = totalMarkers;
            const auto& chunk = scanChunks[c];
            if (chunk.invalid) return false;
            if (!chunk.markers.empty()) {
                // Quick modulo-8 check on first and last marker of chunk (full per-marker
                // check happens lock-free inside each worker's own decodeIntervalRange).
                if (chunk.markers.front().rstMod != (totalMarkers & 7u)) return false;
                const unsigned lastIdx = totalMarkers + unsigned(chunk.markers.size()) - 1u;
                if (chunk.markers.back().rstMod != (lastIdx & 7u)) return false;
                totalMarkers += unsigned(chunk.markers.size());
            }
            if (chunk.eoiPos != UINT32_MAX) {
                frameEoiPos = chunk.eoiPos;
                // Any subsequent chunks after EOI must be ignored.
                for (unsigned k = c + 1; k <= activeChunks; ++k) chunkPrefix[k] = totalMarkers;
                return totalMarkers == expectedIntervals - 1u;
            }
        }
        chunkPrefix[activeChunks] = totalMarkers;
        return totalMarkers == expectedIntervals - 1u;
    }

    // Locate the marker table entry at global marker index `mIdx` directly inside scanChunks.
    __forceinline const RstMarkerEntry& markerAt(unsigned mIdx, unsigned activeChunks, unsigned& chunkHint) const
    {
        while (chunkHint + 1 < activeChunks && mIdx >= chunkPrefix[chunkHint + 1]) ++chunkHint;
        return scanChunks[chunkHint].markers[mIdx - chunkPrefix[chunkHint]];
    }

    void installStandardHuffmanTables()
    {
        dcHuff[0].build(kStdDcLumBits, kStdDcLumVals, uint16_t(sizeof(kStdDcLumVals)));
        dcHuff[1].build(kStdDcChrBits, kStdDcChrVals, uint16_t(sizeof(kStdDcChrVals)));
        acHuff[0].build(kStdAcLumBits, kStdAcLumVals, uint16_t(sizeof(kStdAcLumVals)));
        acHuff[1].build(kStdAcChrBits, kStdAcChrVals, uint16_t(sizeof(kStdAcChrVals)));
        stdTablesInstalled = true;
    }

    bool parseHeaders(const uint8_t* data, size_t bytes, const FastMjpegTarget& target, FrameHeader& hdr)
    {
        if (!data || bytes < 16 || data[0] != 0xFF || data[1] != 0xD8) return false;
        size_t pos = 2;
        bool seenSof = false;

        while (pos + 2 <= bytes) {
            if (data[pos] != 0xFF) return false;
            while (pos < bytes && data[pos] == 0xFF) ++pos;
            if (pos >= bytes) return false;
            const uint8_t marker = data[pos++];

            if (marker == 0xD9) return false;
            if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;

            if (pos + 2 > bytes) return false;
            const size_t segLen = (size_t(data[pos]) << 8) | data[pos + 1];
            if (segLen < 2 || pos + segLen > bytes) return false;
            const uint8_t* seg = data + pos + 2;
            const size_t segPayload = segLen - 2;
            pos += segLen;

            if (marker == 0xDB) {
                size_t off = 0;
                while (off < segPayload) {
                    const uint8_t pqTq = seg[off++];
                    const uint8_t pq = pqTq >> 4;
                    const uint8_t tq = pqTq & 0x0F;
                    if (pq != 0 || tq >= 4 || off + 64 > segPayload) return false;
                    for (int i = 0; i < 64; ++i) quant[tq].zigzag[i] = int16_t(seg[off + i]);
                    quant[tq].valid = true;
                    off += 64;
                }
            } else if (marker == 0xC4) {
                hdr.seenDht = true;
                size_t off = 0;
                while (off < segPayload) {
                    if (off + 17 > segPayload) return false;
                    const uint8_t tcTh = seg[off++];
                    const uint8_t tc = tcTh >> 4;
                    const uint8_t th = tcTh & 0x0F;
                    if (tc > 1 || th >= 4) return false;
                    const uint8_t* bits = seg + off;
                    off += 16;
                    uint16_t count = 0;
                    for (int i = 0; i < 16; ++i) count = uint16_t(count + bits[i]);
                    if (count > 256 || off + count > segPayload) return false;
                    HuffTable& table = (tc == 0) ? dcHuff[th] : acHuff[th];
                    if (!table.build(bits, seg + off, count)) return false;
                    off += count;
                }
            } else if (marker == 0xDD) {
                if (segPayload != 2) return false;
                hdr.dri = (unsigned(seg[0]) << 8) | seg[1];
            } else if (marker == 0xC0) {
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
                    hdr.comp[c].vSamp = seg[7 + c * 3] & 0x0F;
                    hdr.comp[c].qSel = seg[8 + c * 3];
                    if (hdr.comp[c].qSel >= 4) return false;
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
            } else if ((marker >= 0xC1 && marker <= 0xC3) ||
                       (marker >= 0xC5 && marker <= 0xC7) ||
                       (marker >= 0xC9 && marker <= 0xCB) ||
                       (marker >= 0xCD && marker <= 0xCF)) {
                return false;
            } else if (marker == 0xDA) {
                if (!seenSof || segPayload != 1 + 3 * 2 + 3) return false;
                if (seg[0] != 3) return false;
                for (int s = 0; s < 3; ++s) {
                    const uint8_t cs = seg[1 + s * 2];
                    const uint8_t tdTa = seg[2 + s * 2];
                    const uint8_t td = tdTa >> 4;
                    const uint8_t ta = tdTa & 0x0F;
                    if (td >= 4 || ta >= 4) return false;
                    if (cs != hdr.comp[s].id) return false;
                    hdr.comp[s].dcSel = td;
                    hdr.comp[s].acSel = ta;
                }
                if (seg[7] != 0 || seg[8] != 63 || seg[9] != 0) return false;
                hdr.scanStart = pos;

                if (!hdr.seenDht && !dcHuff[0].valid && !stdTablesInstalled) {
                    installStandardHuffmanTables();
                }
                for (int c = 0; c < 3; ++c) {
                    if (!quant[hdr.comp[c].qSel].valid ||
                        !dcHuff[hdr.comp[c].dcSel].valid ||
                        !acHuff[hdr.comp[c].acSel].valid) {
                        return false;
                    }
                }
                return true;
            }
        }
        return false;
    }

    static __forceinline void storeMcu422(
        const FastMjpegTarget& target,
        const ProxyLookup& proxy,
        unsigned mcuCol,
        unsigned mcuRow,
        const uint8_t y0[64],
        const uint8_t y1[64],
        const uint8_t u[64],
        const uint8_t v[64])
    {
        const unsigned x = mcuCol * 16;
        const unsigned y = mcuRow * 8;
        const bool full = (x + 16 <= target.width) && (y + 8 <= target.height);

        if (full) {
            uint8_t* dstY = target.yPlane + ptrdiff_t(y) * target.yStride + x;
            for (int row = 0; row < 8; ++row) {
                const __m128i lo = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y0 + row * 8));
                const __m128i hi = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y1 + row * 8));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dstY), _mm_unpacklo_epi64(lo, hi));
                dstY += target.yStride;
            }
            uint8_t* dstUV = target.uvPlane + ptrdiff_t(y / 2) * target.uvStride + x;
            for (int r = 0; r < 4; ++r) {
                const __m128i u0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u + (r * 2) * 8));
                const __m128i u1 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u + (r * 2 + 1) * 8));
                const __m128i v0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v + (r * 2) * 8));
                const __m128i v1 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v + (r * 2 + 1) * 8));
                const __m128i uAvg = _mm_avg_epu8(u0, u1);
                const __m128i vAvg = _mm_avg_epu8(v0, v1);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dstUV), _mm_unpacklo_epi8(uAvg, vAvg));
                dstUV += target.uvStride;
            }
        } else {
            const unsigned validW = std::min(16u, target.width - x);
            const unsigned validH = std::min(8u, target.height - y);
            uint8_t rowBuf[16];
            for (unsigned row = 0; row < validH; ++row) {
                std::memcpy(rowBuf, y0 + row * 8, 8);
                std::memcpy(rowBuf + 8, y1 + row * 8, 8);
                std::memcpy(target.yPlane + ptrdiff_t(y + row) * target.yStride + x, rowBuf, validW);
            }
            const unsigned chromaW = validW / 2;
            const unsigned chromaH = validH / 2;
            for (unsigned r = 0; r < chromaH; ++r) {
                uint8_t* dstUV = target.uvPlane + ptrdiff_t(y / 2 + r) * target.uvStride + x;
                const uint8_t* u0p = u + (r * 2) * 8;
                const uint8_t* u1p = u + (r * 2 + 1) * 8;
                const uint8_t* v0p = v + (r * 2) * 8;
                const uint8_t* v1p = v + (r * 2 + 1) * 8;
                for (unsigned c = 0; c < chromaW; ++c) {
                    dstUV[2 * c]     = uint8_t((unsigned(u0p[c]) + u1p[c] + 1u) >> 1);
                    dstUV[2 * c + 1] = uint8_t((unsigned(v0p[c]) + v1p[c] + 1u) >> 1);
                }
            }
        }

        if (proxy.enabled && proxy.rowCountPy[mcuRow]) {
            uint8_t lumaMcu[16 * 8];
            for (int row = 0; row < 8; ++row) {
                std::memcpy(lumaMcu + row * 16,     y0 + row * 8, 8);
                std::memcpy(lumaMcu + row * 16 + 8, y1 + row * 8, 8);
            }
            sampleProxyForMcu(proxy, mcuCol, mcuRow, 16, 8, lumaMcu, 16);
        }
    }

    static __forceinline void storeMcu420(
        const FastMjpegTarget& target,
        const ProxyLookup& proxy,
        unsigned mcuCol,
        unsigned mcuRow,
        const uint8_t y00[64],
        const uint8_t y01[64],
        const uint8_t y10[64],
        const uint8_t y11[64],
        const uint8_t u[64],
        const uint8_t v[64])
    {
        const unsigned x = mcuCol * 16;
        const unsigned y = mcuRow * 16;
        const bool full = (x + 16 <= target.width) && (y + 16 <= target.height);

        if (full) {
            uint8_t* dstY = target.yPlane + ptrdiff_t(y) * target.yStride + x;
            for (int row = 0; row < 8; ++row) {
                const __m128i lo = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y00 + row * 8));
                const __m128i hi = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y01 + row * 8));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dstY), _mm_unpacklo_epi64(lo, hi));
                dstY += target.yStride;
            }
            for (int row = 0; row < 8; ++row) {
                const __m128i lo = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y10 + row * 8));
                const __m128i hi = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y11 + row * 8));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dstY), _mm_unpacklo_epi64(lo, hi));
                dstY += target.yStride;
            }
            uint8_t* dstUV = target.uvPlane + ptrdiff_t(y / 2) * target.uvStride + x;
            for (int r = 0; r < 8; ++r) {
                const __m128i ur = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u + r * 8));
                const __m128i vr = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v + r * 8));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dstUV), _mm_unpacklo_epi8(ur, vr));
                dstUV += target.uvStride;
            }
        } else {
            const unsigned validW = std::min(16u, target.width - x);
            const unsigned validH = std::min(16u, target.height - y);
            uint8_t rowBuf[16];
            for (unsigned row = 0; row < validH; ++row) {
                const uint8_t* left = (row < 8 ? y00 : y10) + (row & 7u) * 8;
                const uint8_t* right = (row < 8 ? y01 : y11) + (row & 7u) * 8;
                std::memcpy(rowBuf, left, 8);
                std::memcpy(rowBuf + 8, right, 8);
                std::memcpy(target.yPlane + ptrdiff_t(y + row) * target.yStride + x, rowBuf, validW);
            }
            const unsigned chromaW = validW / 2;
            const unsigned chromaH = validH / 2;
            for (unsigned r = 0; r < chromaH; ++r) {
                uint8_t* dstUV = target.uvPlane + ptrdiff_t(y / 2 + r) * target.uvStride + x;
                const uint8_t* up = u + r * 8;
                const uint8_t* vp = v + r * 8;
                for (unsigned c = 0; c < chromaW; ++c) {
                    dstUV[2 * c] = up[c];
                    dstUV[2 * c + 1] = vp[c];
                }
            }
        }

        if (proxy.enabled && proxy.rowCountPy[mcuRow]) {
            uint8_t lumaMcu[16 * 16];
            for (int row = 0; row < 8; ++row) {
                std::memcpy(lumaMcu + row * 16,           y00 + row * 8, 8);
                std::memcpy(lumaMcu + row * 16 + 8,       y01 + row * 8, 8);
                std::memcpy(lumaMcu + (row + 8) * 16,     y10 + row * 8, 8);
                std::memcpy(lumaMcu + (row + 8) * 16 + 8, y11 + row * 8, 8);
            }
            sampleProxyForMcu(proxy, mcuCol, mcuRow, 16, 16, lumaMcu, 16);
        }
    }

    static __forceinline void storeMcu444(
        const FastMjpegTarget& target,
        const ProxyLookup& proxy,
        unsigned mcuCol,
        unsigned mcuRow,
        const uint8_t y0[64],
        const uint8_t u[64],
        const uint8_t v[64])
    {
        const unsigned x = mcuCol * 8;
        const unsigned y = mcuRow * 8;
        const unsigned validW = std::min(8u, target.width - x);
        const unsigned validH = std::min(8u, target.height - y);
        for (unsigned row = 0; row < validH; ++row) {
            std::memcpy(target.yPlane + ptrdiff_t(y + row) * target.yStride + x, y0 + row * 8, validW);
        }
        const unsigned chromaW = validW / 2;
        const unsigned chromaH = validH / 2;
        for (unsigned r = 0; r < chromaH; ++r) {
            uint8_t* dstUV = target.uvPlane + ptrdiff_t(y / 2 + r) * target.uvStride + x;
            const uint8_t* u0p = u + (r * 2) * 8;
            const uint8_t* u1p = u + (r * 2 + 1) * 8;
            const uint8_t* v0p = v + (r * 2) * 8;
            const uint8_t* v1p = v + (r * 2 + 1) * 8;
            for (unsigned c = 0; c < chromaW; ++c) {
                dstUV[2 * c]     = uint8_t((unsigned(u0p[2*c]) + u0p[2*c+1] + u1p[2*c] + u1p[2*c+1] + 2u) >> 2);
                dstUV[2 * c + 1] = uint8_t((unsigned(v0p[2*c]) + v0p[2*c+1] + v1p[2*c] + v1p[2*c+1] + 2u) >> 2);
            }
        }
        if (proxy.enabled && proxy.rowCountPy[mcuRow]) {
            sampleProxyForMcu(proxy, mcuCol, mcuRow, 8, 8, y0, 8);
        }
    }

    bool decodeIntervalRange(
        const uint8_t* data,
        const FrameHeader& hdr,
        const FastMjpegTarget& target,
        unsigned intervalBegin,
        unsigned intervalEnd,
        unsigned totalIntervals,
        unsigned activeChunks) const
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

        alignas(16) uint8_t b0[64], b1[64], b2[64], b3[64], bu[64], bv[64];

        unsigned chunkHintStart = 0;
        unsigned chunkHintEnd = 0;
        const unsigned lastInterval = totalIntervals - 1u;

        for (unsigned iv = intervalBegin; iv < intervalEnd; ++iv) {
            uint32_t startOff = uint32_t(hdr.scanStart);
            if (iv > 0) {
                const auto& prevM = markerAt(iv - 1u, activeChunks, chunkHintStart);
                if (prevM.rstMod != ((iv - 1u) & 7u)) return false;
                startOff = prevM.nextStart;
            }
            uint32_t endOff = frameEoiPos;
            if (iv < lastInterval) {
                const auto& curM = markerAt(iv, activeChunks, chunkHintEnd);
                if (curM.rstMod != (iv & 7u)) return false;
                endOff = curM.markerPos;
            }
            if (endOff < startOff) return false;

            BitReader br(data + startOff, data + endOff);
            int predY = 0, predU = 0, predV = 0;
            const unsigned mcuStart = iv * hdr.dri;
            const unsigned mcuStop = std::min(hdr.totalMcus, mcuStart + hdr.dri);

            unsigned mcuRow = mcuStart / hdr.mcuCols;
            unsigned mcuCol = mcuStart - mcuRow * hdr.mcuCols;

            if (hdr.subsampling == 422) {
                for (unsigned mcu = mcuStart; mcu < mcuStop; ++mcu) {
                    if (!decodeBlock8x8(br, dcY, acY, qY, predY, b0) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b1) ||
                        !decodeBlock8x8(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    storeMcu422(target, proxyLookup, mcuCol, mcuRow, b0, b1, bu, bv);
                    if (++mcuCol == hdr.mcuCols) { mcuCol = 0; ++mcuRow; }
                }
            } else if (hdr.subsampling == 420) {
                for (unsigned mcu = mcuStart; mcu < mcuStop; ++mcu) {
                    if (!decodeBlock8x8(br, dcY, acY, qY, predY, b0) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b1) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b2) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b3) ||
                        !decodeBlock8x8(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    storeMcu420(target, proxyLookup, mcuCol, mcuRow, b0, b1, b2, b3, bu, bv);
                    if (++mcuCol == hdr.mcuCols) { mcuCol = 0; ++mcuRow; }
                }
            } else {
                for (unsigned mcu = mcuStart; mcu < mcuStop; ++mcu) {
                    if (!decodeBlock8x8(br, dcY, acY, qY, predY, b0) ||
                        !decodeBlock8x8(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    storeMcu444(target, proxyLookup, mcuCol, mcuRow, b0, bu, bv);
                    if (++mcuCol == hdr.mcuCols) { mcuCol = 0; ++mcuRow; }
                }
            }
        }
        return true;
    }

    bool decodeWorkerSlice(unsigned workerIndex) const
    {
        const unsigned total = job.totalIntervals;
        const unsigned workersN = job.activeWorkers;
        const FrameHeader& hdr = *job.hdr;

        unsigned begin = 0, end = 0;
        if (hdr.dri > 0 && (hdr.mcuCols % hdr.dri) == 0) {
            const unsigned intervalsPerRow = hdr.mcuCols / hdr.dri;
            const unsigned rowBegin = (hdr.mcuRows * workerIndex) / workersN;
            const unsigned rowEnd = (hdr.mcuRows * (workerIndex + 1)) / workersN;
            begin = rowBegin * intervalsPerRow;
            end = std::min(total, rowEnd * intervalsPerRow);
        } else {
            begin = (total * workerIndex) / workersN;
            end = (total * (workerIndex + 1)) / workersN;
        }
        if (begin >= end) return true;
        return decodeIntervalRange(job.data, hdr, *job.target, begin, end, total, workersN);
    }

    bool decodeSerialNoDri(const uint8_t* data, size_t bytes, const FrameHeader& hdr, const FastMjpegTarget& target) const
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

        BitReader br(data + hdr.scanStart, data + bytes);
        int predY = 0, predU = 0, predV = 0;
        alignas(16) uint8_t b0[64], b1[64], b2[64], b3[64], bu[64], bv[64];

        for (unsigned mcuRow = 0; mcuRow < hdr.mcuRows; ++mcuRow) {
            for (unsigned mcuCol = 0; mcuCol < hdr.mcuCols; ++mcuCol) {
                if (hdr.subsampling == 422) {
                    if (!decodeBlock8x8(br, dcY, acY, qY, predY, b0) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b1) ||
                        !decodeBlock8x8(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    storeMcu422(target, proxyLookup, mcuCol, mcuRow, b0, b1, bu, bv);
                } else if (hdr.subsampling == 420) {
                    if (!decodeBlock8x8(br, dcY, acY, qY, predY, b0) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b1) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b2) ||
                        !decodeBlock8x8(br, dcY, acY, qY, predY, b3) ||
                        !decodeBlock8x8(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    storeMcu420(target, proxyLookup, mcuCol, mcuRow, b0, b1, b2, b3, bu, bv);
                } else {
                    if (!decodeBlock8x8(br, dcY, acY, qY, predY, b0) ||
                        !decodeBlock8x8(br, dcU, acU, qU, predU, bu) ||
                        !decodeBlock8x8(br, dcV, acV, qV, predV, bv)) {
                        return false;
                    }
                    storeMcu444(target, proxyLookup, mcuCol, mcuRow, b0, bu, bv);
                }
            }
        }
        return true;
    }

    bool decode(const uint8_t* data, size_t bytes, const FastMjpegTarget& target, FastMjpegFrameInfo* infoOut)
    {
        if (!target.yPlane || !target.uvPlane || target.yStride < int(target.width) || target.uvStride < int(target.width)) {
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

            job.data = data;
            job.bytes = bytes;
            job.hdr = &hdr;
            job.target = &target;
            job.totalIntervals = totalIntervals;
            job.activeWorkers = usedWorkers;
            job.failed.store(false, std::memory_order_relaxed);

            if (usedWorkers > 1) {
                job.scanValid = false;
                scanDone.store(0, std::memory_order_release);
                pendingWorkers.store(workerCount - 1, std::memory_order_release);
                const uint32_t nextEpoch = epoch.load(std::memory_order_relaxed) + 1u;
                epoch.store(nextEpoch, std::memory_order_release);
                epoch.notify_all();

                runScanChunk(0);
                while (scanDone.load(std::memory_order_acquire) < usedWorkers - 1u) {
                    _mm_pause();
                }
                job.scanValid = finalizeScanPrefix(bytes, usedWorkers, totalIntervals);
                scanReadyEpoch.store(nextEpoch, std::memory_order_release);

                if (job.scanValid && !decodeWorkerSlice(0)) {
                    job.failed.store(true, std::memory_order_relaxed);
                }

                for (int spin = 0; spin < 2000; ++spin) {
                    if (pendingWorkers.load(std::memory_order_acquire) == 0) break;
                    _mm_pause();
                }
                uint32_t rem = pendingWorkers.load(std::memory_order_acquire);
                while (rem != 0) {
                    pendingWorkers.wait(rem, std::memory_order_acquire);
                    rem = pendingWorkers.load(std::memory_order_acquire);
                }
                ok = job.scanValid && !job.failed.load(std::memory_order_relaxed);
            } else {
                scanMarkerChunk(data, bytes, hdr.scanStart, hdr.scanStart, bytes, scanChunks[0]);
                if (!finalizeScanPrefix(bytes, 1, totalIntervals)) {
                    return false;
                }
                ok = decodeIntervalRange(data, hdr, target, 0, totalIntervals, totalIntervals, 1);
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
