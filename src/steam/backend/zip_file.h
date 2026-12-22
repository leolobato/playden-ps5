#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace playden::steam {

enum class UnzipFileResult { kOk, kDamaged, kStorage, kStopped };

// UnzipFirstEntry (depot_manifest.h) from a file to a file, in small blocks: for a save too large to hold in memory.
// `target` is created or replaced; after a failure it may hold a part of the entry. An entry larger than `max_bytes`
// is damaged. `tick` (optional) runs between blocks; false stops. kStorage leaves errno set. The entry's CRC is not
// checked: the caller compares the file with the hash it expects.
UnzipFileResult UnzipFirstEntryToFile(const std::string& zip, const std::string& target, std::uint64_t max_bytes,
                                      const std::function<bool()>& tick = {});

}  // namespace playden::steam
