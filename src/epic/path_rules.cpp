// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/path_rules.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace playden::epic {
namespace {

bool InvalidWinChar(char c) {
  return c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|';
}

char AsciiLower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

// Folds one two-byte UTF-8 codepoint (U+0080..U+07FF) using exFAT/Windows case-folding rules, including
// U+0130/U+0131 -> 'i' and U+017F -> 's'.
void AppendFoldedTwoByteUtf8(std::uint8_t b0, std::uint8_t b1, std::string* out) {
  const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x1Fu) << 6) | static_cast<std::uint32_t>(b1 & 0x3Fu);
  if (cp == 0x0130u || cp == 0x0131u) {
    out->push_back('i');
    return;
  }
  if (cp == 0x017Fu) {
    out->push_back('s');
    return;
  }
  std::uint32_t folded = cp;
  if ((cp >= 0x00C0u && cp <= 0x00D6u) || (cp >= 0x00D8u && cp <= 0x00DEu)) {
    folded = cp + 0x20u;
  } else if (cp >= 0x0100u && cp <= 0x012Eu && (cp & 1u) == 0u) {
    folded = cp + 1u;
  } else if (cp >= 0x0132u && cp <= 0x0136u && (cp & 1u) == 0u) {
    folded = cp + 1u;
  } else if (cp >= 0x0139u && cp <= 0x0147u && (cp & 1u) == 1u) {
    folded = cp + 1u;
  } else if (cp >= 0x014Au && cp <= 0x0176u && (cp & 1u) == 0u) {
    folded = cp + 1u;
  } else if (cp == 0x0178u) {
    folded = 0x00FFu;
  } else if (cp >= 0x0179u && cp <= 0x017Du && (cp & 1u) == 1u) {
    folded = cp + 1u;
  } else if (cp >= 0x0391u && cp <= 0x03A9u && cp != 0x03A2u) {
    folded = cp + 0x20u;
  } else if (cp >= 0x0410u && cp <= 0x042Fu) {
    folded = cp + 0x20u;
  } else if (cp == 0x0401u) {
    folded = 0x0451u;
  }
  if (folded < 0x80u) {
    out->push_back(static_cast<char>(folded));
  } else {
    out->push_back(static_cast<char>(0xC0u | (folded >> 6)));
    out->push_back(static_cast<char>(0x80u | (folded & 0x3Fu)));
  }
}

}  // namespace

const char* PathRefusalName(PathRefusal refusal) {
  switch (refusal) {
    case PathRefusal::kNone: return "none";
    case PathRefusal::kEmpty: return "empty";
    case PathRefusal::kAbsolute: return "absolute";
    case PathRefusal::kDrive: return "drive";
    case PathRefusal::kDotComponent: return "dot_component";
    case PathRefusal::kEmptyComponent: return "empty_component";
    case PathRefusal::kControl: return "control";
    case PathRefusal::kTooLong: return "too_long";
    case PathRefusal::kComponentTooLong: return "component_too_long";
    case PathRefusal::kReserved: return "reserved";
    case PathRefusal::kLink: return "link";
    case PathRefusal::kClash: return "clash";
  }
  return "unknown";
}

std::string FoldCase(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    const auto b0 = static_cast<std::uint8_t>(text[i]);
    if (b0 < 0x80u) {
      out.push_back(AsciiLower(text[i]));
      ++i;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < text.size() &&
               (static_cast<std::uint8_t>(text[i + 1]) & 0xC0u) == 0x80u) {
      AppendFoldedTwoByteUtf8(b0, static_cast<std::uint8_t>(text[i + 1]), &out);
      i += 2;
    } else {
      out.push_back(text[i]);
      ++i;
    }
  }
  return out;
}

bool IsReservedName(std::string_view name) {
  static constexpr std::string_view kPrefix = ".playden";
  const std::string folded = FoldCase(name);
  return folded.size() >= kPrefix.size() &&
         std::string_view(folded.data(), kPrefix.size()) == kPrefix;
}

std::optional<std::string> NormalizePath(std::string_view raw, PathRefusal* why) {
  const auto fail = [&](PathRefusal r) -> std::optional<std::string> {
    if (why) *why = r;
    return std::nullopt;
  };
  if (why) *why = PathRefusal::kNone;

  for (const char c : raw) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20u || u == 0x7fu) return fail(PathRefusal::kControl);
  }

  if (raw.empty()) return fail(PathRefusal::kEmpty);
  if (raw.front() == '/' || raw.front() == '\\') return fail(PathRefusal::kAbsolute);

  std::string out;
  out.reserve(raw.size());
  std::size_t seg_start = 0;

  for (std::size_t i = 0; i <= raw.size(); ++i) {
    const bool sep = (i == raw.size()) || raw[i] == '/' || raw[i] == '\\';
    if (!sep) {
      if (InvalidWinChar(raw[i])) return fail(PathRefusal::kDrive);
      continue;
    }
    const std::string_view seg = raw.substr(seg_start, i - seg_start);
    seg_start = i + 1;

    if (seg.empty()) return fail(PathRefusal::kEmptyComponent);
    if (seg == "." || seg == "..") return fail(PathRefusal::kDotComponent);
    if (seg.size() > kMaxComponentBytes) return fail(PathRefusal::kComponentTooLong);
    if (seg.back() == '.' || seg.back() == ' ') return fail(PathRefusal::kDrive);
    if (IsReservedName(seg)) return fail(PathRefusal::kReserved);
    if (!out.empty()) out.push_back('/');
    out.append(seg);
  }

  if (out.size() > kMaxPathBytes) return fail(PathRefusal::kTooLong);
  return out;
}

void PathSet::Seed(std::string_view path, bool /*is_directory*/) {
  const auto norm = NormalizePath(path);
  if (!norm) return;
  for (std::size_t i = 0; i <= norm->size(); ++i) {
    if (i == norm->size() || (*norm)[i] == '/') {
      const std::string_view prefix(norm->data(), i);
      if (!prefix.empty()) {
        seeds_.emplace(FoldCase(prefix), std::string(prefix));
      }
    }
  }
}

PathSet::Added PathSet::Add(std::string_view raw, bool is_directory, bool is_symlink, std::size_t index) {
  Added res;
  if (is_symlink) {
    res.refusal = PathRefusal::kLink;
    return res;
  }
  PathRefusal why = PathRefusal::kNone;
  auto norm = NormalizePath(raw, &why);
  if (!norm) {
    res.refusal = why;
    return res;
  }
  return Merge(std::move(*norm), is_directory, index);
}

PathSet::Added PathSet::Merge(std::string path, bool is_directory, std::size_t index) {
  Added res;

  // Check every ancestor prefix: must not collide with an existing file, and adopts first/seeded folder spelling.
  std::string rebuilt;
  rebuilt.reserve(path.size());
  std::size_t seg_start = 0;
  std::vector<std::pair<std::string, std::string>> new_folders;

  for (std::size_t i = 0; i <= path.size(); ++i) {
    const bool end = (i == path.size());
    if (!end && path[i] != '/') continue;
    const std::string_view seg(path.data() + seg_start, i - seg_start);
    seg_start = i + 1;

    std::string candidate = rebuilt;
    if (!candidate.empty()) candidate.push_back('/');
    candidate.append(seg);
    const std::string folded = FoldCase(candidate);

    if (!end) {
      // Ancestor folder component.
      const auto existing_entry = entries_.find(folded);
      if (existing_entry != entries_.end() && !existing_entry->second.is_directory) {
        res.refusal = PathRefusal::kClash;
        return res;
      }
      const auto known_folder = folders_.find(folded);
      if (known_folder != folders_.end()) {
        rebuilt = known_folder->second;
      } else {
        const auto seeded = seeds_.find(folded);
        if (seeded != seeds_.end() && seeded->second.size() == candidate.size()) {
          rebuilt = seeded->second;
        } else {
          rebuilt = std::move(candidate);
        }
        new_folders.emplace_back(folded, rebuilt);
      }
    } else {
      // Leaf component.
      if (is_directory) {
        const auto existing_entry = entries_.find(folded);
        if (existing_entry != entries_.end() && !existing_entry->second.is_directory) {
          res.refusal = PathRefusal::kClash;
          return res;
        }
        const auto known_folder = folders_.find(folded);
        if (known_folder != folders_.end()) {
          rebuilt = known_folder->second;
        } else {
          const auto seeded = seeds_.find(folded);
          if (seeded != seeds_.end() && seeded->second.size() == candidate.size()) {
            rebuilt = seeded->second;
          } else {
            rebuilt = std::move(candidate);
          }
          new_folders.emplace_back(folded, rebuilt);
        }
      } else {
        // File leaf: cannot collide with any known folder or directory entry.
        if (folders_.find(folded) != folders_.end()) {
          res.refusal = PathRefusal::kClash;
          return res;
        }
        const auto existing_entry = entries_.find(folded);
        if (existing_entry != entries_.end() && existing_entry->second.is_directory) {
          res.refusal = PathRefusal::kClash;
          return res;
        }
        const auto seeded = seeds_.find(folded);
        if (seeded != seeds_.end() && seeded->second.size() == candidate.size()) {
          rebuilt = seeded->second;
        } else {
          rebuilt = std::move(candidate);
        }
      }

      for (auto& nf : new_folders) {
        folders_.emplace(std::move(nf.first), std::move(nf.second));
      }
      const auto prev = entries_.find(folded);
      if (prev != entries_.end()) {
        res.replaced = prev->second.index;
        prev->second = Entry{is_directory, index, rebuilt};
      } else {
        entries_.emplace(folded, Entry{is_directory, index, rebuilt});
      }
      res.path = std::move(rebuilt);
      return res;
    }
  }
  res.refusal = PathRefusal::kEmpty;
  return res;
}

std::optional<std::string> PathSet::ResolveFile(std::string_view raw_relative) const {
  if (!raw_relative.empty() && (raw_relative.front() == '/' || raw_relative.front() == '\\') &&
      (raw_relative.size() == 1 || (raw_relative[1] != '/' && raw_relative[1] != '\\'))) {
    raw_relative.remove_prefix(1);
  }
  const auto norm = NormalizePath(raw_relative);
  if (!norm) return std::nullopt;
  const auto found = entries_.find(FoldCase(*norm));
  if (found == entries_.end() || found->second.is_directory) return std::nullopt;
  return found->second.canonical_path;
}

std::vector<std::size_t> SelectManifestFileIndices(const Manifest& manifest,
                                                   const std::vector<std::string>* selected_tags) {
  std::vector<std::size_t> indices;
  indices.reserve(manifest.files.size());

  for (std::size_t i = 0; i < manifest.files.size(); ++i) {
    const auto& f = manifest.files[i];
    // No selection installs every file, tagged or not (as legendary does without a selective-download choice): a
    // tagged file a game needs must never be left out of a build that is then recorded as complete.
    if (f.install_tags.empty() || !selected_tags) {
      indices.push_back(i);
      continue;
    }
    for (const auto& tag : f.install_tags) {
      if (std::find(selected_tags->begin(), selected_tags->end(), tag) != selected_tags->end()) {
        indices.push_back(i);
        break;
      }
    }
  }
  return indices;
}

ManifestSelectionSize MeasureManifestSelection(const Manifest& manifest,
                                               const std::vector<std::string>* selected_tags) {
  ManifestSelectionSize out;
  std::unordered_map<std::string, std::uint64_t> chunk_sizes;
  chunk_sizes.reserve(manifest.chunks.size());
  for (const auto& c : manifest.chunks) {
    chunk_sizes.emplace(c.guid.ToUpperHex(), c.file_size);
  }

  std::unordered_set<std::string> seen_chunks;
  seen_chunks.reserve(manifest.chunks.size());
  const auto selected = SelectManifestFileIndices(manifest, selected_tags);
  for (const std::size_t idx : selected) {
    const auto& f = manifest.files[idx];
    if (!f.symlink_target.empty()) continue;
    out.install_bytes += f.file_size;
    for (const auto& part : f.chunk_parts) {
      const std::string key = part.guid.ToUpperHex();
      if (seen_chunks.insert(key).second) {
        const auto it = chunk_sizes.find(key);
        if (it != chunk_sizes.end()) out.download_bytes += it->second;
      }
    }
  }
  return out;
}

}  // namespace playden::epic
