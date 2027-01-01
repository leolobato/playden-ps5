#pragma once
#include "platform/ps5/title_runtime.h"
#include <cstddef>
#include <functional>
#include <optional>

namespace playden::ps5 {
// kAbsent means absent from ShadowMount cache, not the native install database.
enum class RegistrationState { kUnavailable, kAbsent, kPending, kReady, kCollision };
struct TitleRegistration {
  RegistrationState state = RegistrationState::kUnavailable;
  std::string path;
  // Why the state is kUnavailable or kCollision, for logs.
  std::string reason;
};
// Synchronous worker-only boundary to the existing ShadowMountPlus local API.
class TitleRegistry {
 public:
  // The answers read: /api/v1/games lists every game on the console, about 950 bytes and 34 values each on 1.7beta12.
  // A thousand Playden titles come near 1 MiB before the player's other games (#1408).
  static constexpr std::size_t kMaxAnswerBytes = 4 * 1024 * 1024;
  static constexpr std::size_t kMaxAnswerValues = 262144;
  using Transport = std::function<std::optional<std::string>(const std::string&, const std::string&)>;
  explicit TitleRegistry(Transport transport) : transport_(std::move(transport)) {}
  TitleRegistration Query(const std::string& title_id);
  // For logs: "shadowmount=<version> api=<n>" ("kraken_mount=<version> api=<n>" when Kraken Mount answers), or why
  // nothing did.
  std::string DescribeVersion();
  // Caller must independently check native install/source paths and establish
  // ownership before registration. ShadowMount inventory alone cannot reserve IDs.
  TitleResult Register(const std::string& title_id);
  // Removes only the manual registration source; caller must retire/delete its owned
  // source folder before Unregister to prevent the scanner registering it again.
  TitleResult RemoveManualSource(const std::string& title_id);
  TitleResult Unregister(const std::string& title_id);
  // Kraken Mount, which answers this API on the same port, lays its own libraries (fakelib, ampr-emu-ng) over each
  // title it lists; a Playden title runs Wine and must start without them. Asked before the title's folder appears,
  // as the setting holds for a title not listed yet. ShadowMountPlus refuses it for a title it doesn't list as a PS5
  // game (1.7beta12; older ones don't know the route): the caller never acts on the result, which is for logs.
  TitleResult TurnOverlayOff(const std::string& title_id);
 private:
  TitleResult Post(const std::string& route, const std::string& body);
  Transport transport_;
};
bool IsPlaydenGameTitle(const std::string& title_id);
}  // namespace playden::ps5
