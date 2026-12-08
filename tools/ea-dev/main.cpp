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
//   playden-ea-dev --pack <dir> --data <folder> sign-out
//
// Output never prints tokens or account IDs.

#include "ea/api.h"
#include "homebrew/publisher_refresh_fetch.hpp"
#include "runtime/publisher_account.h"
#include "runtime/publisher_manifest.h"
#include "steam/secret.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#ifndef PLAYDEN_EA_DEV_CA_BUNDLE
#define PLAYDEN_EA_DEV_CA_BUNDLE ""
#endif

namespace {
using namespace playden;

constexpr runtime::Publisher kEA = runtime::Publisher::kEA;

int Usage() {
  std::fputs(
      "usage: playden-ea-dev [--ca <file>] --pack <dir> --data <folder> <command> [arguments]\n"
      "  sign-in | refresh | owned | sign-out\n",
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
};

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

}  // namespace

int main(int argc, char** argv) {
  Context c;
  c.ca = PLAYDEN_EA_DEV_CA_BUNDLE;
  std::string pack;
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if ((arg == "--ca" || arg == "--pack" || arg == "--data") && i + 1 < argc) {
      (arg == "--ca" ? c.ca : arg == "--pack" ? pack : c.data) = argv[++i];
    } else {
      args.push_back(arg);
    }
  }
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
  return Usage();
}
