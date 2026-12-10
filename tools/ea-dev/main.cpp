// SPDX-License-Identifier: GPL-3.0-or-later
// playden-ea-dev: EA app store host probe using Playden's own C++ client. Not shipped.
//
// The sign-in is the EA publisher account's (runtime/publisher_account.h): the same exchange, file and refresh as
// Settings › Accounts › Publishers › EA, with the EA publisher pack's stage.json (--pack, the unpacked archive).
//
//   playden-ea-dev --pack <dir> --data <folder> sign-in      prints EA's sign-in steps, reads what EA shows on stdin,
//                                                            trades it for tokens and saves the account (0600)
//   playden-ea-dev --pack <dir> --data <folder> refresh      renews the saved sign-in with the pack's recipe
//   playden-ea-dev --pack <dir> --data <folder> owned        the account's PC games, with each one's catalog
//                                                            definition (content ID, folder, program, version)
//   playden-ea-dev --pack <dir> --data <folder> builds <offer_id>
//   playden-ea-dev --pack <dir> --data <folder> zip <offer_id> [build_id]
//                                                            reads the build's ZIP directory (range requests): files,
//                                                            sizes, methods, and the installer data's content IDs
//   playden-ea-dev --pack <dir> --data <folder> entry <offer_id> <path> [build_id]
//                                                            downloads one file of the build and checks its CRC-32
//   playden-ea-dev --pack <dir> --data <folder> languages <offer_id>
//                                                            the build's languages and what each one installs
//   playden-ea-dev --pack <dir> --data <folder> install <offer_id> <folder> [language]
//                                                            installs the live build with EaInstaller; Ctrl-C or
//                                                            --stop-after <MB> stops it, and running it again resumes
//   playden-ea-dev --pack <dir> --data <folder> runner-install <offer_id> <folder> [language]
//                                                            the same through stores::EaInstallRunner, as Playden's
//                                                            install service runs it: the record is written at the end
//   playden-ea-dev check <folder>                            reads every installed file back against the plan's CRC-32
//   --list (zip) prints every entry; --out <file> (entry) saves the file
//   playden-ea-dev --pack <dir> --data <folder> sign-out
//
// Output never prints tokens, account IDs or download addresses.

#include "ea/api.h"
#include "ea/install_manifest.h"
#include "ea/installer.h"
#include "installs/install_record.h"
#include "stores/ea_install.h"
#include "ea/zip.h"
#include "homebrew/publisher_refresh_fetch.hpp"
#include "runtime/publisher_account.h"
#include "runtime/publisher_manifest.h"
#include "steam/secret.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include <csignal>
#include <fstream>
#include <sstream>

#include <sys/statvfs.h>
#include <unistd.h>

#include "miniz.h"

#ifndef PLAYDEN_EA_DEV_CA_BUNDLE
#define PLAYDEN_EA_DEV_CA_BUNDLE ""
#endif

namespace {
using namespace playden;

constexpr runtime::Publisher kEA = runtime::Publisher::kEA;
constexpr std::uint64_t kRangeBytes = 8ull * 1024 * 1024;

int Usage() {
  std::fputs(
      "usage: playden-ea-dev [--ca <file>] --pack <dir> --data <folder> <command> [arguments]\n"
      "  sign-in | refresh | owned | sign-out\n"
      "  builds <offer_id> | zip <offer_id> [build_id] | entry <offer_id> <path> [build_id]\n"
      "  languages <offer_id> | url-life <offer_id> <minutes> <step>\n"
      "  install <offer_id> <folder> [language] [--stop-after <MB>] | runner-install <offer_id> <folder> [language]\n"
      "  check <folder>\n",
      stderr);
  return 2;
}

std::uint64_t UnixNow() { return static_cast<std::uint64_t>(std::time(nullptr)); }

struct Context {
  std::string ca;
  std::string data;
  runtime::PublisherStageManifest manifest;
  ea::Transport transport;
  std::atomic<bool> cancel{false};
  std::string out;  // entry: where to save the file (--out)
  bool list = false;  // zip: print every entry (--list)
  std::uint64_t stop_after_mb = 0;  // install: stop once this many MB more are on the drive (--stop-after)
};

std::atomic<bool>* g_cancel = nullptr;
extern "C" void OnInterrupt(int) {
  if (g_cancel) g_cancel->store(true);
}

bool AccessToken(const Context& c, std::string* token) {
  std::string value, reason;
  if (!runtime::PublisherStageValue(c.data, kEA, c.manifest.account, &value, &reason)) {
    std::fprintf(stderr, "no EA sign-in: %s (run sign-in)\n", reason.c_str());
    return false;
  }
  *token = value.substr(0, value.find('\n'));
  steam::ZeroizeSecret(value);
  return !token->empty();
}

// One GraphQL call with the saved sign-in; on 401, renews it once and asks again.
ea::CallResult Call(Context& c, const std::string& body) {
  std::string token;
  if (!AccessToken(c, &token)) return {};
  auto result = ea::CallServiceLayer(c.transport, token, body, c.cancel);
  steam::ZeroizeSecret(token);
  if (result.status != ea::ApiStatus::kUnauthorized || !c.manifest.refresh) return result;
  std::fputs("access token refused: renewing the sign-in\n", stderr);
  const auto outcome = runtime::RefreshPublisherAccount(c.data, kEA, c.manifest.account, *c.manifest.refresh,
                                                        homebrew::PublisherRefreshFetch(c.ca), UnixNow());
  if (outcome.result != runtime::PublisherRefreshResult::kRefreshed) {
    std::fprintf(stderr, "refresh: %s (%s)\n", runtime::PublisherRefreshResultName(outcome.result),
                 outcome.reason.c_str());
    return result;
  }
  if (!AccessToken(c, &token)) return {};
  result = ea::CallServiceLayer(c.transport, token, body, c.cancel);
  steam::ZeroizeSecret(token);
  return result;
}

bool Report(const char* step, const ea::CallResult& call, ea::ApiStatus parsed) {
  if (call.status != ea::ApiStatus::kOk) {
    std::fprintf(stderr, "%s: %s (HTTP %ld)\n", step, ea::ApiStatusName(call.status), call.http_status);
    if (!call.body.empty() && call.body.size() < 4096) std::fprintf(stderr, "%s\n", call.body.c_str());
    return false;
  }
  if (parsed != ea::ApiStatus::kOk) {
    std::fprintf(stderr, "%s: answer %s\n", step, ea::ApiStatusName(parsed));
    // GraphQL errors name the field EA refused; a malformed answer may hold the account's data, so it isn't printed.
    if (parsed == ea::ApiStatus::kGraphql && call.body.size() < 4096) std::fprintf(stderr, "%s\n", call.body.c_str());
    return false;
  }
  return true;
}

int SignIn(Context& c) {
  if (!c.manifest.signin_exchange) {
    std::fputs("the pack has no EA sign-in exchange\n", stderr);
    return 1;
  }
  std::fputs(
      "1. Sign in to EA in a browser: https://myaccount.ea.com/\n"
      "2. In the same browser, open:\n"
      "   https://accounts.ea.com/connect/auth?client_id=ORIGIN_JS_SDK&response_type=token&redirect_uri=nucleus:rest"
      "&prompt=none\n"
      "3. Paste the whole page it shows (it starts with {\"access_token\"), then press Ctrl-D:\n",
      stderr);
  std::string paste((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
  std::string blob = paste;
  if (runtime::PublisherSignInNeedsExchange(paste, c.manifest)) {
    auto exchange = runtime::ExchangePublisherSignIn(paste, *c.manifest.signin_exchange, c.manifest.account,
                                                     homebrew::PublisherRefreshFetch(c.ca));
    steam::ZeroizeSecret(paste);
    steam::ZeroizeSecret(blob);
    std::fprintf(stderr, "exchange: %s\n", exchange.log.c_str());
    if (!exchange.ok) {
      std::fprintf(stderr, "%s\n", exchange.message.c_str());
      return 1;
    }
    blob = std::move(exchange.blob);
  }
  std::filesystem::create_directories(c.data);
  std::string display, reason;
  const bool ok = runtime::AcceptPublisherCredential(c.data, kEA, blob, c.manifest.account, UnixNow(), &display,
                                                     &reason);
  steam::ZeroizeSecret(blob);
  steam::ZeroizeSecret(paste);
  if (!ok) {
    std::fprintf(stderr, "sign-in refused: %s\n", reason.c_str());
    return 1;
  }
  std::printf("signed in%s\n", display.empty() ? "" : " (account name saved)");
  return 0;
}

int Refresh(Context& c) {
  if (!c.manifest.refresh) return std::fputs("the pack has no refresh recipe\n", stderr), 1;
  const auto outcome = runtime::RefreshPublisherAccount(c.data, kEA, c.manifest.account, *c.manifest.refresh,
                                                        homebrew::PublisherRefreshFetch(c.ca), UnixNow());
  std::printf("refresh: %s HTTP %ld %s\n", runtime::PublisherRefreshResultName(outcome.result), outcome.status,
              outcome.reason.c_str());
  return outcome.result == runtime::PublisherRefreshResult::kRefreshed ? 0 : 1;
}

int Owned(Context& c) {
  std::vector<ea::OwnedProduct> owned;
  std::string next;
  for (int page = 0; page < 50; ++page) {
    const auto call = Call(c, ea::OwnedGamesBody(next));
    const auto parsed = ea::ParseOwnedGames(call.body);
    if (!Report("owned games", call, parsed.status)) return 1;
    owned.insert(owned.end(), parsed.items.begin(), parsed.items.end());
    if (parsed.next.empty() || parsed.items.empty()) break;
    next = parsed.next;
  }
  std::map<std::string, ea::LegacyOffer> offers;
  for (std::size_t at = 0; at < owned.size(); at += ea::kMaxOffersPerCall) {
    std::vector<std::string> ids;
    for (std::size_t i = at; i < std::min(owned.size(), at + ea::kMaxOffersPerCall); ++i)
      ids.push_back(owned[i].offer_id);
    const auto call = Call(c, ea::LegacyOffersBody(ids));
    const auto parsed = ea::ParseLegacyOffers(call.body);
    if (!Report("catalog definitions", call, parsed.status)) return 1;
    for (auto& offer : parsed.offers) offers[offer.offer_id] = std::move(offer);
  }
  std::printf("%zu games\n", owned.size());
  for (const auto& product : owned) {
    std::printf("%s  %s  [%s%s]\n", product.offer_id.c_str(), product.name.c_str(), product.status.c_str(),
                product.downloadable ? "" : ", not downloadable");
    const auto found = offers.find(product.offer_id);
    if (found == offers.end()) {
      std::puts("    no catalog definition");
      continue;
    }
    const auto& offer = found->second;
    std::printf("    content %s  folder %s  program %s  platform %s  package %s  arch %s\n", offer.content_id.c_str(),
                offer.installation_directory.c_str(), ea::InstallRelativePath(offer.execute_path_override).c_str(),
                offer.software_platform.c_str(), offer.download_package_type.c_str(),
                offer.processor_architecture.c_str());
    for (const auto& build : offer.downloads)
      std::printf("    download %s version %s game %s\n", build.download_type.c_str(), build.version.c_str(),
                  build.game_version.c_str());
  }
  return 0;
}

int Builds(Context& c, const std::string& offer_id) {
  const auto call = Call(c, ea::AvailableBuildsBody(offer_id));
  const auto parsed = ea::ParseAvailableBuilds(call.body);
  if (!Report("builds", call, parsed.status)) return 1;
  for (const auto& build : parsed.builds)
    std::printf("%s  %s  game %s  live %s\n", build.build_id.c_str(), build.download_type.c_str(),
                build.game_version.c_str(), build.live_date.c_str());
  return 0;
}

bool DownloadUrl(Context& c, const std::string& offer_id, const std::string& build_id, std::string* url) {
  const auto call = Call(c, ea::DownloadUrlBody(offer_id, build_id));
  auto parsed = ea::ParseDownloadUrl(call.body);
  if (!Report("download address", call, parsed.status)) return false;
  *url = std::move(parsed.url);
  return true;
}

// GET bytes [offset, offset + size) of the build; reads the file's size from Content-Range.
bool Range(Context& c, const std::string& url, std::uint64_t offset, std::uint64_t size, std::string* out,
           std::uint64_t* file_size) {
  steam::HttpRequest request;
  request.url = url;
  request.headers.emplace_back("Range", "bytes=" + std::to_string(offset) + "-" + std::to_string(offset + size - 1));
  request.timeout_ms = 120'000;
  request.connect_timeout_ms = 15'000;
  request.max_response_bytes = static_cast<std::size_t>(size) + 1024;
  const auto response = c.transport(request, c.cancel);
  if (!response.ok() || response.status_code != 206) {
    std::fprintf(stderr, "range request: %s HTTP %ld\n", steam::HttpFailureName(response).c_str(),
                 response.status_code);
    return false;
  }
  if (file_size) {
    *file_size = 0;
    for (const auto& [name, value] : response.headers) {
      std::string lower = name;
      std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return std::tolower(ch); });
      const auto slash = value.rfind('/');
      if (lower == "content-range" && slash != std::string::npos)
        *file_size = std::strtoull(value.c_str() + slash + 1, nullptr, 10);
    }
  }
  if (response.body.size() != size) {
    std::fprintf(stderr, "range request: %zu bytes for %" PRIu64 "\n", response.body.size(), size);
    return false;
  }
  out->assign(response.body.begin(), response.body.end());
  return true;
}

bool ReadDirectory(Context& c, const std::string& url, ea::ZipDirectoryLocation* location,
                   std::vector<ea::ZipEntry>* entries, std::uint64_t* file_size) {
  std::string probe;
  if (!Range(c, url, 0, 1, &probe, file_size) || *file_size == 0) {
    std::fputs("no file size from the CDN\n", stderr);
    return false;
  }
  const std::uint64_t tail_size = std::min<std::uint64_t>(*file_size, ea::kZipTailBytes);
  std::string tail, directory, reason;
  if (!Range(c, url, *file_size - tail_size, tail_size, &tail, nullptr)) return false;
  if (!ea::LocateZipDirectory(tail, *file_size, location, &reason)) {
    std::fprintf(stderr, "zip: %s\n", reason.c_str());
    return false;
  }
  if (!Range(c, url, location->offset, location->size, &directory, nullptr)) return false;
  if (!ea::ParseZipDirectory(directory, *location, entries, &reason)) {
    std::fprintf(stderr, "zip: %s\n", reason.c_str());
    return false;
  }
  return true;
}

// Reads one entry through ZipEntryReader; `content` (optional) receives what it inflates.
bool ReadEntry(Context& c, const std::string& url, const ea::ZipEntry& entry, std::uint64_t limit,
               std::string* content) {
  std::string header, reason;
  if (!Range(c, url, entry.local_header_offset, ea::kZipLocalHeaderBytes, &header, nullptr)) return false;
  std::uint64_t data = 0;
  if (!ea::ZipEntryDataOffset(header, entry, limit, &data, &reason)) {
    std::fprintf(stderr, "zip: %s\n", reason.c_str());
    return false;
  }
  ea::ZipEntryReader reader(entry);
  const auto sink = [&](const std::uint8_t* bytes, std::size_t size) {
    if (content) content->append(reinterpret_cast<const char*>(bytes), size);
    return true;
  };
  for (std::uint64_t at = 0; at < entry.compressed_size; at += kRangeBytes) {
    const std::uint64_t size = std::min(kRangeBytes, entry.compressed_size - at);
    std::string piece;
    if (!Range(c, url, data + at, size, &piece, nullptr)) return false;
    const auto status = reader.Feed(reinterpret_cast<const std::uint8_t*>(piece.data()), piece.size(), sink);
    if (status != ea::ZipEntryReader::Status::kOk) {
      std::fprintf(stderr, "entry: %s\n", ea::ZipEntryStatusName(status));
      return false;
    }
  }
  const auto status = reader.Finish();
  if (status != ea::ZipEntryReader::Status::kOk) {
    std::fprintf(stderr, "entry: %s\n", ea::ZipEntryStatusName(status));
    return false;
  }
  return true;
}

const ea::ZipEntry* FindEntry(const std::vector<ea::ZipEntry>& entries, std::string_view path) {
  for (const auto& entry : entries) {
    if (entry.path.size() != path.size()) continue;
    bool same = true;
    for (std::size_t i = 0; i < path.size() && same; ++i)
      same = std::tolower(static_cast<unsigned char>(entry.path[i])) ==
             std::tolower(static_cast<unsigned char>(path[i]));
    if (same) return &entry;
  }
  return nullptr;
}

// The address's host and query keys, never their values (expiry fields are shown: they aren't secrets).
void PrintUrlShape(const std::string& url) {
  const auto host_start = url.find("://") + 3;
  const auto path = url.find_first_of("/?", host_start);
  std::printf("cdn host %s", url.substr(host_start, path - host_start).c_str());
  const auto query = url.find('?');
  if (query == std::string::npos) return (void)std::puts(", no query");
  std::printf(", query keys:");
  for (std::size_t at = query + 1; at < url.size();) {
    const auto end = std::min(url.find('&', at), url.size());
    const auto eq = url.find('=', at);
    const auto key = url.substr(at, std::min(eq, end) - at);
    std::string lower = key;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return std::tolower(ch); });
    const bool time = lower.find("expire") != std::string::npos || lower == "exp" || lower.find("date") != std::string::npos ||
                      lower.find("time") != std::string::npos;
    std::printf(" %s%s", key.c_str(), time && eq < end ? ("=" + url.substr(eq + 1, end - eq - 1)).c_str() : "");
    if (eq < end) {
      // An Akamai token starts with its expiry ("1796...._<signature>"): the leading digits only.
      std::size_t digits = eq + 1;
      while (digits < end && std::isdigit(static_cast<unsigned char>(url[digits]))) ++digits;
      if (digits - eq - 1 >= 9) std::printf(" (starts %s, %zu chars)", url.substr(eq + 1, digits - eq - 1).c_str(), end - eq - 1);
    }
    at = end + 1;
  }
  std::puts("");
}

int Zip(Context& c, const std::string& offer_id, const std::string& build_id) {
  std::string url;
  if (!DownloadUrl(c, offer_id, build_id, &url)) return 1;
  PrintUrlShape(url);
  ea::ZipDirectoryLocation location;
  std::vector<ea::ZipEntry> entries;
  std::uint64_t file_size = 0;
  const bool read = ReadDirectory(c, url, &location, &entries, &file_size);
  if (!read) return steam::ZeroizeSecret(url), 1;
  std::uint64_t files = 0, folders = 0, stored = 0, size = 0, compressed = 0;
  std::map<std::string, std::uint64_t> tops;
  for (const auto& entry : entries) {
    if (entry.directory()) {
      ++folders;
      continue;
    }
    ++files;
    if (entry.method == ea::ZipMethod::kStored) ++stored;
    size += entry.size;
    compressed += entry.compressed_size;
    tops[entry.path.substr(0, entry.path.find('/'))] += entry.size;
  }
  std::printf("zip %" PRIu64 " bytes, %s, directory %" PRIu64 " bytes at %" PRIu64 "\n", file_size,
              location.zip64 ? "zip64" : "zip32", location.size, location.offset);
  std::printf("%" PRIu64 " files (%" PRIu64 " stored), %" PRIu64 " folders, %" PRIu64 " bytes installed, %" PRIu64
              " compressed\n",
              files, stored, folders, size, compressed);
  if (c.list)
    for (const auto& entry : entries)
      std::printf("  %s %" PRIu64 " %" PRIu64 " %08x %s\n", entry.method == ea::ZipMethod::kDeflate ? "D" : "S",
                  entry.size, entry.compressed_size, entry.crc32, entry.path.c_str());
  for (const auto& [top, bytes] : tops) std::printf("  %-40s %" PRIu64 "\n", top.c_str(), bytes);
  if (const auto* installer = FindEntry(entries, "__Installer/installerdata.xml")) {
    std::string xml;
    if (ReadEntry(c, url, *installer, location.offset, &xml)) {
      std::printf("installerdata.xml: %zu bytes, CRC ok\n", xml.size());
      for (std::size_t at = xml.find("<contentID>"); at != std::string::npos; at = xml.find("<contentID>", at + 1)) {
        const auto end = xml.find("</contentID>", at);
        if (end != std::string::npos) std::printf("  contentID %s\n", xml.substr(at + 11, end - at - 11).c_str());
      }
      for (const char* tag : {"<gameVersion version=\"", "<filePath>"}) {
        for (std::size_t at = xml.find(tag); at != std::string::npos; at = xml.find(tag, at + 1)) {
          const auto start = at + std::strlen(tag);
          const auto end = xml.find_first_of("\"<", start);
          if (end != std::string::npos) std::printf("  %s%s\n", tag + 1, xml.substr(start, end - start).c_str());
        }
      }
    }
  } else {
    std::puts("no __Installer/installerdata.xml");
  }
  steam::ZeroizeSecret(url);
  return 0;
}

// How long a download address keeps working: a 1-byte range request every `step` minutes, up to `minutes`.
int UrlLife(Context& c, const std::string& offer_id, int minutes, int step) {
  std::string url;
  if (!DownloadUrl(c, offer_id, {}, &url)) return 1;
  const auto start = std::time(nullptr);
  for (int waited = 0;; waited += step) {
    std::string byte;
    std::uint64_t size = 0;
    const bool ok = Range(c, url, 0, 1, &byte, &size);
    std::printf("after %d min: %s\n", waited, ok ? "ok" : "refused");
    std::fflush(stdout);
    if (!ok || waited + step > minutes) break;
    while (std::time(nullptr) < start + static_cast<std::time_t>(waited + step) * 60) ::sleep(5);
  }
  steam::ZeroizeSecret(url);
  return 0;
}

// The build's languages and what each one installs, from its installerdata.xml.
int Languages(Context& c, const std::string& offer_id) {
  std::string url;
  if (!DownloadUrl(c, offer_id, {}, &url)) return 1;
  ea::ZipDirectoryLocation location;
  std::vector<ea::ZipEntry> entries;
  std::uint64_t file_size = 0;
  int code = 1;
  std::string xml, reason;
  ea::InstallManifest manifest;
  const auto* installer = ReadDirectory(c, url, &location, &entries, &file_size)
                              ? FindEntry(entries, "__Installer/installerdata.xml")
                              : nullptr;
  if (!installer) {
    std::fputs("no installerdata.xml\n", stderr);
  } else if (!ReadEntry(c, url, *installer, location.offset, &xml)) {
  } else if (!ea::ParseInstallManifest(xml, &manifest, &reason)) {
    std::fprintf(stderr, "manifest: %s\n", reason.c_str());
  } else {
    code = 0;
    std::printf("%s manifest, version %s, %zu locales, %zu launchers, program %s, uninstall %s\n",
                manifest.format == ea::InstallManifest::Format::kDiP ? "DiP" : "older", manifest.version.c_str(),
                manifest.locales.size(), manifest.launchers.size(), ea::LaunchPath(manifest).c_str(),
                manifest.uninstall_guid.empty() ? "none" : "named");
    for (const auto& launcher : manifest.launchers)
      std::printf("  launcher %s%s key %s value %s\n", launcher.path.c_str(), launcher.trial ? " (trial)" : "",
                  launcher.registry_key.c_str(), launcher.registry_value.c_str());
    std::uint64_t all = 0;
    for (const auto& entry : entries) all += entry.directory() ? 0 : entry.size;
    std::printf("  every file: %" PRIu64 "\n", all);
    for (const auto& language : ea::ManifestLanguages(manifest)) {
      const auto locale = ea::ChooseLocale(manifest, language);
      const ea::InstallSelection selector(manifest, locale);
      std::uint64_t bytes = 0, files = 0;
      for (const auto& entry : entries)
        if (!entry.directory() && selector.Installs(entry.path)) bytes += entry.size, ++files;
      std::printf("  %-12s %-6s %" PRIu64 " bytes, %" PRIu64 " files, title %s\n", language.c_str(), locale.c_str(),
                  bytes, files, ea::TitleFor(manifest, locale).c_str());
    }
  }
  steam::ZeroizeSecret(url);
  return code;
}

int Entry(Context& c, const std::string& offer_id, const std::string& path, const std::string& build_id) {
  std::string url;
  if (!DownloadUrl(c, offer_id, build_id, &url)) return 1;
  ea::ZipDirectoryLocation location;
  std::vector<ea::ZipEntry> entries;
  std::uint64_t file_size = 0;
  int code = 1;
  if (ReadDirectory(c, url, &location, &entries, &file_size)) {
    if (const auto* entry = FindEntry(entries, path)) {
      std::string content;
      if (ReadEntry(c, url, *entry, location.offset, c.out.empty() ? nullptr : &content)) {
        if (!c.out.empty()) {
          std::FILE* f = std::fopen(c.out.c_str(), "wb");
          const bool saved = f && std::fwrite(content.data(), 1, content.size(), f) == content.size();
          if (f) std::fclose(f);
          if (!saved) {
            std::fprintf(stderr, "can't write %s\n", c.out.c_str());
            steam::ZeroizeSecret(url);
            return 1;
          }
        }
        std::printf("%s: %" PRIu64 " bytes (%" PRIu64 " compressed, %s), CRC-32 %08x ok\n", entry->path.c_str(),
                    entry->size, entry->compressed_size,
                    entry->method == ea::ZipMethod::kDeflate ? "deflate" : "stored", entry->crc32);
        code = 0;
      }
    } else {
      std::fprintf(stderr, "no %s in the build\n", path.c_str());
    }
  }
  steam::ZeroizeSecret(url);
  return code;
}

// The live build's address: availableBuilds names the builds, downloadUrl signs one.
ea::EaInstaller::Link InstallLink(Context& c, const std::string& offer_id, const std::string& build_id) {
  using Status = ea::EaInstaller::Link::Status;
  const auto status_of = [](ea::ApiStatus api) {
    switch (api) {
      case ea::ApiStatus::kNetwork: return Status::kNetwork;
      case ea::ApiStatus::kUnauthorized: return Status::kSignedOut;
      default: return Status::kProtocol;
    }
  };
  ea::EaInstaller::Link link;
  const auto call = Call(c, ea::AvailableBuildsBody(offer_id));
  const auto builds = ea::ParseAvailableBuilds(call.body);
  if (call.status != ea::ApiStatus::kOk || builds.status != ea::ApiStatus::kOk) {
    link.status = status_of(call.status != ea::ApiStatus::kOk ? call.status : builds.status);
    return link;
  }
  const ea::AvailableBuild* chosen = nullptr;
  for (const auto& build : builds.builds) {
    if (!build_id.empty() ? build.build_id == build_id : build.download_type == "LIVE") {
      chosen = &build;
      break;
    }
  }
  if (!chosen) {
    link.status = Status::kNoBuild;
    return link;
  }
  const auto url_call = Call(c, ea::DownloadUrlBody(offer_id, chosen->build_id));
  auto url = ea::ParseDownloadUrl(url_call.body);
  if (url_call.status != ea::ApiStatus::kOk || url.status != ea::ApiStatus::kOk) {
    link.status = status_of(url_call.status != ea::ApiStatus::kOk ? url_call.status : url.status);
    return link;
  }
  link.status = Status::kOk;
  link.url = std::move(url.url);
  link.build_id = chosen->build_id;
  link.version = chosen->game_version;
  return link;
}

int Install(Context& c, const std::string& offer_id, const std::string& folder, const std::string& language) {
  ea::EaInstaller::Hooks hooks;
  hooks.make_transport = [&c] { return ea::ClientTransport(c.ca); };
  hooks.link = [&](const std::string& build_id, const std::atomic<bool>&) {
    return InstallLink(c, offer_id, build_id);
  };
  hooks.free_bytes = [](const std::string& path) -> std::optional<std::uint64_t> {
    struct statvfs fs {};
    if (::statvfs(path.c_str(), &fs) != 0) return std::nullopt;
    return static_cast<std::uint64_t>(fs.f_bavail) * fs.f_frsize;
  };
  hooks.log = [](const std::string& line) { std::fprintf(stderr, "%s\n", line.c_str()); };
  g_cancel = &c.cancel;
  std::signal(SIGINT, OnInterrupt);
  ea::EaInstaller installer(std::move(hooks));
  const auto start = std::time(nullptr);
  std::time_t last_print = 0;
  std::uint64_t stop_at = 0;
  const auto outcome = installer.Run({folder, language}, c.cancel, [&](const ea::EaInstaller::Progress& p) {
    if (c.stop_after_mb && stop_at == 0) stop_at = p.done + c.stop_after_mb * 1024 * 1024;
    if (stop_at && p.done >= stop_at) c.cancel.store(true);
    const auto now = std::time(nullptr);
    if (now - last_print < 5 && p.done != p.total) return;
    last_print = now;
    const auto seconds = std::max<std::time_t>(1, now - start);
    std::printf("%" PRIu64 " / %" PRIu64 " MB (%" PRIu64 " MB kept)  %.1f MB/s\n", p.done >> 20, p.total >> 20,
                p.held >> 20, static_cast<double>(p.done - p.held) / 1048576.0 / static_cast<double>(seconds));
    std::fflush(stdout);
  });
  std::printf("result %s  build %s  version %s  locale %s (%s)  %zu files  %" PRIu64 " MB installed, %" PRIu64
              " MB downloaded from the ZIP\n",
              ea::EaInstallErrorName(outcome.error), outcome.build_id.c_str(), outcome.version.c_str(),
              outcome.locale.c_str(), outcome.language.c_str(), outcome.files, outcome.install_bytes >> 20,
              outcome.download_bytes >> 20);
  const auto& s = outcome.stats;
  std::printf("requests %d  retries %d  links %d  resumed %d  redone %d  kept %d  parallel %d  %lld s\n", s.requests,
              s.retries, s.link_fetches, s.resumed_files, s.redone_files, s.kept_files, s.parallel,
              static_cast<long long>(std::time(nullptr) - start));
  return outcome.error == ea::EaInstaller::Outcome::Error::kNone ? 0 : 3;
}

// As Install, through the install service's runner: the account's token (renewed by the pack's recipe when EA refuses
// it), the offer's program from EA's catalog, and the install record at the end.
int RunnerInstall(Context& c, const std::string& offer_id, const std::string& folder, const std::string& language) {
  const auto catalog = Call(c, ea::LegacyOffersBody({offer_id}));
  const auto offers = ea::ParseLegacyOffers(catalog.body);
  if (!Report("catalog", catalog, offers.status) || offers.offers.empty()) return 1;
  const stores::EaGameOffer offer{offer_id, ea::InstallRelativePath(offers.offers[0].execute_path_override),
                                  offers.offers[0].execute_parameters};
  const auto value = EaValueFromContentId(offers.offers[0].content_id);
  if (!value) {
    std::fputs("no game key for this offer's content ID\n", stderr);
    return 1;
  }
  stores::EaInstallRunner runner(
      [&c](bool renew, const std::atomic<bool>&) {
        stores::EaAccessToken token;
        if (renew && c.manifest.refresh)
          runtime::RefreshPublisherAccount(c.data, kEA, c.manifest.account, *c.manifest.refresh,
                                           homebrew::PublisherRefreshFetch(c.ca), UnixNow());
        token.status = AccessToken(c, &token.token) ? stores::EaAccessToken::Status::kOk
                                                     : stores::EaAccessToken::Status::kSignedOut;
        token.account = 1;
        return token;
      },
      [offer](const std::string&) { return std::vector<stores::EaGameOffer>{offer}; },
      [&c] { return ea::ClientTransport(c.ca); }, [] { return std::string("english"); },
      [](const std::string& line) { std::fprintf(stderr, "%s\n", line.c_str()); });
  g_cancel = &c.cancel;
  std::signal(SIGINT, OnInterrupt);
  installs::InstallOptions options;
  options.language = language;
  const auto start = std::time(nullptr);
  std::time_t last_print = 0;
  const auto result = runner.Install(GameId::Ea(*value), folder, options, c.cancel,
                                     [&](std::uint64_t done, std::uint64_t total, std::uint64_t) {
                                       const auto now = std::time(nullptr);
                                       if (now - last_print < 5 && done != total) return;
                                       last_print = now;
                                       std::printf("%" PRIu64 " / %" PRIu64 " MB\n", done >> 20, total >> 20);
                                       std::fflush(stdout);
                                     },
                                     {});
  std::printf("ok %d canceled %d retry_later %d waiting \"%s\" failure \"%s\" %lld s\n", result.ok, result.canceled,
              result.retry_later, result.waiting.c_str(), result.failure.c_str(),
              static_cast<long long>(std::time(nullptr) - start));
  if (const auto record = installs::ReadInstallRecord(folder + "/" + installs::kInstallRecordName);
      result.ok && record && record->ea) {
    std::printf("record: language %s, locale %s, version %s, %zu content IDs, %" PRIu64 " bytes\n",
                record->language.c_str(), record->ea->locale.c_str(), record->ea->version.c_str(),
                record->ea->content_ids.size(), record->install_bytes);
    for (const auto& launch : record->launches)
      std::printf("  program %s  in %s  arguments \"%s\"\n", launch.executable.c_str(),
                  launch.working_directory.empty() ? "." : launch.working_directory.c_str(), launch.arguments.c_str());
  }
  return result.ok ? 0 : 3;
}

// Reads every file the plan names back from the drive and checks its CRC-32 and size.
int Check(const std::string& folder) {
  std::ifstream plan(folder + "/" + ea::kEaPlanPath);
  if (!plan) {
    std::fputs("no plan\n", stderr);
    return 1;
  }
  std::string line;
  std::size_t files = 0, bad = 0;
  std::vector<unsigned char> buffer(1 << 20);
  while (std::getline(plan, line)) {
    if (line.rfind("e\t", 0) != 0) continue;
    std::vector<std::string> fields;
    std::stringstream split(line);
    for (std::string field; std::getline(split, field, '\t');) fields.push_back(field);
    if (fields.size() != 8) continue;
    const auto crc = static_cast<std::uint32_t>(std::strtoul(fields[2].c_str(), nullptr, 16));
    const auto size = std::strtoull(fields[4].c_str(), nullptr, 10);
    const auto& path = fields[7];
    std::FILE* f = std::fopen((folder + "/" + path).c_str(), "rb");
    std::uint64_t read = 0;
    mz_ulong sum = MZ_CRC32_INIT;
    if (f) {
      for (std::size_t n; (n = std::fread(buffer.data(), 1, buffer.size(), f)) > 0; read += n)
        sum = mz_crc32(sum, buffer.data(), n);
      std::fclose(f);
    }
    ++files;
    if (!f || read != size || static_cast<std::uint32_t>(sum) != crc) {
      ++bad;
      std::printf("bad: %s\n", path.c_str());
    }
  }
  std::printf("%zu files checked, %zu bad\n", files, bad);
  return bad == 0 && files > 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  Context c;
  c.ca = PLAYDEN_EA_DEV_CA_BUNDLE;
  std::string pack;
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if ((arg == "--ca" || arg == "--pack" || arg == "--data" || arg == "--out") && i + 1 < argc) {
      (arg == "--ca" ? c.ca : arg == "--pack" ? pack : arg == "--out" ? c.out : c.data) = argv[++i];
    } else if (arg == "--stop-after" && i + 1 < argc) {
      c.stop_after_mb = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--list") {
      c.list = true;
    } else {
      args.push_back(arg);
    }
  }
  if (args.size() == 2 && args[0] == "check") return Check(args[1]);
  if (args.empty() || pack.empty() || c.data.empty() || c.data[0] != '/') return Usage();
  std::string reason;
  if (!runtime::LoadPublisherStageManifest(pack, &c.manifest, &reason)) {
    std::fprintf(stderr, "pack: %s\n", reason.c_str());
    return 1;
  }
  c.transport = ea::ClientTransport(c.ca);
  const auto& command = args[0];
  if (command == "sign-in") return SignIn(c);
  if (command == "refresh") return Refresh(c);
  if (command == "owned") return Owned(c);
  if (command == "sign-out") {
    const bool ok = runtime::SignOutPublisherAccount(c.data, kEA, &reason);
    std::puts(ok ? "signed out" : reason.c_str());
    return ok ? 0 : 1;
  }
  if (command == "languages" && args.size() == 2) return Languages(c, args[1]);
  if (command == "url-life" && args.size() == 4)
    return UrlLife(c, args[1], std::atoi(args[2].c_str()), std::max(1, std::atoi(args[3].c_str())));
  if (command == "builds" && args.size() == 2) return Builds(c, args[1]);
  if (command == "zip" && (args.size() == 2 || args.size() == 3))
    return Zip(c, args[1], args.size() == 3 ? args[2] : std::string());
  if (command == "entry" && (args.size() == 3 || args.size() == 4))
    return Entry(c, args[1], args[2], args.size() == 4 ? args[3] : std::string());
  if (command == "runner-install" && (args.size() == 3 || args.size() == 4))
    return RunnerInstall(c, args[1], args[2], args.size() == 4 ? args[3] : std::string());
  if (command == "install" && (args.size() == 3 || args.size() == 4))
    return Install(c, args[1], args[2], args.size() == 4 ? args[3] : std::string());
  return Usage();
}
