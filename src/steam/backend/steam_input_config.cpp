// SPDX-License-Identifier: GPL-3.0-or-later
#include "steam/backend/steam_input_config.h"

#include "steam/backend/vdf.h"

#include <mbedtls/sha1.h>

#include <cerrno>
#include <cstdlib>
#include <vector>

namespace playden::steam {
namespace {

constexpr std::uint32_t kDeadlineMs = 20'000;  // one details call
constexpr std::uint32_t kDownloadMs = 20'000;

std::string Lower(std::string_view text) {
  std::string out(text);
  for (auto& c : out) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  return out;
}

// Whether a comma list (spaces allowed) names `branch`, in any case.
bool Names(std::string_view list, std::string_view branch) {
  const auto wanted = Lower(branch);
  std::size_t at = 0;
  while (at <= list.size()) {
    auto end = list.find(',', at);
    if (end == std::string_view::npos) end = list.size();
    auto item = list.substr(at, end - at);
    while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
    while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
    if (Lower(item) == wanted) return true;
    at = end + 1;
  }
  return false;
}

std::string Sha1Hex(const std::vector<std::uint8_t>& bytes) {
  unsigned char digest[20];
  mbedtls_sha1(bytes.data(), bytes.size(), digest);
  static const char* kDigits = "0123456789abcdef";
  std::string out;
  for (const unsigned char byte : digest) {
    out += kDigits[byte >> 4];
    out += kDigits[byte & 15];
  }
  return out;
}

}  // namespace

std::vector<SteamInputConfigChoice> SteamInputConfigChoices(std::string_view appinfo) {
  std::vector<SteamInputConfigChoice> out;
  while (!appinfo.empty() && appinfo.back() == '\0') appinfo.remove_suffix(1);
  const auto doc = ParseVdf(appinfo);
  const VdfNode* root = doc ? doc->Find("appinfo") : nullptr;
  const VdfNode* config = root ? root->Find("config") : nullptr;
  const VdfNode* details = config ? config->Find("steamcontrollerconfigdetails") : nullptr;
  if (!details || !details->is_dict) return out;
  for (const char* type : {"controller_xboxone", "controller_xbox360", "controller_ps5", "controller_ps4"}) {
    for (const auto& [id_text, entry] : details->children) {
      if (!entry.is_dict) continue;
      const auto controller = entry.String("controller_type");
      if (!controller || Lower(*controller) != type) continue;
      const auto branches = entry.String("enabled_branches");
      if (!branches || !Names(*branches, "default")) continue;
      // The key is the file's ID, a plain decimal number that fits 64 bits.
      if (id_text.empty() || id_text.size() > 20 || id_text.find_first_not_of("0123456789") != std::string::npos)
        continue;
      errno = 0;
      char* end = nullptr;
      const auto id = std::strtoull(id_text.c_str(), &end, 10);
      if (errno != 0 || !end || *end != '\0' || id == 0) continue;
      out.push_back(SteamInputConfigChoice{static_cast<std::uint64_t>(id), type});
    }
  }
  return out;
}

std::string SteamInputManifestPath(std::string_view appinfo) {
  while (!appinfo.empty() && appinfo.back() == '\0') appinfo.remove_suffix(1);
  const auto doc = ParseVdf(appinfo);
  const VdfNode* root = doc ? doc->Find("appinfo") : nullptr;
  const VdfNode* config = root ? root->Find("config") : nullptr;
  const auto path = config ? config->String("steaminputmanifestpath") : std::nullopt;
  // One short line, as the cache beside the game keeps it (runtime::IsSteamInputManifestPath).
  if (!path || path->size() > 512) return {};
  for (const unsigned char c : *path)
    if (c < 0x20 || c == 0x7f) return {};
  return std::string(*path);
}

std::optional<SteamInputConfigChoice> ChooseSteamInputConfig(std::string_view appinfo) {
  auto choices = SteamInputConfigChoices(appinfo);
  if (choices.empty()) return std::nullopt;
  return choices.front();
}

SteamInputConfigFetch FetchSteamInputConfig(const SteamInputAppInfoFn& app_info, const WorkshopSessionRunner& run,
                                            const LegacyWorkshopPerform& perform, std::uint32_t app_id,
                                            const std::atomic<bool>& cancel) {
  SteamInputConfigFetch out;
  if (app_id == 0 || !app_info || !run || !perform) {
    out.detail = "unavailable";
    return out;
  }
  std::string why;
  const auto appinfo = app_info(app_id, cancel, &why);
  if (!appinfo) {
    out.detail = "appinfo=" + (why.empty() ? std::string("failed") : why);
    return out;
  }
  out.outcome = SteamInputConfigOutcome::kNone;
  out.manifest_path = SteamInputManifestPath(*appinfo);
  if (!out.manifest_path.empty()) {
    out.detail = "manifest=1";
    return out;
  }
  const auto choices = SteamInputConfigChoices(*appinfo);
  out.detail = "listed=0";
  for (const auto& choice : choices) {
    if (cancel.load()) {
      out.outcome = SteamInputConfigOutcome::kFailed;
      out.detail = "canceled";
      return out;
    }
    out.choice = choice;
    std::optional<WorkshopItem> item;
    int eresult = 0;
    const auto called = run([&](const CmClient::ServiceCall& call, std::uint64_t) {
      std::vector<std::uint8_t> reply;
      const auto error =
          call(kPublishedFileDetailsMethod, PublishedFileDetailsRequest(choice.published_file_id), &reply, &eresult);
      if (error != CmError::kNone) return error;
      item = ParsePublishedFileDetails(reply, choice.published_file_id);
      return CmError::kNone;
    });
    if (called != CmError::kNone) {
      out.outcome = SteamInputConfigOutcome::kFailed;
      out.detail = std::string("details=") + CmErrorName(called) + " eresult=" + std::to_string(eresult);
      return out;
    }
    if (!item) {
      out.outcome = SteamInputConfigOutcome::kFailed;
      out.detail = "details=missing";
      return out;
    }
    // An old-style UGC file at a steamusercontent.com URL that names its SHA-1: Steam serves configurations no other
    // way. One without, a banned one or one larger than a configuration is passed over for the next.
    const auto file = item->banned ? std::nullopt : LegacyWorkshopFileOf(*item);
    if (!file || file->bytes > kSteamInputConfigMaxBytes) {
      out.detail = !file ? "file=unusable" : "file=too-large";
      continue;
    }
    HttpRequest request;
    request.url = file->url;
    request.timeout_ms = kDownloadMs;
    request.max_response_bytes = static_cast<std::size_t>(kSteamInputConfigMaxBytes);
    const auto response = perform(request, cancel);
    out.outcome = SteamInputConfigOutcome::kFailed;
    if (!response.ok()) {
      out.detail = "http=" + HttpFailureName(response);
      return out;
    }
    if (response.status_code != 200) {
      out.detail = "http=" + std::to_string(response.status_code);
      return out;
    }
    if (response.body.size() != file->bytes || Sha1Hex(response.body) != file->sha1) {
      out.detail = "sha1";
      return out;
    }
    out.text.assign(response.body.begin(), response.body.end());
    out.outcome = SteamInputConfigOutcome::kFound;
    out.detail = "bytes=" + std::to_string(out.text.size());
    return out;
  }
  if (out.outcome == SteamInputConfigOutcome::kNone) out.choice = {};
  return out;
}

SteamInputConfigFetch FetchSteamInputConfig(CmClient& cm, const StoredSession& session, HttpClient& http,
                                            std::uint32_t app_id, const std::atomic<bool>& cancel) {
  const SteamInputAppInfoFn app_info = [&](std::uint32_t app, const std::atomic<bool>& stop,
                                           std::string* detail) -> std::optional<std::string> {
    const auto info = cm.FetchAppInfo(session, {app}, stop);
    if (!info.ok()) {
      *detail = CmErrorName(info.error);
      return std::nullopt;
    }
    const auto buffer = info.buffers.find(app);
    if (buffer == info.buffers.end()) {
      *detail = "missing";
      return std::nullopt;
    }
    return buffer->second;
  };
  const WorkshopSessionRunner run = [&](const auto& work) {
    return cm.WithServiceSession(session, kDeadlineMs, cancel, work);
  };
  const LegacyWorkshopPerform perform = [&http](const HttpRequest& request, const std::atomic<bool>& stop) {
    return http.Perform(request, stop);
  };
  return FetchSteamInputConfig(app_info, run, perform, app_id, cancel);
}

}  // namespace playden::steam
