#include "../../src/Ac3CarrierIntegrity.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

namespace {

uint16_t computeAc3Crc(const std::vector<uint8_t>& swapped)
{
    uint16_t crc = 0;
    for (size_t i = 2; i + 2 < swapped.size(); ++i) {
        crc ^= uint16_t(swapped[i ^ 1]) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            crc = uint16_t((crc << 1) ^ ((crc & 0x8000u) ? 0x8005u : 0u));
        }
    }
    return crc;
}

std::vector<uint8_t> makeValidAc3(size_t evenBytes, uint8_t seed)
{
    std::vector<uint8_t> buf(evenBytes, 0);
    buf[0] = 0x77; // byte-swapped 0x0b77 syncword
    buf[1] = 0x0b;
    for (size_t i = 2; i + 2 < evenBytes; ++i) {
        buf[i] = uint8_t(seed + i * 37u);
    }
    const uint16_t crc = computeAc3Crc(buf);
    // Final 16-bit word in swapped IEC 61937 byte order: low byte first, high byte second.
    buf[evenBytes - 2] = uint8_t(crc & 0xFFu);
    buf[evenBytes - 1] = uint8_t(crc >> 8);
    return buf;
}

} // namespace

int main()
{
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };

    // Valid frames across minimum, standard, and maximum uint16_t-bit sizes.
    for (size_t sz : { size_t(8), size_t(128), size_t(1536), size_t(3840), size_t(8190) }) {
        const auto frame = makeValidAc3(sz, uint8_t(sz & 0xFFu));
        const uint16_t bits = uint16_t(sz * 8u);
        check(veyra::validAc3CarrierPayload(bits, frame), "valid AC-3 frame accepted");

        // Flip every byte's LSB in turn (first 16 bytes + tail) -> must fail.
        bool flipRejected = true;
        for (size_t i = 0; i < sz; ++i) {
            if (i >= 16 && i + 4 < sz) continue;
            auto bad = frame;
            bad[i] ^= 0x01u;
            if (veyra::validAc3CarrierPayload(bits, bad)) {
                flipRejected = false;
                break;
            }
        }
        check(flipRejected, "single-bit flip rejected");
    }

    // Wrong / unswapped syncword.
    {
        auto f = makeValidAc3(16, 1);
        f[0] = 0x0b;
        f[1] = 0x77;
        check(!veyra::validAc3CarrierPayload(128, f), "unswapped syncword rejected");
    }

    // Empty and short payloads (< 8 bytes).
    {
        std::array<uint8_t, 6> shortBuf{ 0x77, 0x0b, 0, 0, 0, 0 };
        check(!veyra::validAc3CarrierPayload(0, {}), "empty payload rejected");
        check(!veyra::validAc3CarrierPayload(48, shortBuf), "6-byte payload rejected");
        check(!veyra::validAc3CarrierPayload(64, shortBuf), "short payload with 64 bits rejected");
    }

    // Regression: odd-length payloads previously read 1 byte past the end via payload[i ^ 1].
    for (size_t odd : { size_t(9), size_t(11), size_t(127), size_t(8191) }) {
        std::vector<uint8_t> oddBuf(odd, 0);
        oddBuf[0] = 0x77;
        oddBuf[1] = 0x0b;
        check(!veyra::validAc3CarrierPayload(uint16_t(odd * 8u), oddBuf), "odd-length payload rejected without OOB");
    }

    // Non-multiple-of-16 bit counts and mismatched lengths.
    {
        const auto f = makeValidAc3(16, 7);
        check(!veyra::validAc3CarrierPayload(127, f), "non-byte-aligned bits rejected");
        check(!veyra::validAc3CarrierPayload(120, f), "odd-byte bits rejected");
        check(!veyra::validAc3CarrierPayload(112, f), "smaller bits mismatch rejected");
        check(!veyra::validAc3CarrierPayload(144, f), "larger bits mismatch rejected");
        check(!veyra::validAc3CarrierPayload(0, f), "zero bits mismatch rejected");
        check(!veyra::validAc3CarrierPayload(std::numeric_limits<uint16_t>::max(), f), "UINT16_MAX bits rejected");
    }

    // Even frame with size > 8190 bytes (exceeds uint16_t bit counter range).
    {
        std::vector<uint8_t> big(8192, 0);
        big[0] = 0x77;
        big[1] = 0x0b;
        check(!veyra::validAc3CarrierPayload(0, big), "8192-byte frame with wrapped 0 bits rejected");
        check(!veyra::validAc3CarrierPayload(65520, big), "8192-byte frame with 65520 bits rejected");
    }

    return failures ? 1 : 0;
}
