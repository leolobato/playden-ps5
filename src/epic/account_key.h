// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The number that names an Epic account's files (library-epic-<key>.cache, updates-epic-<key>.v2) and goes in
// stores::AccountEvent::account_key. It is a hash of the 32-hex Epic account ID, so a file name in a log bundle or an
// FTP listing never exposes the account ID.

#include "epic/auth.h"
#include "platform/secret.h"
#include "runtime/artifact_hash.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace playden::epic {

// First 8 bytes, big-endian, of SHA-256("playden-epic-account\n" + account_id). A hash of 0 becomes 1, so 0 always
// means "no account" (or an invalid account_id).
inline std::uint64_t AccountKey(std::string_view account_id) {
  if (!ValidAccountId(account_id)) return 0;
  static constexpr std::string_view kPrefix = "playden-epic-account\n";
  std::string input;
  input.reserve(kPrefix.size() + account_id.size());
  input += kPrefix;
  input += account_id;
  auto digest = runtime::HashArtifactBytes(input);
  platform::ZeroizeSecret(input);
  if (!digest || digest->size() < 16) return 0;
  std::uint64_t key = 0;
  for (std::size_t i = 0; i < 16; ++i) {
    const char c = (*digest)[i];
    const int nibble = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    if (nibble < 0) return 0;
    key = (key << 4) | static_cast<std::uint64_t>(nibble);
  }
  return key == 0 ? 1 : key;
}

}  // namespace playden::epic
