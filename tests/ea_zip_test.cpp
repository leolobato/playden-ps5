// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/zip.h"

#include <miniz.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace playden::ea;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

void Put16(std::string& out, std::uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFF));
  out.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void Put32(std::string& out, std::uint32_t v) {
  Put16(out, v & 0xFFFF);
  Put16(out, v >> 16);
}
void Put64(std::string& out, std::uint64_t v) {
  Put32(out, static_cast<std::uint32_t>(v));
  Put32(out, static_cast<std::uint32_t>(v >> 32));
}

std::string RawDeflate(const std::string& data) {
  std::size_t out_len = 0;
  void* out = tdefl_compress_mem_to_heap(data.data(), data.size(), &out_len, TDEFL_DEFAULT_MAX_PROBES);
  CHECK(out != nullptr);
  std::string result(static_cast<const char*>(out), out_len);
  mz_free(out);
  return result;
}

struct Item {
  std::string path;
  std::string data;
  bool deflate = false;
};

struct Options {
  bool zip64 = false;
  std::string comment;
  std::string prefix;  // bytes before the first local header (a self-extractor's stub)
  bool utf8_flag = true;  // general purpose bit 11: names are UTF-8
};

// A ZIP the way EA's builds lay one out: local headers and data, the central directory, then the end records.
std::string MakeZip(const std::vector<Item>& items, const Options& options = {}) {
  std::string zip = options.prefix;
  std::string central;
  for (const auto& item : items) {
    const std::string stored = item.deflate ? RawDeflate(item.data) : item.data;
    const auto crc = static_cast<std::uint32_t>(mz_crc32(MZ_CRC32_INIT,
        reinterpret_cast<const unsigned char*>(item.data.data()), item.data.size()));
    const std::uint64_t offset = zip.size();
    const std::uint16_t method = item.deflate ? 8 : 0;
    Put32(zip, 0x04034b50);
    Put16(zip, 20);
    Put16(zip, 0);
    Put16(zip, method);
    Put32(zip, 0);
    Put32(zip, crc);
    Put32(zip, static_cast<std::uint32_t>(stored.size()));
    Put32(zip, static_cast<std::uint32_t>(item.data.size()));
    Put16(zip, static_cast<std::uint32_t>(item.path.size()));
    Put16(zip, 4);  // an extra field the reader skips
    zip += item.path;
    Put16(zip, 0xCAFE);
    Put16(zip, 0);
    zip += stored;

    Put32(central, 0x02014b50);
    Put16(central, 45);
    Put16(central, 45);
    Put16(central, options.utf8_flag ? 0x0800 : 0);
    Put16(central, method);
    Put32(central, 0);
    Put32(central, crc);
    Put32(central, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(stored.size()));
    Put32(central, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(item.data.size()));
    Put16(central, static_cast<std::uint32_t>(item.path.size()));
    Put16(central, options.zip64 ? 28 : 0);
    Put16(central, 0);
    Put16(central, 0);
    Put16(central, 0);
    Put32(central, 0);
    Put32(central, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(offset));
    central += item.path;
    if (options.zip64) {
      Put16(central, 0x0001);
      Put16(central, 24);
      Put64(central, item.data.size());
      Put64(central, stored.size());
      Put64(central, offset);
    }
  }
  const std::uint64_t directory_offset = zip.size();
  zip += central;
  if (options.zip64) {
    const std::uint64_t record = zip.size();
    Put32(zip, 0x06064b50);
    Put64(zip, 44);
    Put16(zip, 45);
    Put16(zip, 45);
    Put32(zip, 0);
    Put32(zip, 0);
    Put64(zip, items.size());
    Put64(zip, items.size());
    Put64(zip, central.size());
    Put64(zip, directory_offset);
    Put32(zip, 0x07064b50);
    Put32(zip, 0);
    Put64(zip, record);
    Put32(zip, 1);
  }
  Put32(zip, 0x06054b50);
  Put16(zip, 0);
  Put16(zip, 0);
  Put16(zip, options.zip64 ? 0xFFFF : static_cast<std::uint32_t>(items.size()));
  Put16(zip, options.zip64 ? 0xFFFF : static_cast<std::uint32_t>(items.size()));
  Put32(zip, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(central.size()));
  Put32(zip, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(directory_offset));
  Put16(zip, static_cast<std::uint32_t>(options.comment.size()));
  zip += options.comment;
  return zip;
}

std::string Tail(const std::string& zip) {
  return zip.size() <= kZipTailBytes ? zip : zip.substr(zip.size() - kZipTailBytes);
}

// Reads every entry the way the downloader will: locate, parse, then each local header and its data.
std::vector<std::pair<std::string, std::string>> ReadAll(const std::string& zip, std::size_t piece) {
  ZipDirectoryLocation location;
  std::string reason;
  CHECK(LocateZipDirectory(Tail(zip), zip.size(), &location, &reason));
  std::vector<ZipEntry> entries;
  CHECK(ParseZipDirectory(std::string_view(zip).substr(location.offset, location.size), location, &entries, &reason));
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& entry : entries) {
    std::uint64_t data = 0;
    CHECK(ZipEntryDataOffset(std::string_view(zip).substr(entry.local_header_offset, kZipLocalHeaderBytes), entry,
                             location.offset, &data, &reason));
    ZipEntryReader reader(entry);
    std::string content;
    const auto sink = [&](const std::uint8_t* bytes, std::size_t size) {
      content.append(reinterpret_cast<const char*>(bytes), size);
      return true;
    };
    for (std::uint64_t at = 0; at < entry.compressed_size; at += piece) {
      const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(piece, entry.compressed_size - at));
      CHECK(reader.Feed(reinterpret_cast<const std::uint8_t*>(zip.data() + data + at), size, sink) ==
            ZipEntryReader::Status::kOk);
    }
    CHECK(reader.Finish() == ZipEntryReader::Status::kOk);
    out.emplace_back(entry.path, content);
  }
  return out;
}

std::string Big(std::size_t size) {
  std::string data;
  data.reserve(size);
  std::uint32_t x = 12345;
  for (std::size_t i = 0; i < size; ++i) {
    x = x * 1103515245u + 12345u;
    data.push_back(static_cast<char>((i % 7 == 0) ? (x >> 24) : 'a' + (i % 13)));
  }
  return data;
}

const std::vector<Item>& SampleItems() {
  static const std::vector<Item> items = {
      {"__Installer/installerdata.xml", "<DiPManifest version=\"4.0\"><contentID>1039093</contentID></DiPManifest>",
       true},
      {"Core/", "", false},
      {"Core/Activation64.dll", std::string("MZ\0\0stored", 10), false},
      {"r2/paks/Win64/big.rpak", Big(300 * 1024), true},
  };
  return items;
}

void TestReadsStoredAndDeflated() {
  for (const bool zip64 : {false, true}) {
    Options options;
    options.zip64 = zip64;
    const auto zip = MakeZip(SampleItems(), options);
    for (const std::size_t piece : {std::size_t{1}, std::size_t{777}, std::size_t{1} << 20}) {
      if (piece == 1 && !zip64) continue;  // one size of one byte is enough
      const auto read = ReadAll(zip, piece);
      CHECK(read.size() == SampleItems().size());
      for (std::size_t i = 0; i < read.size(); ++i) {
        CHECK(read[i].first == SampleItems()[i].path);
        CHECK(read[i].second == SampleItems()[i].data);
      }
    }
  }
}

void TestLocatesWithCommentAndPrefix() {
  Options options;
  options.comment = std::string(1000, 'c');
  options.comment.replace(10, 4, "PK\x05\x06");  // an end signature inside the comment is not the record
  options.prefix = std::string(5000, 'x');
  const auto zip = MakeZip(SampleItems(), options);
  ZipDirectoryLocation location;
  std::string reason;
  CHECK(LocateZipDirectory(Tail(zip), zip.size(), &location, &reason));
  CHECK(location.entries == SampleItems().size());
  CHECK(!location.zip64);
  CHECK(ReadAll(zip, 4096).size() == SampleItems().size());
  // A tail that doesn't reach the end record's start fails.
  CHECK(!LocateZipDirectory(zip.substr(zip.size() - 30), zip.size(), &location, &reason));
}

void TestRefusesBadDirectories() {
  std::string reason;
  ZipDirectoryLocation location;
  CHECK(!LocateZipDirectory("not a zip file at all, no records", 34, &location, &reason));

  // Paths that would leave the install folder, or that Windows would see as one file.
  for (const char* bad : {"../evil.dll", "/abs.dll", "a/../b", "C:/x", "a\\b", "a//b", "./a"}) {
    const auto zip = MakeZip({{bad, "x", false}});
    CHECK(LocateZipDirectory(Tail(zip), zip.size(), &location, &reason));
    std::vector<ZipEntry> entries;
    CHECK(!ParseZipDirectory(std::string_view(zip).substr(location.offset, location.size), location, &entries,
                             &reason));
  }
  {
    const auto zip = MakeZip({{"Game/A.dll", "1", false}, {"game/a.DLL", "2", false}});
    CHECK(LocateZipDirectory(Tail(zip), zip.size(), &location, &reason));
    std::vector<ZipEntry> entries;
    CHECK(!ParseZipDirectory(std::string_view(zip).substr(location.offset, location.size), location, &entries,
                             &reason));
    CHECK(reason == "zip entry path listed twice");
  }
  CHECK(ZipPathAllowed("__Installer/installerdata.xml"));
  CHECK(ZipPathAllowed("Core/"));
  CHECK(ZipPathAllowed("Support/EA Help/Servicio t\xC3\xA9" "cnico.rtf"));
  CHECK(ZipPathAllowed("cone/x") && !ZipPathAllowed("con.d/x") && ZipPathAllowed("com10.txt") && ZipPathAllowed(".hidden"));
  CHECK(!ZipPathAllowed(""));
  for (const char* bad : {"a/CON", "a/nul.txt", "Lpt3.log", "com1", "a./b", "a /b", "a/b.", "a?b", "a*b", "a\"b",
                          "a<b", "a|b", "bad\xC3", "bad\x82name"})
    CHECK(!ZipPathAllowed(bad));
  {
    // Without the UTF-8 flag, a name that isn't UTF-8 is code page 437; a UTF-8 one stays as it is.
    Options cp437;
    cp437.utf8_flag = false;
    const auto zip = MakeZip({{"Help/Asistencia T\x82" "cnica.rtf", "1", false},
                              {"Help/Servicio t\xC3\xA9" "cnico.rtf", "2", false}}, cp437);
    CHECK(LocateZipDirectory(Tail(zip), zip.size(), &location, &reason));
    std::vector<ZipEntry> entries;
    CHECK(ParseZipDirectory(std::string_view(zip).substr(location.offset, location.size), location, &entries,
                            &reason));
    CHECK(entries[0].path == "Help/Asistencia T\xC3\xA9" "cnica.rtf");
    CHECK(entries[1].path == "Help/Servicio t\xC3\xA9" "cnico.rtf");
    // With the flag, a name that isn't UTF-8 is refused.
    const auto flagged = MakeZip({{"Help/T\x82" "cnica.rtf", "1", false}});
    CHECK(LocateZipDirectory(Tail(flagged), flagged.size(), &location, &reason));
    CHECK(!ParseZipDirectory(std::string_view(flagged).substr(location.offset, location.size), location, &entries,
                             &reason));
  }
}

void TestReaderCatchesDamage() {
  const auto& item = SampleItems()[3];
  auto zip = MakeZip({item});
  ZipDirectoryLocation location;
  std::string reason;
  CHECK(LocateZipDirectory(Tail(zip), zip.size(), &location, &reason));
  std::vector<ZipEntry> entries;
  CHECK(ParseZipDirectory(std::string_view(zip).substr(location.offset, location.size), location, &entries, &reason));
  std::uint64_t data = 0;
  CHECK(ZipEntryDataOffset(std::string_view(zip).substr(0, kZipLocalHeaderBytes), entries[0], location.offset, &data,
                           &reason));
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(zip.data() + data);
  {
    // A wrong CRC in the directory.
    auto entry = entries[0];
    entry.crc32 ^= 1;
    ZipEntryReader reader(entry);
    CHECK(reader.Feed(bytes, static_cast<std::size_t>(entry.compressed_size), {}) == ZipEntryReader::Status::kOk);
    CHECK(reader.Finish() == ZipEntryReader::Status::kCrcMismatch);
  }
  {
    // A size smaller than what inflates.
    auto entry = entries[0];
    entry.size -= 1;
    ZipEntryReader reader(entry);
    CHECK(reader.Feed(bytes, static_cast<std::size_t>(entry.compressed_size), {}) ==
          ZipEntryReader::Status::kTooLarge);
  }
  {
    // Data cut short.
    ZipEntryReader reader(entries[0]);
    CHECK(reader.Feed(bytes, static_cast<std::size_t>(entries[0].compressed_size / 2), {}) ==
          ZipEntryReader::Status::kOk);
    CHECK(reader.Finish() == ZipEntryReader::Status::kTruncated);
  }
  {
    // More data than the entry holds.
    ZipEntryReader reader(entries[0]);
    CHECK(reader.Feed(bytes, static_cast<std::size_t>(entries[0].compressed_size + 1), {}) ==
          ZipEntryReader::Status::kTrailing);
  }
  {
    // A local header that isn't one.
    CHECK(!ZipEntryDataOffset(std::string(kZipLocalHeaderBytes, 'z'), entries[0], location.offset, &data, &reason));
  }
}

}  // namespace

// Reads one entry of `zip` from its start, stopping at `cut` compressed bytes; carries on in a new reader from the
// resume point (through its encoded bytes), and returns what both wrote.
std::string ReadAcrossStop(const std::string& zip, const ZipEntry& entry, std::uint64_t data, std::uint64_t cut,
                           std::size_t piece) {
  std::string written;
  const auto sink = [&](const std::uint8_t* bytes, std::size_t size) {
    written.append(reinterpret_cast<const char*>(bytes), size);
    return true;
  };
  const auto* base = reinterpret_cast<const std::uint8_t*>(zip.data() + data);
  std::string encoded;
  {
    ZipEntryReader first(entry);
    for (std::uint64_t at = 0; at < cut;) {
      const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(piece, cut - at));
      CHECK(first.Feed(base + at, size, sink) == ZipEntryReader::Status::kOk);
      at += size;
    }
    ZipResumePoint point;
    CHECK(first.Save(&point));
    CHECK(point.in == cut && point.out == written.size());
    encoded = EncodeZipResumePoint(entry, point);
  }
  ZipResumePoint point;
  CHECK(DecodeZipResumePoint(encoded, entry, &point));
  ZipEntryReader second(entry);
  CHECK(second.Restore(point));
  CHECK(second.Feed(base + cut, static_cast<std::size_t>(entry.compressed_size - cut), sink) ==
        ZipEntryReader::Status::kOk);
  CHECK(second.Finish() == ZipEntryReader::Status::kOk);
  return written;
}

void TestResumesInsideAnEntry() {
  // Several deflate blocks, matches reaching back across the stop, the window wrapping many times.
  std::string text;
  std::uint32_t seed = 7;
  while (text.size() < 700 * 1024) {
    seed = seed * 1103515245u + 12345u;
    text += (seed >> 16) % 3 == 0 ? std::string(1 + (seed >> 8) % 200, static_cast<char>('a' + (seed >> 4) % 26))
                                  : std::to_string(seed);
  }
  const std::vector<Item> items = {{"a/deflated.bin", text, true}, {"b/stored.bin", text.substr(0, 90000), false}};
  const auto zip = MakeZip(items, Options{true});
  ZipDirectoryLocation location;
  std::string reason;
  CHECK(LocateZipDirectory(Tail(zip), zip.size(), &location, &reason));
  std::vector<ZipEntry> entries;
  CHECK(ParseZipDirectory(std::string_view(zip).substr(location.offset, location.size), location, &entries, &reason));
  for (std::size_t index = 0; index < entries.size(); ++index) {
    const auto& entry = entries[index];
    std::uint64_t data = 0;
    CHECK(ZipEntryDataOffset(std::string_view(zip).substr(entry.local_header_offset, kZipLocalHeaderBytes), entry,
                             location.offset, &data, &reason));
    // Every byte position in the first 300, then every 997th: the decoder stops mid-header, mid-block, mid-match.
    for (std::uint64_t cut = 1; cut < entry.compressed_size; cut += cut < 300 ? 1 : 997)
      CHECK(ReadAcrossStop(zip, entry, data, cut, cut % 2 ? 4096 : 1) == items[index].data);
  }

  const auto& entry = entries[0];
  std::uint64_t data = 0;
  CHECK(ZipEntryDataOffset(std::string_view(zip).substr(0, kZipLocalHeaderBytes), entry, location.offset, &data,
                           &reason));
  ZipEntryReader reader(entry);
  ZipResumePoint point;
  CHECK(!reader.Save(&point));  // nothing read yet
  CHECK(reader.Feed(reinterpret_cast<const std::uint8_t*>(zip.data() + data), 5000, {}) ==
        ZipEntryReader::Status::kOk);
  CHECK(reader.Save(&point));
  const auto encoded = EncodeZipResumePoint(entry, point);
  ZipResumePoint decoded;
  // Another entry, a changed CRC, a torn file, a flipped byte: the point doesn't decode.
  CHECK(!DecodeZipResumePoint(encoded, entries[1], &decoded));
  auto other = entry;
  other.crc32 ^= 1;
  CHECK(!DecodeZipResumePoint(encoded, other, &decoded));
  CHECK(!DecodeZipResumePoint(std::string_view(encoded).substr(0, encoded.size() - 1), entry, &decoded));
  auto flipped = encoded;
  flipped[flipped.size() / 2] ^= 0x10;
  CHECK(!DecodeZipResumePoint(flipped, entry, &decoded));
  CHECK(DecodeZipResumePoint(encoded, entry, &decoded));
  // A point that doesn't fit the entry, or a reader that already read, is refused.
  {
    ZipEntryReader fresh(entry);
    auto bad = decoded;
    bad.in = entry.compressed_size;
    CHECK(!fresh.Restore(bad));
    bad = decoded;
    bad.out += 1;  // the window offset no longer matches what was written
    CHECK(!fresh.Restore(bad));
    bad = decoded;
    bad.decoder.pop_back();
    CHECK(!fresh.Restore(bad));
    CHECK(fresh.Restore(decoded));
    CHECK(!fresh.Restore(decoded));
  }
  {
    ZipEntryReader stored(entries[1]);
    auto bad = decoded;
    CHECK(!stored.Restore(bad));  // a deflate point for a stored entry
  }
  // A restored reader that gets damaged data still fails its CRC.
  {
    std::string rest(zip.data() + data + decoded.in, static_cast<std::size_t>(entry.compressed_size - decoded.in));
    auto restored = decoded;
    restored.crc32 ^= 1;
    ZipEntryReader wrong(entry);
    CHECK(wrong.Restore(restored));
    CHECK(wrong.Feed(reinterpret_cast<const std::uint8_t*>(rest.data()), rest.size(), {}) ==
          ZipEntryReader::Status::kOk);
    CHECK(wrong.Finish() == ZipEntryReader::Status::kCrcMismatch);
  }
}

int main() {
  TestReadsStoredAndDeflated();
  TestLocatesWithCommentAndPrefix();
  TestRefusesBadDirectories();
  TestReaderCatchesDamage();
  TestResumesInsideAnEntry();
  std::puts("ea_zip: ok");
  return 0;
}
