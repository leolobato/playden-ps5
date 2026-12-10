// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/ea_details.h"

#include <algorithm>
#include <utility>

namespace playden::stores {

namespace {
using Error = ea::EaInstaller::Outcome::Error;
}  // namespace

EaDetailsSource::EaDetailsSource(Measure measure, std::function<std::string()> content_language,
                                 InstalledLookup installed, LogSink log, Clock clock)
    : measure_(std::move(measure)),
      content_language_(std::move(content_language)),
      installed_(std::move(installed)),
      log_(std::move(log)),
      clock_(std::move(clock)) {
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) == 0) {
    pthread_attr_setstacksize(&attr, kWorkerStackBytes);
    started_ = pthread_create(
                   &worker_, &attr,
                   +[](void* arg) -> void* {
                     static_cast<EaDetailsSource*>(arg)->Run();
                     return nullptr;
                   },
                   this) == 0;
    pthread_attr_destroy(&attr);
  }
}

EaDetailsSource::~EaDetailsSource() { Shutdown(); }

void EaDetailsSource::Log(const std::string& line) const {
  if (log_) log_(line);
}

std::chrono::steady_clock::time_point EaDetailsSource::Now() const {
  return clock_ ? clock_() : std::chrono::steady_clock::now();
}

void EaDetailsSource::Request(const GameId& id, std::uint64_t generation) { Queue(id, generation, false, false); }

void EaDetailsSource::RequestFirst(const GameId& id, std::uint64_t generation) { Queue(id, generation, true, false); }

void EaDetailsSource::Refresh(const GameId& id, std::uint64_t generation, bool first) {
  Queue(id, generation, first, true);
}

void EaDetailsSource::ResetLocked(std::uint64_t generation) {
  generation_ = generation;
  if (active_cancel_) active_cancel_->store(true);
  pending_.clear();
  requested_.clear();
  events_.clear();
  kept_.clear();  // another account may own other offers
}

void EaDetailsSource::Invalidate(std::uint64_t generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (generation < generation_) return;
  ResetLocked(generation);
  wake_.notify_all();
}

void EaDetailsSource::Queue(const GameId& id, std::uint64_t generation, bool first, bool again) {
  if (id.store != Store::kEa || !id.valid() || generation == 0) return;
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || !started_ || generation < generation_) return;
  if (generation > generation_) ResetLocked(generation);
  if (again) requested_.erase(id);
  if (requested_.count(id)) {
    if (first) {
      const auto it = std::find(pending_.begin(), pending_.end(), id);
      if (it != pending_.end() && it != pending_.begin()) {
        pending_.erase(it);
        pending_.push_front(id);
      }
    }
    return;
  }
  if (pending_.size() >= kMaximumPending) {
    if (!first) return;
    requested_.erase(pending_.back());
    pending_.pop_back();
  }
  requested_.insert(id);
  if (first) pending_.push_front(id);
  else pending_.push_back(id);
  wake_.notify_all();
}

std::vector<GameDetails> EaDetailsSource::Pump(std::size_t maximum) {
  std::vector<GameDetails> out;
  std::lock_guard<std::mutex> lock(mutex_);
  while (!events_.empty() && out.size() < maximum) {
    if (events_.front().account_generation == generation_) out.push_back(std::move(events_.front()));
    events_.pop_front();
  }
  return out;
}

void EaDetailsSource::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (joined_) return;
    stopping_ = true;
    if (active_cancel_) active_cancel_->store(true);
    pending_.clear();
    events_.clear();
  }
  wake_.notify_all();
  if (started_) pthread_join(worker_, nullptr);
  std::lock_guard<std::mutex> lock(mutex_);
  joined_ = true;
}

void EaDetailsSource::Run() {
  for (;;) {
    GameId id;
    std::uint64_t generation = 0;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
      if (stopping_) return;
      id = pending_.front();
      pending_.pop_front();
      generation = generation_;
      active_cancel_ = cancel;
    }
    auto details = Fetch(id, generation, *cancel);
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_cancel_ == cancel) active_cancel_.reset();
    if (stopping_) return;
    // Invalidate, or a newer sign-in, came meanwhile: the answer is dropped.
    if (cancel->load() || generation != generation_) continue;
    if (details.failed) requested_.erase(id);
    if (events_.size() >= kMaximumEvents) {
      requested_.erase(events_.front().id);
      events_.pop_front();
    }
    events_.push_back(std::move(details));
  }
}

GameDetails EaDetailsSource::Fetch(const GameId& id, std::uint64_t generation, const std::atomic<bool>& cancel) {
  // An installed game: its record's offer and language.
  std::string offer, language;
  if (installed_)
    if (const auto record = installed_(id); record && record->ea) {
      offer = record->ea->offer_id;
      language = record->language;
    }
  if (language.empty() && content_language_) language = content_language_();

  std::optional<ea::EaInstaller::Survey> survey;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto kept = kept_.find(id);
    if (kept != kept_.end() && Now() - kept->second.at < std::chrono::seconds(kKeepSeconds))
      survey = kept->second.survey;
  }
  if (!survey) {
    survey = measure_ ? measure_(id, offer, cancel) : ea::EaInstaller::Survey{};
    if (survey->error == Error::kNone) {
      std::lock_guard<std::mutex> lock(mutex_);
      kept_[id] = {*survey, Now()};
    }
  }
  auto details = DetailsFor(id, generation, *survey, language);
  const char* result = details.failed ? "failed" : details.windows_installable ? "ok" : "no_build";
  Log(std::string("details result=") + result + " languages=" + std::to_string(details.languages.size()));
  return details;
}

GameDetails EaDetailsSource::DetailsFor(const GameId& id, std::uint64_t generation,
                                        const ea::EaInstaller::Survey& survey, const std::string& language) {
  GameDetails out;
  out.id = id;
  out.account_generation = generation;
  switch (survey.error) {
    case Error::kNone: break;
    case Error::kNoBuild:
    case Error::kNotOwned:
      out.available = true;
      out.windows_installable = false;
      out.reason = kNoBuildReason;
      return out;
    default:
      out.failed = true;
      return out;
  }
  out.available = true;
  out.windows_installable = true;
  std::uint64_t download = survey.download_bytes, install = survey.install_bytes;
  // The chosen language's sizes, as an install in it takes them (ea::ChooseLocale: else English, else the first).
  const auto find = [&survey](const std::string& code) -> const ea::EaInstaller::Survey::Language* {
    for (const auto& each : survey.languages)
      if (each.language == code) return &each;
    return nullptr;
  };
  const auto* chosen = language.empty() ? nullptr : find(language);
  if (!chosen) chosen = find("english");
  if (!chosen && !survey.languages.empty()) chosen = &survey.languages.front();
  if (chosen) {
    download = chosen->download_bytes;
    install = chosen->install_bytes;
  }
  out.download_bytes = download;
  out.install_bytes = install;
  if (survey.languages.size() >= 2) {
    AppVersion version;
    version.name = "public";
    version.download_bytes = download;
    version.install_bytes = install;
    for (const auto& each : survey.languages) {
      version.languages.push_back({each.language, each.download_bytes, each.install_bytes});
      out.languages.push_back(each.language);
    }
    out.versions.push_back(std::move(version));
  }
  return out;
}

}  // namespace playden::stores
