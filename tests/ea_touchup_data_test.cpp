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

constexpr char kKey[] = "SOFTWARE\\EA Games\\Dead Space 2";

// The names after Install Dir and Locale, joined with '|'; each must hold the folder.
std::string FolderNames(const std::string& file) {
  const auto touchup = TouchupDataRegistryFor(file, "fr_FR", "Z:\\Game");
  CHECK(touchup.key == kKey && touchup.values.size() >= 2);
  CHECK(touchup.values[0].first == "Install Dir" && touchup.values[1].first == "Locale");
  std::string names;
  for (std::size_t i = 2; i < touchup.values.size(); ++i) {
    CHECK(touchup.values[i].second == "Z:\\Game\\");
    names += (names.empty() ? "" : "|") + touchup.values[i].first;
  }
  return names;
}
std::string FolderNames(const Chunk& nested) {
  auto chunk = DeadSpace2();
  chunk.nested = {nested};
  return FolderNames(File(Plain(chunk)));
}

void FindsOtherNamesOfTheFolder() {
  const auto path = FolderFunction(kKey, "Path", {"en_US", "fr_FR", "de_DE"});
  // Once, whatever the languages, the installed one's block among them or not; with either size_t.
  CHECK(FolderNames(path) == "Path");
  CHECK(FolderNames(FolderFunction(kKey, "Path", {"ru_RU"})) == "Path");
  auto wide = DeadSpace2(8);
  wide.nested = {path};
  CHECK(FolderNames(File(Plain(wide))) == "Path");
  // In the main function, after other functions, and inside another one. The registry ignores case.
  auto chunk = DeadSpace2();
  const auto own = static_cast<std::uint32_t>(chunk.constants.size());
  chunk.nested = {Chunk{}, FolderFunction("Software\\EA GAMES\\Dead Space 2", "Path", {"fr_FR"}),
                  FolderFunction(kKey, "PATH", {"fr_FR"}), FolderFunction(kKey, "GameDir", {"fr_FR"})};
  chunk.nested[0].nested = {FolderFunction(kKey, "Inner", {"fr_FR"})};
  CHECK(FolderNames(File(Plain(chunk))) == "Inner|Path|GameDir");
  auto main = DeadSpace2();
  for (const auto& constant : path.constants) main.constants.push_back(constant);
  main.code.insert(main.code.end() - 1,
                   {ABx(kGetGlobal, 2, own + 1), ABC(kGetTable, 2, 2, 256 + own + 2), ABx(kLoadK, 3, own + 3),
                    ABx(kLoadK, 4, own + 4), ABx(kLoadK, 5, own + 5), ABx(kLoadK, 6, own + 6),
                    ABx(kGetGlobal, 7, own + 7), ABx(kLoadK, 8, own + 6), ABC(kConcat, 6, 6, 8),
                    ABx(kLoadK, 7, own + 6), ABC(kCall, 2, 6, 1)});
  CHECK(FolderNames(File(Plain(main))) == "Path");
  // None: the two values as before.
  CHECK(FolderNames(File(Plain(DeadSpace2()))).empty());
}

void LeavesOutAnythingElse() {
  const auto path = FolderFunction(kKey, "Path", {"fr_FR"});
  // Another key, or a name Playden's own two values or the registry file can't share.
  CHECK(FolderNames(FolderFunction("SOFTWARE\\Microsoft\\Windows", "Path", {"fr_FR"})).empty());
  CHECK(FolderNames(FolderFunction(std::string(kKey) + "\\More", "Path", {"fr_FR"})).empty());
  for (const char* name : {"Install Dir", "install dir", "Locale", "LOCALE", "", "a\\b", "a[b]", "a\tb", "a\"b"})
    CHECK(FolderNames(FolderFunction(kKey, name, {"fr_FR"})).empty());
  // Another root, function, object or value, or text around the folder.
  const auto with_constant = [&](std::size_t at, const char* text) {
    auto changed = path;
    changed.constants[at] = Str(text);
    return FolderNames(changed);
  };
  CHECK(with_constant(1, "other").empty());
  CHECK(with_constant(2, "DelRegTree").empty());
  CHECK(with_constant(3, "HKCU").empty());
  CHECK(with_constant(6, "x").empty());
  CHECK(with_constant(7, "PRODUCT_CODE").empty());
  // Every instruction of the call counts: its opcode and its first register.
  for (std::size_t at = 3; at < kFolderBlock; ++at) {
    for (const std::uint32_t bit : {1u << 0, 1u << 6}) {
      auto changed = path;
      changed.code[at] ^= bit;
      CHECK(FolderNames(changed).empty());
    }
  }
  // The operands of the three that aren't a load.
  for (const std::size_t at : {std::size_t{4}, std::size_t{11}, std::size_t{13}}) {
    for (const std::uint32_t bit : {1u << 14, 1u << 23}) {
      auto changed = path;
      changed.code[at] ^= bit;
      CHECK(FolderNames(changed).empty());
    }
  }
  // A constant that isn't there.
  auto missing = path;
  missing.code[7] = ABx(kLoadK, 3, 200);
  CHECK(FolderNames(missing).empty());
  // A jump into the middle of the call; one to its start is the language check's.
  for (const int by : {1, 4, 10}) {
    auto jumped = path;
    jumped.code[2] = Jump(by);
    CHECK(FolderNames(jumped).empty());
  }
  auto start = path;
  start.code[2] = Jump(0);
  CHECK(FolderNames(start) == "Path");
  // Cut short: the function ends inside the call.
  auto cut = path;
  cut.code.resize(kFolderBlock - 1);
  CHECK(FolderNames(cut).empty());
}

void KeepsTheKeyOfADamagedNestedFunction() {
  auto chunk = DeadSpace2();
  chunk.nested = {FolderFunction(kKey, "Path", {"fr_FR"}), FolderFunction(kKey, "Second", {"fr_FR"})};
  const auto file = File(Plain(chunk));
  const auto without = File(Plain(DeadSpace2())).size() - 16;
  // Cut anywhere past the main function's constants: the key and its two values stay, and names found before the cut.
  std::string last;
  for (std::size_t size = without; size <= file.size(); ++size) {
    const auto names = FolderNames(file.substr(0, size));
    CHECK(names.size() >= last.size() && (names.empty() || names == "Path" || names == "Path|Second"));
    last = names;
  }
  CHECK(last == "Path|Second");
  // Any byte of them changed: never a crash, a huge allocation, or another key.
  for (std::size_t at = without; at < file.size(); ++at) {
    for (const char bits : {'\x01', '\x7f', '\xff'}) {
      auto damaged = file;
      damaged[at] = static_cast<char>(damaged[at] ^ bits);
      FolderNames(damaged);
    }
  }
}

void LimitsNestingAndNames() {
  const auto nested = [](int depth) {
    auto inner = FolderFunction(kKey, "Path", {"fr_FR"});
    for (int i = 1; i < depth; ++i) {
      Chunk outer;
      outer.nested = {inner};
      inner = outer;
    }
    return FolderNames(inner);
  };
  CHECK(nested(8) == "Path");
  CHECK(nested(9).empty());
  CHECK(nested(2000).empty());
  // Too many functions: what was found before the limit stays.
  auto chunk = DeadSpace2();
  chunk.nested.assign(255, Chunk{});
  chunk.nested.push_back(FolderFunction(kKey, "Last", {"fr_FR"}));
  chunk.nested.push_back(FolderFunction(kKey, "Past", {"fr_FR"}));
  CHECK(FolderNames(File(Plain(chunk))) == "Last");
  // A table of empty constants, each one byte in the file: not held in memory (operator new above).
  chunk = DeadSpace2();
  chunk.nested = {FolderFunction(kKey, "Path", {"fr_FR"}), Chunk{}};
  auto plain = Plain(chunk);
  const auto count_at = plain.size() - 12 - 46 - 4;  // the main function's end, then the last nested one's
  const std::uint32_t many = 900 * 1024;
  std::string table;
  Put(&table, many, 4);
  plain.replace(count_at, 4, table + std::string(many, '\0'));
  CHECK(FolderNames(File(plain)) == "Path");
  // Too many names.
  chunk = DeadSpace2();
  for (int i = 0; i < 40; ++i) chunk.nested.push_back(FolderFunction(kKey, "Dir" + std::to_string(i), {"fr_FR"}));
  CHECK(TouchupDataRegistryFor(File(Plain(chunk)), "fr_FR", "Z:\\Game").values.size() == 2 + kMaxTouchupFolderValues);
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
  FindsOtherNamesOfTheFolder();
  LeavesOutAnythingElse();
  KeepsTheKeyOfADamagedNestedFunction();
  LimitsNestingAndNames();
  std::puts("ea_touchup_data: ok");
  return 0;
}
