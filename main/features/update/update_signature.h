#pragma once

// Where the signature sits in the header of an update file (update_manager.hpp), and which bytes it
// signs. tools/deploy.py (signed_header) writes it; both sides are checked against the same example
// by tools/audio_engine_parity/web-guard-native.test.mjs. Nothing here needs the device.
//
// The byte rule:
//   unsigned header   H = <JSON object, any text that ends with "}">
//   signature         S = ECDSA P-256 over SHA-256(H), as r | s: 64 bytes
//   header in a file      H without its last byte, then ,"sig":"<S as 128 hex digits>"}
//
// So a signed header is still one JSON object with "sig" as its last member, which firmware from
// before the signature reads like any other header. To verify, take the 138 bytes of the member
// off the end and put the "}" back: those are the bytes of H.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Feature::Update::signature {

constexpr size_t kSize = 64;
constexpr char kMember[] = ",\"sig\":\"";
constexpr size_t kMemberLength = sizeof(kMember) - 1;                // ,"sig":"
constexpr size_t kSuffixLength = kMemberLength + 2 * kSize + 2;      // the member, its value, "}

/// True if `header` (`length` bytes) carries a signature. Then the signed bytes are
/// header[0 .. signed_length) followed by one '}', and `out` holds the signature.
inline bool split(const char *header, size_t length, size_t &signed_length, uint8_t (&out)[kSize]) {
    if (header == nullptr || length < kSuffixLength + 1 || header[0] != '{') return false;
    const char *member = header + length - kSuffixLength;
    if (memcmp(member, kMember, kMemberLength) != 0 || header[length - 2] != '"' || header[length - 1] != '}') return false;
    const char *hex = member + kMemberLength;
    for (size_t i = 0; i < 2 * kSize; ++i) {
        const char c = hex[i];
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; // lower case only
        if (digit < 0) return false;
        out[i / 2] = static_cast<uint8_t>(i % 2 == 0 ? digit << 4 : out[i / 2] | digit);
    }
    signed_length = length - kSuffixLength;
    return true;
}

} // namespace Feature::Update::signature
