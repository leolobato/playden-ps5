// SPDX-License-Identifier: GPL-3.0-or-later
// The shared Epic session file (<user_root>/epic/session): 0777 folder, 0600 file, symlink/mode checks,
// corrupt file cleanup, "Stay signed in" off, failed writes leaving no secret, and external rotation reload.
#include "epic/session_store.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#ifdef PLAYDEN_TEST_AT_UNAVAILABLE
extern "C" int openat(int, const char*, int, ...) { errno = EINVAL; return -1; }
extern "C" int mkdirat(int, const char*, mode_t) { errno = EINVAL; return -1; }
extern "C" int fstatat(int, const char*, struct stat*, int) { errno = EINVAL; return -1; }
extern "C" int unlinkat(int, const char*, int) { errno = EINVAL; return -1; }
extern "C" int renameat(int, const char*, int, const char*) { errno = EINVAL; return -1; }
#endif

using namespace playden;
using playden::epic::DecodeSession;
using playden::epic::EncodeSession;
using playden::epic::LoadStatus;
using playden::epic::SessionStore;
using playden::epic::StoredSession;
namespace fs = std::filesystem;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

fs::path g_base;
int g_roots = 0;

const std::string kToken = "eg1~SyntheticRefreshToken_0123456789abcdef.ABCDEF-xyz";
const std::string kAccount = "0123456789abcdef0123456789abcdef";

StoredSession SampleSession(const std::string& token = kToken, std::uint64_t generation = 1) {
  StoredSession s;
  s.refresh_token = token;
  s.refresh_expires_at = 1800000000;
  s.account_id = kAccount;
  s.display_name = "Synthetic Epic Player";
  s.generation = generation;
  s.kept = true;
  return s;
}

fs::path FreshRoot() {
  const fs::path root = g_base / ("root-" + std::to_string(++g_roots));
  fs::create_directories(root);
  CHECK(::chmod(root.c_str(), 0755) == 0);
  return root;
}

SessionStore::Options Options(const fs::path& root, bool persist = true, SessionStore::Writer write = {}) {
  SessionStore::Options opts;
  opts.user_root = root.string();
  opts.persist = persist;
  opts.write = std::move(write);
  return opts;
}

mode_t ModeOf(const fs::path& path) {
  struct stat info{};
  CHECK(::lstat(path.c_str(), &info) == 0);
  return info.st_mode & 07777;
}

bool Exists(const fs::path& path) {
  struct stat info{};
  return ::lstat(path.c_str(), &info) == 0;
}

std::string ReadAll(const fs::path& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  CHECK(f != nullptr);
  std::string out;
  char buf[4096];
  for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) out.append(buf, n);
  std::fclose(f);
  return out;
}

void WriteRaw(const fs::path& path, const Bytes& bytes, mode_t mode = 0600) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, mode);
  CHECK(fd >= 0);
  CHECK(::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
  CHECK(::close(fd) == 0);
  CHECK(::chmod(path.c_str(), mode) == 0);
}

void TestRoundTripAndModes() {
  const auto root = FreshRoot();
  SessionStore store(Options(root));
  CHECK(store.Load().status == LoadStatus::kNone);
  CHECK(!Exists(root / "epic"));

  const auto saved = store.Save(SampleSession());
  CHECK(saved.ok);
  CHECK(ModeOf(root / "epic") == 0777);
  CHECK(ModeOf(root / "epic/session") == 0600);

  SessionStore restarted(Options(root));
  const auto loaded = restarted.Load();
  CHECK(loaded.status == LoadStatus::kOk);
  CHECK(loaded.session.refresh_token == kToken);
  CHECK(loaded.session.account_id == kAccount);
  CHECK(loaded.session.display_name == "Synthetic Epic Player");
  CHECK(loaded.session.refresh_expires_at == 1800000000);
  CHECK(loaded.session.generation == 1);
  CHECK(loaded.session.kept);

  // Simulate epic-launch.exe atomically replacing the session file with a rotated token at 0600.
  const auto rotated_bytes = EncodeSession(SampleSession("eg1~RotatedByTitleHelper", 2));
  CHECK(!rotated_bytes.empty());
  const auto tmp = root / "epic/.session.tmp.helper";
  WriteRaw(tmp, rotated_bytes, 0600);
  CHECK(::rename(tmp.c_str(), (root / "epic/session").c_str()) == 0);

  const auto reloaded = restarted.ReloadBeforeRefresh();
  CHECK(reloaded.status == LoadStatus::kOk);
  CHECK(reloaded.session.refresh_token == "eg1~RotatedByTitleHelper");
  CHECK(reloaded.session.generation == 2);
}

void TestCorruptionAndUnsafePaths() {
  // Bad CRC-32 is removed and reported as kCorrupt.
  const auto root = FreshRoot();
  {
    SessionStore store(Options(root));
    CHECK(store.Save(SampleSession()).ok);
  }
  auto text = ReadAll(root / "epic/session");
  text[text.size() - 2] = text[text.size() - 2] == 'a' ? 'b' : 'a';
  WriteRaw(root / "epic/session", Bytes(text.begin(), text.end()), 0600);
  {
    SessionStore store(Options(root));
    const auto loaded = store.Load();
    CHECK(loaded.status == LoadStatus::kCorrupt);
    CHECK(!Exists(root / "epic/session"));
  }

  // A session file whose mode was opened (a chmod over FTP, #1460) is set back to 0600 and read as usual.
  for (const mode_t opened : {mode_t(0644), mode_t(0666), mode_t(0777)}) {
    const auto mode_root = FreshRoot();
    SessionStore writer(Options(mode_root));
    CHECK(writer.Save(SampleSession()).ok);
    CHECK(::chmod((mode_root / "epic/session").c_str(), opened) == 0);
    SessionStore reader(Options(mode_root));
    const auto loaded = reader.Load();
    CHECK(loaded.status == LoadStatus::kOk);
    CHECK(loaded.session.refresh_token == kToken);
    CHECK(loaded.healed_mode == opened);
    CHECK(ModeOf(mode_root / "epic/session") == 0600);
    // Already 0600: nothing to heal.
    SessionStore again(Options(mode_root));
    CHECK(again.Load().healed_mode == 0);
  }

  // A second link (someone else's name for the file) is still refused, and its mode left alone.
  {
    const auto link_root = FreshRoot();
    SessionStore writer(Options(link_root));
    CHECK(writer.Save(SampleSession()).ok);
    CHECK(::chmod((link_root / "epic/session").c_str(), 0644) == 0);
    CHECK(::link((link_root / "epic/session").c_str(), (link_root / "other").c_str()) == 0);
    SessionStore reader(Options(link_root));
    const auto loaded = reader.Load();
    CHECK(loaded.status == LoadStatus::kUnavailable);
    CHECK(loaded.reason == "file_unsafe");
    CHECK(ModeOf(link_root / "epic/session") == 0644);
  }

  // A second link is refused at 0600 too.
  {
    const auto link_root = FreshRoot();
    SessionStore writer(Options(link_root));
    CHECK(writer.Save(SampleSession()).ok);
    CHECK(::link((link_root / "epic/session").c_str(), (link_root / "other").c_str()) == 0);
    SessionStore reader(Options(link_root));
    CHECK(reader.Load().status == LoadStatus::kUnavailable);
  }

  // A healed file that doesn't decode still says it was healed (the restore logs it), and is removed as corrupt.
  {
    const auto bad_root = FreshRoot();
    fs::create_directories(bad_root / "epic");
    CHECK(::chmod((bad_root / "epic").c_str(), 0777) == 0);
    WriteRaw(bad_root / "epic/session", Bytes{'b', 'a', 'd', '\n'}, 0666);
    SessionStore reader(Options(bad_root));
    const auto loaded = reader.Load();
    CHECK(loaded.status == LoadStatus::kCorrupt && loaded.healed_mode == 0666);
  }

  // A folder in place of the file is refused.
  {
    const auto type_root = FreshRoot();
    fs::create_directories(type_root / "epic/session");
    CHECK(::chmod((type_root / "epic").c_str(), 0777) == 0);
    SessionStore reader(Options(type_root));
    CHECK(reader.Load().status == LoadStatus::kUnavailable);
  }

  // Symlinked session file or epic folder is refused.
  const auto sym_root = FreshRoot();
  fs::create_directories(sym_root / "epic");
  CHECK(::chmod((sym_root / "epic").c_str(), 0777) == 0);
  WriteRaw(sym_root / "outside", EncodeSession(SampleSession()), 0644);
  CHECK(::symlink((sym_root / "outside").c_str(), (sym_root / "epic/session").c_str()) == 0);
  {
    SessionStore store(Options(sym_root));
    CHECK(store.Load().status == LoadStatus::kUnavailable);
    CHECK(!store.Save(SampleSession()).ok);
    // The link's target is never chmodded.
    CHECK(ModeOf(sym_root / "outside") == 0644);
  }
}

void TestPersistOffAndFailedWrites() {
  const auto root = FreshRoot();
  {
    SessionStore persisted(Options(root, true));
    CHECK(persisted.Save(SampleSession()).ok);
    WriteRaw(root / "epic/.session.tmp.leftover", Bytes{'x'}, 0600);
    CHECK(Exists(root / "epic/session"));
  }

  // ForgetIfNotPersisted deletes both session and helper temp files.
  CHECK(SessionStore::ForgetIfNotPersisted(root.string()));
  CHECK(!Exists(root / "epic/session") && !Exists(root / "epic/.session.tmp.leftover"));

  // Memory-only when persist is false.
  SessionStore mem_only(Options(root, false));
  CHECK(mem_only.Save(SampleSession("eg1~MemoryOnlyToken", 3)).ok);
  CHECK(!Exists(root / "epic/session"));
  const auto in_mem = mem_only.Load();
  CHECK(in_mem.status == LoadStatus::kOk && in_mem.session.refresh_token == "eg1~MemoryOnlyToken");

  // Toggling persist on writes it to disk; toggling off removes it from disk while keeping memory.
  CHECK(mem_only.SetPersist(true).ok);
  CHECK(Exists(root / "epic/session") && ModeOf(root / "epic/session") == 0600);
  CHECK(mem_only.SetPersist(false).ok);
  CHECK(!Exists(root / "epic/session"));
  CHECK(mem_only.Load().status == LoadStatus::kOk);
  CHECK(mem_only.Clear().ok);
  CHECK(mem_only.Load().status == LoadStatus::kNone);

  // Failed write reports storage_full on ENOSPC and leaves no secret file.
  const auto fail_root = FreshRoot();
  SessionStore failing(Options(fail_root, true, [](const Storage&, const std::string&, const Bytes&) {
    errno = ENOSPC;
    return Result<void>::Failure(StorageError::kWriteFailed, "ENOSPC");
  }));
  const auto failed = failing.Save(SampleSession("eg1~NeverWritten"));
  CHECK(!failed.ok && failed.storage_full);
  CHECK(!Exists(fail_root / "epic/session"));
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  g_base = fs::path(argv[1]);
  std::error_code ec;
  fs::remove_all(g_base, ec);
  fs::create_directories(g_base);

  TestRoundTripAndModes();
  TestCorruptionAndUnsafePaths();
  TestPersistOffAndFailedWrites();

  fs::remove_all(g_base, ec);
  std::puts("epic_session_store: ok");
  return 0;
}
