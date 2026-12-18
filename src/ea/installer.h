// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Downloads an EA build into a game folder (<root>), below EaInstallRunner (stores/ea_install.h). An EA build is one
// ZIP on EA's CDN (ea/zip.h); nothing is unpacked from a local copy of it, every file is read with range requests and
// written in place.
//
// - Plan (.playden-ea/plan, no address or token in it): the build, the ZIP's size and directory, the language and the
//   entries it installs, chosen from the build's installerdata.xml (ea/install_manifest.h): the language's files and
//   the common ones, without the files an older manifest says to delete. A plan is kept while EA's live build, the
//   ZIP and the language stay the same; otherwise a new plan is made, and each file the old plan finished whose path,
//   size and CRC-32 are the same in the new one is kept (a new build usually changes a few files). Files only the old
//   plan had are deleted.
// - Space: what is left to write (the plan's sizes less the finished files and the parts already written) plus
//   kEaSpaceMargin must be free before the first byte; a write that finds the drive full (ENOSPC) stops with kNoSpace
//   and keeps everything for a resume.
// - Download: up to `parallel` files at once, biggest first. A run of small files that sit side by side in the ZIP
//   comes in one request (Jade Empire has 100,000 files); a big file comes in requests of kEaRangeBytes. Every request
//   must answer 206 (HttpRequest::sink_status): a server that ignores Range never has its bytes written. Each local
//   header is checked against the directory (ZipEntryDataOffset).
// - Each file is written to <path>.playden-part, checked by size and CRC-32, synced, then renamed to its name and
//   named in the journal (.playden-download/ea-journal, `f\t<index>\t<crc>`, synced). A file that fails its CRC-32 is
//   downloaded again once, then the run stops with kCorrupt.
// - Resume inside a file: a file being written gets a resume point (ea/zip.h) in .playden-download/ea-resume/<index>
//   at every stop (cancel, network, full drive) and every kEaResumeEveryBytes written, after its part is synced. The
//   next run truncates the part to the point and carries on from there; a point that doesn't decode, or a part
//   shorter than it, starts that file again. So a 6 GB file isn't downloaded again from its start after a stop.
// - Addresses: the download address is signed and short-lived. A 401, 403 or 410 asks `link` for a new address of the
//   same build (at most kEaMaxLinkRefreshes in a run); a build EA no longer offers ends the run with kNetwork so the
//   next one plans the live build. Timeouts and 5xx are tried again with a pause; a run that gets nowhere ends with
//   kNetwork, keeping everything.
// - Finish: folders the ZIP names are made, .playden-files lists the files and folders, .playden-ea/done names the
//   build, and .playden-download is deleted. The plan stays: it names the CRC-32 of every installed file, so a later
//   run (another language, a new build) keeps every file that didn't change.
// Never logs an address, a token or a path.

#include "ea/api.h"
#include "ea/zip.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace playden::ea {

inline constexpr char kEaDirName[] = ".playden-ea";
inline constexpr char kEaPlanPath[] = ".playden-ea/plan";
// The build a finished install holds: its plan's files are all in place. Removed when a new download starts.
inline constexpr char kEaDonePath[] = ".playden-ea/done";
inline constexpr char kEaDownloadDirName[] = ".playden-download";
inline constexpr char kEaJournalPath[] = ".playden-download/ea-journal";
inline constexpr char kEaResumeDirPath[] = ".playden-download/ea-resume";
inline constexpr char kEaPartSuffix[] = ".playden-part";
inline constexpr char kEaFileListName[] = ".playden-files";

inline constexpr std::uint64_t kEaSpaceMargin = 64ull * 1024 * 1024;
inline constexpr std::uint64_t kEaRangeBytes = 32ull * 1024 * 1024;
inline constexpr std::uint64_t kEaSmallFileBytes = 1024 * 1024;  // a file this small joins its neighbours' request
inline constexpr std::uint64_t kEaResumeEveryBytes = 256ull * 1024 * 1024;
inline constexpr int kEaDefaultParallel = 4;
inline constexpr int kEaMaxParallel = 8;
inline constexpr int kEaMaxLinkRefreshes = 8;
inline constexpr std::size_t kEaWorkerStackBytes = 256 * 1024;

class EaInstaller {
 public:
  // A download address for the build, from EA's service layer (downloadUrl).
  struct Link {
    enum class Status { kOk, kSignedOut, kNetwork, kNotOwned, kNoBuild, kProtocol };
    Status status = Status::kProtocol;
    std::string url;       // signed: never logged
    std::string build_id;  // the build the address is for
    std::string version;   // its game version, when EA says
  };

  struct Hooks {
    // A client for the CDN's range requests. One client serves one thread at a time (steam::HttpClient keeps one
    // connection pool): the plan and each worker make their own.
    std::function<Transport()> make_transport;
    // `build_id` empty: the live build's address; otherwise that build's (kNoBuild when EA no longer offers it).
    std::function<Link(const std::string& build_id, const std::atomic<bool>& cancel)> link;
    std::function<std::optional<std::uint64_t>(const std::string& path)> free_bytes;
    std::function<void(std::uint32_t ms, const std::atomic<bool>& cancel)> pause;  // default: sleeps, waking on cancel
    std::function<void(const std::string& line)> log;
    int parallel = kEaDefaultParallel;
    // Tests: smaller requests and resume points.
    std::uint64_t range_bytes = kEaRangeBytes;
    std::uint64_t resume_every_bytes = kEaResumeEveryBytes;
  };

  struct Target {
    std::string root;      // absolute, created when missing
    std::string language;  // a Steam content language code; empty: English
  };

  struct Progress {
    std::uint64_t done = 0;   // bytes of the plan's files on the drive (finished, or written so far)
    std::uint64_t total = 0;  // the plan's install size
    std::uint64_t held = 0;   // of done, what earlier runs left
  };

  struct Outcome {
    enum class Error { kNone, kCanceled, kSignedOut, kNetwork, kCorrupt, kNoSpace, kStorage, kProtocol, kNoBuild,
                       kNotOwned };
    Error error = Error::kProtocol;
    std::string build_id;
    std::string version;
    std::string locale;    // the EA locale installed ("en_US"); empty when the build names none
    std::string language;  // its Steam language code
    std::uint64_t install_bytes = 0;
    std::uint64_t download_bytes = 0;  // the plan's compressed bytes
    std::size_t files = 0;
    struct Stats {
      int link_fetches = 0;
      int retries = 0;
      int redone_files = 0;     // failed their CRC-32 and were downloaded again
      int resumed_files = 0;    // carried on from a resume point
      int kept_files = 0;       // finished under an earlier plan and kept by this one
      int requests = 0;
      int parallel = 0;
    } stats;
  };

  explicit EaInstaller(Hooks hooks);

  Outcome Run(const Target& target, const std::atomic<bool>& cancel,
              const std::function<void(const Progress&)>& progress = {});

  // What installing the live build takes, in each language it can be installed in, read from its ZIP's directory and
  // installerdata.xml with range requests (Hooks: make_transport and link only; nothing on the drive). `language`
  // (a Steam code, as Target::language) chooses the sizes in download_bytes and install_bytes. Jade Empire's directory
  // is 17 MB: the caller keeps the answer.
  struct Survey {
    Outcome::Error error = Outcome::Error::kProtocol;
    std::string build_id;
    std::string version;
    std::string locale;  // the locale `language` installs; empty when the build names none
    std::uint64_t download_bytes = 0;
    std::uint64_t install_bytes = 0;
    struct Language {
      std::string language;  // Steam code
      std::uint64_t download_bytes = 0;
      std::uint64_t install_bytes = 0;
    };
    std::vector<Language> languages;  // ea::ManifestLanguages order; empty when the build names none
  };
  Survey Measure(const std::string& language, const std::atomic<bool>& cancel);

  // What a resume would keep, from the saved plan, journal and resume points alone (no network, nothing checked on
  // the drive): what the Queue shows before the run starts. Nothing when there is no plan.
  static std::optional<Progress> SavedProgress(const std::string& root);
  // The language the saved plan was asked for (Target::language), so a resumed download keeps it; nothing when there
  // is no plan.
  static std::optional<std::string> SavedLanguage(const std::string& root);

 private:
  Hooks hooks_;
};

const char* EaInstallErrorName(EaInstaller::Outcome::Error error);

// The path of `root`'s __Installer/installerdata.xml as the drive spells it, matched without case (a ZIP may name it
// "__installer/InstallerData.xml"): a real folder and a regular file, never a symlink. Nothing when there is none.
std::optional<std::string> InstallManifestPath(const std::string& root);
// The same for `root`'s __Installer/Touchup.dat (ea/touchup_data.h).
std::optional<std::string> TouchupDataPath(const std::string& root);

}  // namespace playden::ea
