#include "runtime/publisher_pack.h"

#include "runtime/artifact_hash.h"
#include "runtime/tzst_archive.h"
#include "steam/backend/json.h"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

namespace fs = std::filesystem;
namespace json = steam::json;

constexpr const char* kReleaseMarker = ".playden-release";
constexpr const char* kFilesMarker = ".playden-files.json";
constexpr const char* kStagingPrefix = ".installing-";
constexpr std::size_t kMaxMarkerBytes = 8 * 1024 * 1024;

bool Fail(std::string* reason, std::string text) {
  if (reason) *reason = std::move(text);
  return false;
}

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
  return text;
}

std::string Stem(const std::string& archive) {
  constexpr std::string_view suffix = ".tzst";
  return archive.size() > suffix.size() && archive.compare(archive.size() - suffix.size(), suffix.size(), suffix) == 0
             ? archive.substr(0, archive.size() - suffix.size())
             : archive;
}

std::optional<std::string> ReadSmall(const fs::path& path, std::size_t limit) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  struct stat info {};
  std::optional<std::string> result;
  if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && static_cast<std::uint64_t>(info.st_size) <= limit) {
    std::string bytes(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t at = 0;
    while (at < bytes.size()) {
      const auto count = ::read(fd, bytes.data() + at, bytes.size() - at);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) break;
      at += static_cast<std::size_t>(count);
    }
    if (at == bytes.size()) result = std::move(bytes);
  }
  ::close(fd);
  return result;
}

bool WriteSmall(const fs::path& path, const std::string& bytes) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  std::size_t at = 0;
  while (at < bytes.size()) {
    const auto count = ::write(fd, bytes.data() + at, bytes.size() - at);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    at += static_cast<std::size_t>(count);
  }
  const bool ok = at == bytes.size() && ::fsync(fd) == 0;
  return ::close(fd) == 0 && ok;
}

bool IsRegular(const fs::path& path) {
  struct stat info {};
  return ::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

// The archive rules of PublisherAssets.validateArchivePaths: relative, no drive or Windows
// separators, no empty, "." or ".." parts, no control characters.
bool SafeArchivePath(const std::string& path) {
  if (path.empty() || path.front() == '/' || path.size() > 1024) return false;
  for (unsigned char c : path)
    if (c < 0x20 || c == ':' || c == '\\' || c == 0x7f) return false;
  std::size_t begin = 0;
  for (;;) {
    const auto end = path.find('/', begin);
    const auto part = path.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
    if (part.empty() || part == "." || part == "..") return false;
    if (end == std::string::npos) return true;
    begin = end + 1;
  }
}

std::string JsonEscape(const std::string& text) {
  std::string out;
  for (char c : text) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out;
}

// Relative path -> SHA-256 of every regular file below root (markers excluded). Fails on links,
// special files or an unreadable file.
bool Digests(const fs::path& root, std::map<std::string, std::string>* digests) {
  digests->clear();
  std::error_code error;
  fs::recursive_directory_iterator it(root, fs::directory_options::none, error), end;
  if (error) return false;
  for (; it != end; it.increment(error)) {
    if (error) return false;
    const auto status = it->symlink_status(error);
    if (error) return false;
    if (fs::is_directory(status)) continue;
    if (!fs::is_regular_file(status)) return false;
    auto relative = it->path().lexically_relative(root).generic_string();
    if (relative == kReleaseMarker || relative == kFilesMarker) continue;
    const auto digest = HashArtifactFile(it->path());
    if (!digest) return false;
    (*digests)[std::move(relative)] = *digest;
  }
  return !error;
}

// lstat/unlink/rmdir, never following a link: std::filesystem::remove_all crashes the console title
// (results/20261007-game-removal). True when nothing is left.
// mkdir -p, each folder it makes 0777 whatever the umask: FTP runs as root, which has no permission bypass on /data,
// and deletes in them (#868). An existing part must be a folder; its mode is left.
bool MakeOpenFolders(const fs::path& path) {
  struct stat info{};
  if (path.empty() || ::lstat(path.c_str(), &info) == 0) return path.empty() || S_ISDIR(info.st_mode);
  if (path.has_parent_path() && path.parent_path() != path && !MakeOpenFolders(path.parent_path())) return false;
  if (::mkdir(path.c_str(), 0777) != 0) return errno == EEXIST && ::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
  return ::chmod(path.c_str(), 0777) == 0;
}

bool RemoveTree(const std::string& path) {
  struct stat info {};
  if (::lstat(path.c_str(), &info) != 0) return errno == ENOENT;
  if (!S_ISDIR(info.st_mode)) return ::unlink(path.c_str()) == 0;
  bool ok = true;
  if (DIR* dir = ::opendir(path.c_str())) {
    std::vector<std::string> names;
    while (const dirent* entry = ::readdir(dir)) {
      const std::string name = entry->d_name;
      if (name != "." && name != "..") names.push_back(name);
    }
    ::closedir(dir);
    for (const auto& name : names) ok = RemoveTree(path + "/" + name) && ok;
  } else {
    ok = false;
  }
  return ::rmdir(path.c_str()) == 0 && ok;
}

void RemoveStaging(const fs::path& cache_root) {
  std::vector<fs::path> staging;
  std::error_code error;
  for (fs::directory_iterator it(cache_root, error), end; !error && it != end; it.increment(error))
    if (it->path().filename().string().rfind(kStagingPrefix, 0) == 0) staging.push_back(it->path());
  for (const auto& path : staging) RemoveTree(path.string());
}

// Writes one archive's entries below stage, keeping the path rules.
class Unpacker {
 public:
  explicit Unpacker(fs::path stage) : stage_(std::move(stage)) {}
  ~Unpacker() { Close(); }

  bool Entry(const TarEntry& entry, std::string* reason) {
    if (!Close()) return Fail(reason, "cannot write " + current_);
    auto path = entry.path;
    while (path.rfind("./", 0) == 0) path.erase(0, 2);
    if (path.empty() || path == ".") return true;
    if (!SafeArchivePath(path)) return Fail(reason, "the archive holds an unsafe path: " + path);
    if (!seen_.insert(Lower(path)).second) return Fail(reason, "the archive holds a path twice: " + path);
    const auto target = stage_ / path;
    if (entry.type == '5') return MakeOpenFolders(target) || Fail(reason, "cannot create " + path);
    if (!MakeOpenFolders(target.parent_path())) return Fail(reason, "cannot create the folder of " + path);
    fd_ = ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd_ < 0 || ::fchmod(fd_, 0644) != 0) return Fail(reason, "cannot create " + path);
    current_ = path;
    return true;
  }

  bool Data(const char* data, std::size_t size) {
    while (size > 0) {
      const auto count = ::write(fd_, data, size);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) return false;
      data += count;
      size -= static_cast<std::size_t>(count);
    }
    return true;
  }

  bool Close() {
    if (fd_ < 0) return true;
    const bool ok = ::close(fd_) == 0;
    fd_ = -1;
    return ok;
  }

 private:
  fs::path stage_;
  std::set<std::string> seen_;
  int fd_ = -1;
  std::string current_;
};

}  // namespace

const std::vector<PublisherRelease>& PinnedPublisherReleases() {
  static const std::vector<PublisherRelease> releases = {
      {Publisher::kRockstar, "playden-rgschost-20261230.1.tzst",
       "3b916243e18ae113612b035cd18fa11628a98ffeb24648edf6ab151ab7014bc4",
       "6faff6d8c63f9e83f15ed2d96d4921ae99b7a4b29572a2f2ccc8a832f7a6ede1",
       {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
        "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
        "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
       2393140},
      {Publisher::kUbisoft, "playden-ubisoft-ps5-20261230.1.tzst",
       "589ad6e69765f9ebabfa67a4971f104f567c19623518c9e0f182ca2fb5765d9f",
       "c1c8ea31813c6a106cf1e1ed065dfc44b7f8cd91ef4b2e500dd19bb526e2c4b8",
       {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "uplay_r264.dll", "stage.json", "signin.html"},
       1795873},
      {Publisher::kEA, "playden-ea-ps5-20261230.1.tzst",
       "74a7b00d297217f62fd71593ee4ecc9ae52a0670877e47b53c32a6c4fe9e9822",
       "d36f6280fc2a18507446d210eb61f6456979e0e0db0d17cce08fd8f45b1972af",
       {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
       1573572},
  };
  return releases;
}

const std::vector<PublisherPackPin>& EarlierPublisherPacks() {
  static const std::vector<PublisherPackPin> pins = {
      {"20261227.1",
       {Publisher::kRockstar, "playden-rgschost-20261227.1.tzst",
        "9a70e33799687f4e0b02c34210feef2594032bc92f34bd3725ba5386b569c730",
        "478a58fe52f889740ec3d4147d71edabe5fa6ad88b5c239a9dea484996f280f0",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2393126}},
      {"20261227.1",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261227.1.tzst",
        "5fe21367ebf55152bb60be189d4da803c498fd3809a930c019543ec024665ca0",
        "dd0991c3896c3adfa5ef3e5e2f2cdf81b56bae7e5bda23e2f35adc4e56f61452",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "uplay_r264.dll", "stage.json", "signin.html"},
        1795551}},
      {"20261227.1",
       {Publisher::kEA, "playden-ea-ps5-20261227.1.tzst",
        "2f717ee503b4d308fcb11a7f6e195aa9e0834452271619d37555ccbd8b42dd78",
        "fe8998bb023e93e0d5b682fd3fbb5310554167b71036f2189e0ec587b9a526b7",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1572060}},
      {"20261219.1",
       {Publisher::kRockstar, "playden-rgschost-20261219.1.tzst",
        "7a6ec3e0808da730a77c5e4eca3f3d9e572977161f3cf0bdc8abfa182daf4f0e",
        "8957ef0190b7439067ae3374b352263c3aafd437101ef06e07f010d6daaa7213",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2392941}},
      {"20261219.1",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261219.1.tzst",
        "f9b614593be077d267c063fde2a09db6797499d82af73dbe9b9f887b7d3168ee",
        "cfce7cade924d5a8d0f659c7c56ca2c6e31ec3bcbf376a0f7f6d610a03a46c1c",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "uplay_r264.dll", "stage.json", "signin.html"},
        1797236}},
      {"20261219.1",
       {Publisher::kEA, "playden-ea-ps5-20261219.1.tzst",
        "cff26fdb009ef6fd950d0d05c03a150eda01720776ae0b9789039e6006451d44",
        "dfa64a61dd6dc7940bb47f09f3d99af86e0a99548cb2e40420b65dc4c5b07a73",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1572322}},
      {"20261214.2",
       {Publisher::kRockstar, "playden-rgschost-20261214.2.tzst",
        "6da65ef8668ee865f7e4a90f7869a4fa81d1b4264e5d0aae03c5ab7af9dd45bc",
        "88669e03f8e817d1a27c19df0505b46a91fd2fc2416a58940c1592e607909ddd",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2393105}},
      {"20261214.2",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261214.2.tzst",
        "82a3063722fabc7a794263de554d6c651859a969b8dc029d1ea8844be6272ef6",
        "12e4b4216a5edebc04176afac1e6a30c90146b18106637aa53f555610af24400",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "uplay_r264.dll", "stage.json", "signin.html"},
        1815030}},
      {"20261214.2",
       {Publisher::kEA, "playden-ea-ps5-20261214.2.tzst",
        "9290cae88b4a7f82177fde703e968d27d67ed9e70d070197905aff14900dc98c",
        "6b324b9955a4d29740d7059130986942cbed006f3fe856c2d0cde32b6c4e1ce4",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1559922}},
      {"20261213.14",
       {Publisher::kRockstar, "playden-rgschost-20261213.14.tzst",
        "cdbd1d28d72e1d2220979c40dfeb021f5d8536c4ebc5ad43535f1dc4db2e2c7a",
        "8f2841740783fc4401f4991a33fd12b3ff4ab6d2924c72323105ba39a2b977b1",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2393130}},
      {"20261213.14",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261213.14.tzst",
        "e79ddd507d9def31cb0d88f333f561ae72a180419f380d5b799cdf240ed3e5df",
        "0d68059b040f74b5691203b3e08dd89a508acd4e5c1c7b5763650a19b2634115",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "stage.json"},
        1486420}},
      {"20261213.14",
       {Publisher::kEA, "playden-ea-ps5-20261213.14.tzst",
        "41773d85ade5bd20c2d759a524c673a7d8237b7d187407f0bbd7c78bd8a547c2",
        "cbf94ff2edf8c0c213431269aae667da4effb6753710a51b2587b29ea9222f5a",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1559882}},
      {"20261213.13",
       {Publisher::kRockstar, "playden-rgschost-20261213.13.tzst",
        "e7c51f24d4dd1d6699f02dd97377acc550fed76b6d64dc2feba1c7374f9a682b",
        "bdc08e1ecad1b1d7695b98f475b3fbd3c5934bee1127fcad917d4e36e5ff9973",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2392990}},
      {"20261213.13",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261213.13.tzst",
        "cfe0b6b99603ee2775d5f775c0daffd7666f9714cee6aedda9ccfae60955067b",
        "740c676842ab16a7c9efae1db931159275855547b1feff979344a24cd914faae",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "stage.json"},
        1486429}},
      {"20261213.13",
       {Publisher::kEA, "playden-ea-ps5-20261213.13.tzst",
        "eff3e1ab983f638fb019d07bbb9364cd093f384e116adf514f36a73a20ebec34",
        "662f26dd37c5339583442ccb35e1e0fb789e8ab254806699b006229681ce977e",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1557080}},
      {"20261211.3",
       {Publisher::kRockstar, "playden-rgschost-20261211.3.tzst",
        "2a8116caa0989994397cf13a982b1e3c00b5c7457f64fababde674ae9116f414",
        "62d7c68cf8666ed17b339a3bb4f4f8f1f91e49d2f6f3bd0378b6817fef99219a",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2385412}},
      {"20261211.3",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261211.3.tzst",
        "a7c41d8f45f0604226e220f384d95c56fc8addef091279666b2c258088f70357",
        "2ea16b0fad5bad53e2781ad4f0764d259aa98ba2a3764ff338abce13142d6da1",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "stage.json"},
        1486435}},
      {"20261211.3",
       {Publisher::kEA, "playden-ea-ps5-20261211.3.tzst",
        "3647ec6633d7c7a71782cd1684b1729bdd6e5b0dcac975c9faecdf05fdb128f1",
        "e03782cb33e342931cac79438d1942f1002707d50f94017bfc97491c56cc4bd0",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1559886}},
      {"20261211.2",
       {Publisher::kRockstar, "playden-rgschost-20261211.2.tzst",
        "addf29cadd84b8162f74e9184576200d019b5509cdd48622958bb9243225f405",
        "b488a91c5cd3eb91e7b88c640b4fd27f38a26fbb32c2bd73feaa3e9a0e263cc4",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2385562}},
      {"20261211.2",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261211.2.tzst",
        "60b833bfce205865b2301dd8d2b80a7dc1d968f2a4a20d909d182118641e47dd",
        "8892756a69006817f21f244ed910985671cf55425ad88358046915e62088632b",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "stage.json"},
        1486442}},
      {"20261211.2",
       {Publisher::kEA, "playden-ea-ps5-20261211.2.tzst",
        "83b502cb30125da7bec9a6a445778c66647f15f087b129e2100c4d79a4aa454a",
        "e9b5366dc90415f9f45eef134e131c6dec27b6a7c40bd331c4e7d72fe6cf8171",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1559852}},
      {"20261208.1",
       {Publisher::kRockstar, "playden-rgschost-20261208.1.tzst",
        "2e58e3a2e73701a2627d2ba641bdf6a2a36e7900fb33cdae337c00bc1cb64379",
        "9b9dd5dfa2ae06ff89f8fab11eee5ed35aa3aaba25bd29e2532d6d11078f6d8a",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2385268}},
      {"20261208.1",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261208.1.tzst",
        "bf0afb0467ed1ce411b682de3c79b7466b11ad31f762a115d5b07022ca587a14",
        "29e89e845e319e0f7cef708be9d384a48460b079b3ae3cda7fb497ff588eedb8",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "stage.json"},
        1486389}},
      {"20261208.1",
       {Publisher::kEA, "playden-ea-ps5-20261208.1.tzst",
        "2322854f0dc9736a2af636965cca9e4c2784270262661c7b654c414d4289adaa",
        "7f3eff2af8c70dc3e8d54273814b520dc86e95befd5e2c8c17abfda0ef34b8ed",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1557121}},
      {"20261207.1",
       {Publisher::kRockstar, "playden-rgschost-20261207.1.tzst",
        "228e08a808d3bb1ccda89e5985611e8edbc5af356b9fe6a13c2123b787b8eef7",
        "87490974e88e12de349579842a7771a19a846b88eae0a2ba7f1311533ccd20b1",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll", "pdscpatch32.dll",
         "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2385373}},
      {"20261207.1",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261207.1.tzst",
        "9eeb384e34ef30890b6364c3bca9370ea406add9892bee2597b7fe1ba7030ff0",
        "628eccceebf079146e97737c4e5d68ed9ae6e8b19e678501054b2f0706627b78",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "stage.json"},
        1486431}},
      {"20261207.1",
       {Publisher::kEA, "playden-ea-ps5-20261207.1.tzst",
        "1a424d0c65df4497c74153bf44fc1a0690a107683483008183cc9a848d2ae6f7",
        "10d85fa19493772337c412337c514172d93f273c5d457cdb6a846d6d634b46d7",
        {"winhttp.dll", "x64/wintrust.dll", "stage.json", "signin.html"},
        1557190}},
      {"20261202.10",
       {Publisher::kRockstar, "playden-rgschost-20261202.10.tzst",
        "9eab0809d0ed1f779198a82879f33d554d866a2f37de78e99feb95d6123f78b6",
        "d724cb3a1e28213925182879c74be7dc2cc54fd5f9c081876136e8204ecc11d3",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll",
         "pdscpatch32.dll", "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2385399}},
      {"20261202.10",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261202.10.tzst",
        "21f5a00590bc74f5155c9de2ba934443dce9134191dca5b9ec4d828d9486dfb3",
        "d0260f625a709a100c068e0e82c5b1ef4f1124a6e083665ece12196dbe3953b8",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "uplay_r164.dll", "uplay_aux_r164.dll", "stage.json"},
        1486359}},
      {"20261202.6",
       {Publisher::kRockstar, "playden-rgschost-20261202.6.tzst",
        "a2e5dfdd4d4b9863826ef173cd6060864c7ffdbf8f86ed2585c0bfee76dff791",
        "022135860e0acda380ad089013b987a3be738b73782972ca9e8a0014c6db1dae",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll",
         "pdscpatch32.dll", "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2403745}},
      {"20261202.6",
       {Publisher::kUbisoft, "playden-ubisoft-ps5-20261202.6.tzst",
        "cd4d5a680136df5fadb93abb52e11759afc76dffdfcbf764859d2d206ae8b9f6",
        "8f8cede601810992f6a356f9668dfd58db70b8f6e4c4031845e667d0e3ad4d32",
        {"uplay_r1.dll", "ubiorbitapi_r2.dll", "stage.json"},
        788689}},
      {"20261126.1",
       {Publisher::kRockstar, "playden-rgschost-20261126.1.tzst",
        "bd0ce596e2591d60d830cd7fc3a14147d8f13f12f57c668e43143a0b7b2820ef",
        "22728be73daec005f40ea923131412558c4157a541bb72b8896b9370dd4f1e47",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll",
         "pdscpatch32.dll", "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2403676}},
      {"20261125.5",
       {Publisher::kRockstar, "playden-rgschost-20261125.5.tzst",
        "b28a25b943c02f68f935c4f3ec6a19350808d676e332c2d5789831fd0f24a153",
        "75578790bfad73926e3deec400aebb91c74a67d269873b4af27356576ecb1244",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll",
         "pdscpatch32.dll", "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2425837}},
      {"20261125.2",
       {Publisher::kRockstar, "playden-rgschost-20261125.2.tzst",
        "93055be9824727427c6add00d0d43053ff943a528d1a20023974d1e127981dcc",
        "894584584e52ea3253175d01d6e4cfe90f56699101ac5ae39708cd7ef00f7d06",
        {"pdstub-sc.exe", "pdstub-sc32.exe", "pdlaunch-sc.dll", "pdlaunch-sc32.dll", "pdlaunch-helper.exe", "pdscpatch.dll",
         "pdscpatch32.dll", "bink2w64.dll", "binkw32.dll", "SocialClubD3D12Renderer.dll", "SocialClubVulkanLayer.dll",
         "playden-signin-shim.js", "stage.json", "signin/index.html", "values-rdr2.txt"},
        2413835}},
  };
  return pins;
}

bool PublisherClaimsOnlyListedGames(Publisher publisher) { return publisher == Publisher::kUbisoft; }

const char* PublisherChoiceSetting(Publisher publisher) {
  return publisher == Publisher::kUbisoft ? "ubisoft_connect" : publisher == Publisher::kEA ? "ea_app" : "";
}

bool PublisherNeedsAccount(Publisher publisher) { return publisher != Publisher::kUbisoft; }

const PublisherRelease* PinnedPublisherRelease(Publisher publisher) {
  const auto& releases = PinnedPublisherReleases();
  const auto found = std::find_if(releases.begin(), releases.end(),
                                  [&](const PublisherRelease& release) { return release.publisher == publisher; });
  return found != releases.end() ? &*found : nullptr;
}

const char* PublisherName(Publisher publisher) {
  switch (publisher) {
    case Publisher::kRockstar: return "Rockstar";
    case Publisher::kUbisoft: return "Ubisoft";
    case Publisher::kEA: return "EA";
  }
  return "";
}

std::string PublisherTreeDigest(const std::map<std::string, std::string>& file_sha256) {
  std::string data;
  for (const auto& [name, digest] : file_sha256) {
    data += name;
    data += '\0';
    data += digest;
    data += '\0';
  }
  return HashArtifactBytes(data).value_or(std::string());
}

PublisherPackStatus CheckPublisherPack(const std::string& pack_root) {
  return CheckPublisherPack(pack_root, kPublisherPackVersion, PinnedPublisherReleases());
}

PublisherPackStatus CheckPublisherPack(const std::string& pack_root, const std::string& version,
                                       const std::vector<PublisherRelease>& releases) {
  PublisherPackStatus status;
  for (const auto& release : releases) status.verified[release.publisher] = false;
  const fs::path root(pack_root);
  const auto release_json = ReadSmall(root / version / "release.json", 64 * 1024);
  if (!release_json) {
    std::error_code error;
    for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
      const auto name = it->path().filename().string();
      if (name.empty() || name[0] == '.' || name == "cache" || !IsRegular(it->path() / "release.json")) continue;
      status.present = true;
      status.found_version = name;
      break;
    }
    status.message = status.present
        ? "Publisher pack " + status.found_version + " is installed, but this Playden needs version " + version + "."
        : "No publisher pack is installed.";
    return status;
  }
  status.present = true;
  status.version_matches = true;
  const auto parsed = json::Parse(*release_json);
  const json::Value* artifacts = parsed && parsed->is_object() ? parsed->Find("artifacts") : nullptr;
  const json::Value* trees = parsed && parsed->is_object() ? parsed->Find("tree_sha256") : nullptr;
  const json::Value* stated = parsed && parsed->is_object() ? parsed->Find("version") : nullptr;
  if (!artifacts || !artifacts->is_object() || !stated || !stated->is_string() || stated->text() != version) {
    status.message = "The publisher pack's release.json is damaged.";
    return status;
  }
  // A pack may hold only some publishers' archives (the builds page hosts the Rockstar one alone): an archive that
  // isn't there is not installed, one that doesn't match its pin is damaged.
  std::string absent, failed;
  for (const auto& release : releases) {
    if (!IsRegular(root / version / release.archive)) {
      absent += std::string(absent.empty() ? "" : ", ") + PublisherName(release.publisher);
      continue;
    }
    const auto* listed = artifacts->Find(release.archive);
    const auto* tree = trees && trees->is_object() ? trees->Find(release.archive) : nullptr;
    bool ok = listed && listed->is_string() && listed->text() == release.sha256 &&
              (!tree || (tree->is_string() && tree->text() == release.tree_sha256));
    if (ok) {
      const auto digest = HashArtifactFile(root / version / release.archive);
      ok = digest && *digest == release.sha256;
    }
    status.verified[release.publisher] = ok;
    if (!ok) failed += std::string(failed.empty() ? "" : ", ") + PublisherName(release.publisher);
  }
  status.message = "Publisher pack " + version;
  if (failed.empty() && absent.empty()) status.message += " is ready.";
  if (!failed.empty()) status.message += ": " + failed + " damaged.";
  if (!absent.empty()) status.message += (failed.empty() ? ": " : " ") + absent + " not installed.";
  return status;
}

bool PublisherSupported(const PublisherPackStatus& status, Publisher publisher) {
  const auto has = [&](Publisher p) {
    const auto found = status.verified.find(p);
    return found != status.verified.end() && found->second;
  };
  return status.version_matches && has(publisher);
}

bool PreparePublisherRelease(const std::string& pack_root, const std::string& cache_root,
                             const PublisherRelease& release, std::string* directory, std::string* reason) {
  return PreparePublisherRelease(pack_root, kPublisherPackVersion, cache_root, release, directory, reason);
}

bool PreparePublisherRelease(const std::string& pack_root, const std::string& version, const std::string& cache_root,
                             const PublisherRelease& release, std::string* directory, std::string* reason) {
  const auto archive = fs::path(pack_root) / version / release.archive;
  const auto target = fs::path(cache_root) / Stem(release.archive);
  const auto digest = HashArtifactFile(archive);
  if (!digest || *digest != release.sha256)
    return Fail(reason, std::string(PublisherName(release.publisher)) + " archive is missing or damaged.");
  if (PublisherCacheValid(target.string(), release)) {
    *directory = target.string();
    return true;
  }
  if (!MakeOpenFolders(cache_root)) return Fail(reason, "cannot create the publisher cache");
  RemoveStaging(cache_root);
  const auto stage = fs::path(cache_root) / (kStagingPrefix + Stem(release.archive));
  if (!MakeOpenFolders(stage)) return Fail(reason, "cannot create the publisher cache");
  std::error_code error;
  const auto abandon = [&](std::string text) {
    RemoveTree(stage.string());
    return Fail(reason, std::move(text));
  };

  Unpacker unpacker(stage);
  std::string why;
  const bool read = ReadTzst(
      archive.string(), [&](const TarEntry& entry) { return unpacker.Entry(entry, &why); },
      [&](const char* data, std::size_t size) { return unpacker.Data(data, size); }, &why);
  if (!read || !unpacker.Close()) return abandon(why.empty() ? "cannot unpack " + release.archive : why);

  // Required files at the root.
  if (!std::all_of(release.required.begin(), release.required.end(),
                   [&](const std::string& name) { return IsRegular(stage / name); }))
    return abandon(release.archive + " is incomplete.");
  std::map<std::string, std::string> digests;
  if (!Digests(stage, &digests)) return abandon("cannot read the unpacked " + release.archive);
  if (PublisherTreeDigest(digests) != release.tree_sha256)
    return abandon(release.archive + " does not hold the pinned files.");
  std::string files = "{";
  for (const auto& [name, sha] : digests)
    files += std::string(files.size() > 1 ? "," : "") + "\"" + JsonEscape(name) + "\":\"" + sha + "\"";
  files += "}";
  if (!WriteSmall(stage / kFilesMarker, files) || !WriteSmall(stage / kReleaseMarker, release.sha256))
    return abandon("cannot record the publisher cache");
  if (!RemoveTree(target.string())) return abandon("cannot replace the publisher cache");
  fs::rename(stage, target, error);
  if (error) return abandon("cannot finish the publisher cache");
  if (!PublisherCacheValid(target.string(), release)) return Fail(reason, "the publisher cache did not verify");
  *directory = target.string();
  return true;
}

bool PrepareEarlierPublisherRelease(const std::string& pack_root, const std::string& cache_root, Publisher publisher,
                                    const std::vector<PublisherPackPin>& pins, std::string* version,
                                    std::string* directory) {
  for (const auto& pin : pins) {
    if (pin.release.publisher != publisher) continue;
    const auto cached = fs::path(cache_root) / Stem(pin.release.archive);
    std::string reason;
    if (PublisherCacheValid(cached.string(), pin.release) ||
        (IsRegular(fs::path(pack_root) / pin.version / pin.release.archive) &&
         PreparePublisherRelease(pack_root, pin.version, cache_root, pin.release, directory, &reason))) {
      *version = pin.version;
      *directory = cached.string();
      return true;
    }
  }
  return false;
}

bool PublisherCacheValid(const std::string& directory, const PublisherRelease& release) {
  const fs::path root(directory);
  const auto marker = ReadSmall(root / kReleaseMarker, 128);
  if (!marker || *marker != release.sha256) return false;
  const auto recorded_text = ReadSmall(root / kFilesMarker, kMaxMarkerBytes);
  if (!recorded_text) return false;
  json::Limits limits;
  limits.max_bytes = kMaxMarkerBytes;
  limits.max_values = 200000;
  const auto parsed = json::Parse(*recorded_text, limits);
  if (!parsed || !parsed->is_object()) return false;
  std::map<std::string, std::string> recorded;
  for (const auto& [name, value] : parsed->object()) {
    if (!value.is_string()) return false;
    recorded[name] = value.text();
  }
  for (const auto& name : release.required)
    if (!recorded.count(name)) return false;
  std::map<std::string, std::string> actual;
  return Digests(root, &actual) && actual == recorded && PublisherTreeDigest(actual) == release.tree_sha256;
}

}  // namespace playden::runtime
