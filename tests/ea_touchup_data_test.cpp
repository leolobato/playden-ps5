// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/touchup_data.h"

#include "ea_touchup_data_builder.h"

#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>

// Catches a huge count or size in a damaged file that is allocated for unchecked: the answer is "no key" either way.
// The test's own files take at most about 2 MiB.
void* operator new(std::size_t size) {
  constexpr std::size_t kMaxAllocation = 8 * 1024 * 1024;
  if (size > kMaxAllocation) {
    std::fprintf(stderr, "allocation of %zu bytes: a count or size was not checked\n", size);
    std::abort();
  }
  if (void* address = std::malloc(size ? size : 1)) return address;
  throw std::bad_alloc();
}
void operator delete(void* address) noexcept { std::free(address); }
void operator delete(void* address, std::size_t) noexcept { std::free(address); }

using namespace playden::ea;
using namespace playden::ea::test;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

// STUDIO = "EA Games"; VERSION = 1; DEFAULT_TITLE_NAME = "Dead Space 2", as the files seen set them, among others.
Chunk DeadSpace2(unsigned size_t_bytes = 4) {
  Chunk chunk;
  chunk.size_t_bytes = size_t_bytes;
  chunk.constants = {Str("STUDIO"), Str("EA Games"), Str("VERSION"), Num(), Str("DEFAULT_TITLE_NAME"),
                     Str("Dead Space 2"), {Constant::kNil, {}}, {Constant::kBoolean, {}}};
  chunk.code = {ABx(kLoadK, 0, 1), ABx(kSetGlobal, 0, 0), ABx(kLoadK, 0, 3), ABx(kSetGlobal, 0, 2),
                ABx(kLoadK, 1, 5), ABx(kSetGlobal, 1, 4), ABx(kReturn, 0, 1 << 9)};
  return chunk;
}

void FindsTheKey() {
  CHECK(TouchupDataKey(File(Plain(DeadSpace2()))) == "SOFTWARE\\EA Games\\Dead Space 2");
  CHECK(TouchupDataKey(File(Plain(DeadSpace2(8)))) == "SOFTWARE\\EA Games\\Dead Space 2");  // 8-byte size_t

  const auto touchup = TouchupDataRegistryFor(File(Plain(DeadSpace2())), "fr_FR", "C:\\Program Files\\EA Games\\DS2");
  CHECK(touchup.key == "SOFTWARE\\EA Games\\Dead Space 2");
  CHECK(touchup.values.size() == 2);
  CHECK(touchup.values[0].first == "Install Dir" && touchup.values[0].second == "C:\\Program Files\\EA Games\\DS2\\");
  CHECK(touchup.values[1].first == "Locale" && touchup.values[1].second == "fr_FR");
  // No language: the folder alone, and a folder that ends with a backslash keeps one.
  const auto bare = TouchupDataRegistryFor(File(Plain(DeadSpace2())), "", "C:\\Game\\");
  CHECK(bare.values.size() == 1 && bare.values[0].second == "C:\\Game\\");
  // No key: nothing to write.
  const auto none = TouchupDataRegistryFor("EAIN", "fr_FR", "C:\\Game");
  CHECK(none.key.empty() && none.values.empty());
}

void RefusesAMissingGlobal() {
  auto chunk = DeadSpace2();
  chunk.code.erase(chunk.code.begin() + 4, chunk.code.begin() + 6);  // no DEFAULT_TITLE_NAME
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
  chunk = DeadSpace2();
  chunk.code.erase(chunk.code.begin(), chunk.code.begin() + 2);  // no STUDIO
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
}

void RefusesAGlobalNotSetFromAStringConstant() {
  // STUDIO = SOME_GLOBAL
  auto chunk = DeadSpace2();
  chunk.code[0] = ABx(kGetGlobal, 0, 2);
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
  // STUDIO = <register copied from elsewhere>
  chunk = DeadSpace2();
  chunk.code[0] = ABx(kMove, 0, 0);
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
  // A LOADK into another register than the one stored.
  chunk = DeadSpace2();
  chunk.code[0] = ABx(kLoadK, 2, 1);
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
  // STUDIO = 42
  chunk = DeadSpace2();
  chunk.code[0] = ABx(kLoadK, 0, 3);
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
  // SETGLOBAL as the first instruction: nothing loaded before it.
  chunk = DeadSpace2();
  chunk.code.erase(chunk.code.begin());
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
  // A constant index past the table.
  chunk = DeadSpace2();
  chunk.code[0] = ABx(kLoadK, 0, 200);
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
  // Set twice.
  chunk = DeadSpace2();
  chunk.code.insert(chunk.code.begin() + 2, {ABx(kLoadK, 0, 1), ABx(kSetGlobal, 0, 0)});
  CHECK(TouchupDataKey(File(Plain(chunk))).empty());
}

void RefusesADamagedHeader() {
  const auto plain = Plain(DeadSpace2());
  for (std::size_t at = 0; at < 12; ++at) {
    if (at == 8) continue;  // size_t: below
    auto damaged = plain;
    damaged[at] = static_cast<char>(damaged[at] ^ 0x01);
    CHECK(TouchupDataKey(File(damaged)).empty());
  }
  for (const char size_t_bytes : {0, 2, 3, 5, 16}) {
    auto damaged = plain;
    damaged[8] = size_t_bytes;
    CHECK(TouchupDataKey(File(damaged)).empty());
  }
  // Not EAIN.
  auto file = File(plain);
  file[3] = 'X';
  CHECK(TouchupDataKey(file).empty());
  CHECK(TouchupDataKey("").empty());
  // A bad constant type.
  auto chunk = DeadSpace2();
  auto bad = Plain(chunk);
  const auto at = bad.find(std::string("\x04\x07\x00\x00\x00STUDIO", 11));
  CHECK(at != std::string::npos);
  bad[at] = 9;
  CHECK(TouchupDataKey(File(bad)).empty());
  // A string without its closing NUL.
  bad = Plain(chunk);
  bad[at + 11] = 'X';
  CHECK(TouchupDataKey(File(bad)).empty());
  // Counts larger than the file.
  bad = Plain(chunk);
  const auto code_count = 12 + 4 + 11 + 4 + 4 + 4;
  CHECK(static_cast<unsigned char>(bad[code_count]) == chunk.code.size());
  bad[code_count + 3] = 0x7f;
  CHECK(TouchupDataKey(File(bad)).empty());
  bad = Plain(chunk);
  const auto constant_count = code_count + 4 + 4 * chunk.code.size();
  CHECK(static_cast<unsigned char>(bad[constant_count]) == chunk.constants.size());
  bad[constant_count + 3] = 0x7f;
  CHECK(TouchupDataKey(File(bad)).empty());
  // A string larger than the file.
  bad = Plain(chunk);
  bad[at + 4] = 0x7f;
  CHECK(TouchupDataKey(File(bad)).empty());
  // The same past 32 bits, where the low half alone would fit.
  bad = Plain(DeadSpace2(8));
  const auto wide = bad.find(std::string("\x04\x07\x00\x00\x00\x00\x00\x00\x00STUDIO", 15));
  CHECK(wide != std::string::npos);
  bad[wide + 5] = 1;
  CHECK(TouchupDataKey(File(bad)).empty());
}

void RefusesATruncatedFile() {
  const auto file = File(Plain(DeadSpace2()));
  // Everything up to the end of the constants is needed; nested functions and debug data are not read.
  const auto needed = file.size() - 16;
  CHECK(!TouchupDataKey(file.substr(0, needed)).empty());
  for (std::size_t size = 0; size < needed; ++size) CHECK(TouchupDataKey(file.substr(0, size)).empty());
}

void RefusesAWrongXor() {
  const auto plain = Plain(DeadSpace2());
  for (const unsigned char key : {0x00, 0xb5, 0x4b, 0xff}) CHECK(TouchupDataKey(File(plain, key)).empty());
}

void RefusesAnUnusableName() {
  const auto with_title = [](const std::string& title) {
    auto chunk = DeadSpace2();
    chunk.constants[5] = Str(title);
    return TouchupDataKey(File(Plain(chunk)));
  };
  CHECK(with_title("Dead Space 2") == "SOFTWARE\\EA Games\\Dead Space 2");
  CHECK(with_title("Dead\\Space 2").empty());
  CHECK(with_title("..\\..\\Microsoft").empty());
  CHECK(with_title("Dead Space\t2").empty());
  CHECK(with_title(std::string("Dead\0Space", 10)).empty());
  CHECK(with_title("Dead Space\x7f").empty());
  CHECK(with_title("Dead Space\xe2\x84\xa2 2").empty());
  CHECK(with_title("Dead [Space]").empty());
  CHECK(with_title("").empty());
  CHECK(with_title(std::string(128, 'x')) == "SOFTWARE\\EA Games\\" + std::string(128, 'x'));
  CHECK(with_title(std::string(129, 'x')).empty());
}

void RefusesALargeFile() {
  auto file = File(Plain(DeadSpace2()));
  file.resize(kMaxTouchupDataBytes, '\xb4');  // padding after the chunk is never read
  CHECK(TouchupDataKey(file) == "SOFTWARE\\EA Games\\Dead Space 2");
  file.push_back('\xb4');
  CHECK(TouchupDataKey(file).empty());
}

}  // namespace

int main() {
  FindsTheKey();
  RefusesAMissingGlobal();
  RefusesAGlobalNotSetFromAStringConstant();
  RefusesADamagedHeader();
  RefusesATruncatedFile();
  RefusesAWrongXor();
  RefusesAnUnusableName();
  RefusesALargeFile();
  std::puts("ea_touchup_data: ok");
  return 0;
}
