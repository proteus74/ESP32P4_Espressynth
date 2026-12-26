#pragma once

// The public key that update files are checked against (update_manager.hpp): ECDSA P-256, as the
// uncompressed point 04 | X | Y. Written by `python tools/update_key.py`; the private key belongs to
// whoever publishes the firmware and is never part of the repository.
//
// Without a key (kHasPublicKey = false) no update file counts as signed: the device then installs
// an update only for a user who is logged in with the device password.

#include <cstddef>
#include <cstdint>

namespace Feature::Update {

// The block between the two markers is replaced by tools/update_key.py and read by tools/deploy.py.
// UPDATE-KEY-BEGIN
inline constexpr bool kHasPublicKey = false;
inline constexpr uint8_t kPublicKey[65] = {};
// UPDATE-KEY-END

} // namespace Feature::Update
