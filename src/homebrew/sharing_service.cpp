// sharing_service.cpp - Shares recipes and sends votes on a worker; keeps the sharing ID and the
// vote memory there.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "homebrew/sharing_service.hpp"

#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <utility>

#include "community/install_secret.h"
#include "diagnostics/redaction.h"

namespace playden::homebrew {
namespace {

// A report's version row holds at most this many characters (the API's rule): the summary's long facts (the kit's
// capabilities) are cut, with an ellipsis, instead of refusing the report.
constexpr std::size_t kReportFactMaxCharacters = 200;

std::string ShortenedFact(const std::string& text, std::size_t max_characters) {
  std::size_t characters = 0, cut = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xc0) == 0x80) continue;  // a UTF-8 continuation byte
    if (characters == max_characters - 1) cut = i;
    if (++characters > max_characters) return text.substr(0, cut) + "\u2026";
  }
  return text;
}

}  // namespace

std::vector<std::pair<std::string, std::string>> ReportVersionRows(const std::vector<std::pair<std::string, std::string>>& facts,
                                                                   std::vector<std::pair<std::string, std::string>> own) {
  constexpr auto kMax = community::kReportMaxVersionRows;
  if (own.size() > kMax) own.resize(kMax);
  std::vector<std::pair<std::string, std::string>> rows;
  for (const auto& fact : facts)
    if (rows.size() < kMax - own.size())
      rows.emplace_back(ShortenedFact(fact.first, 40), ShortenedFact(fact.second, kReportFactMaxCharacters));
  for (auto& row : own) rows.push_back(std::move(row));
  return rows;
}

namespace {

// The files a test report's zip takes from the logs folder: Playden's logs (name.log) and their rotated copies
// (name.log.1), nothing else.
bool ReportLogName(const std::string& name) {
  const auto at = name.rfind(".log");
  if (at == std::string::npos || at == 0) return false;
  const auto rest = std::string_view(name).substr(at + 4);
  if (rest.empty()) return true;
  if (rest.size() < 2 || rest[0] != '.') return false;
  for (const char c : rest.substr(1)) if (c < '0' || c > '9') return false;
  return true;
}

}  // namespace


struct SharingService::Shared {
  mutable std::mutex mutex;
  std::condition_variable changed;
  std::deque<SharingRequest> queue;
  std::vector<SharingResult> results;
  bool handling = false;
  bool stop = false;
  std::atomic<bool> cancel{false};
  bool thread_started = false;
  pthread_t thread{};
  std::optional<community::VoteState> memory;
  std::uint64_t memory_revision = 0;
  web::Redaction account;
};

namespace {

void* RunWorker(void* opaque) {
  std::unique_ptr<std::function<void()>> work(static_cast<std::function<void()>*>(opaque));
  (*work)();
  return nullptr;
}

const char* OutcomeName(community::SubmissionOutcome outcome) {
  switch (outcome) {
    case community::SubmissionOutcome::kCreated: return "created";
    case community::SubmissionOutcome::kDuplicatePublished: return "duplicate-published";
    case community::SubmissionOutcome::kDuplicateInReview: return "duplicate-in-review";
    case community::SubmissionOutcome::kError: return "error";
  }
  return "?";
}

community::ApiError LocalError(std::string code, std::string message) {
  community::ApiError error;
  error.code = std::move(code);
  error.message = std::move(message);
  return error;
}

}  // namespace

SharingService::SharingService(SharingServiceConfig config)
    : config_(std::move(config)), shared_(std::make_shared<Shared>()) {}

SharingService::~SharingService() { Shutdown(); }

void SharingService::Start() {
  std::lock_guard<std::mutex> lock(shared_->mutex);
  if (shared_->thread_started || shared_->stop) return;
  auto* job = new std::function<void()>([this] { Run(); });
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, config_.worker_stack_bytes);
  const int rc = pthread_create(&shared_->thread, &attributes, RunWorker, job);
  pthread_attr_destroy(&attributes);
  if (rc != 0) {
    delete job;
    Log("sharing: cannot start the worker (pthread_create " + std::to_string(rc) + ")");
    return;
  }
  shared_->thread_started = true;
}

void SharingService::Submit(SharingRequest request) {
  {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (shared_->stop) return;
    shared_->queue.push_back(std::move(request));
  }
  shared_->changed.notify_all();
}

std::vector<SharingResult> SharingService::TakeResults() {
  std::lock_guard<std::mutex> lock(shared_->mutex);
  return std::exchange(shared_->results, {});
}

std::uint64_t SharingService::MemoryRevision() const {
  std::lock_guard<std::mutex> lock(shared_->mutex);
  return shared_->memory_revision;
}

std::optional<community::VoteState> SharingService::Memory() const {
  std::lock_guard<std::mutex> lock(shared_->mutex);
  return shared_->memory;
}

bool SharingService::Busy() const {
  std::lock_guard<std::mutex> lock(shared_->mutex);
  return shared_->handling || !shared_->queue.empty();
}

void SharingService::Wait() {
  std::unique_lock<std::mutex> lock(shared_->mutex);
  shared_->changed.wait(lock, [this] {
    return shared_->stop || !shared_->thread_started ||
           (!shared_->handling && shared_->queue.empty() && shared_->memory.has_value());
  });
}

void SharingService::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->stop = true;
    shared_->queue.clear();
  }
  shared_->cancel = true;
  shared_->changed.notify_all();
  bool join = false;
  pthread_t thread{};
  {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    join = shared_->thread_started;
    thread = shared_->thread;
    shared_->thread_started = false;
  }
  if (join) pthread_join(thread, nullptr);
}

void SharingService::Run() {
  // The vote memory first: the model asks for votes only once it knows what was asked before.
  std::string error, note;
  auto loaded = community::LoadVoteState(config_.store_root, &error, &note);
  if (!note.empty()) Log("sharing: " + note);
  if (!loaded) Log("sharing: vote memory unusable, starting empty: " + error);
  memory_ = loaded ? std::move(*loaded) : community::VoteState{};
  {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->memory = memory_;
    ++shared_->memory_revision;
  }
  shared_->changed.notify_all();
  for (;;) {
    SharingRequest request;
    {
      std::unique_lock<std::mutex> lock(shared_->mutex);
      shared_->changed.wait(lock, [this] { return shared_->stop || !shared_->queue.empty(); });
      if (shared_->stop) break;
      request = std::move(shared_->queue.front());
      shared_->queue.pop_front();
      shared_->handling = true;
    }
    Handle(std::move(request));
    {
      std::lock_guard<std::mutex> lock(shared_->mutex);
      shared_->handling = false;
    }
    shared_->changed.notify_all();
  }
  std::lock_guard<std::mutex> lock(shared_->mutex);
  shared_->handling = false;
}

community::ApiContext SharingService::Context() const {
  community::ApiContext context;
  context.endpoints = config_.endpoints;
  context.fetch = config_.fetch;
  context.user_agent = config_.user_agent;
  return context;
}

bool SharingService::Retryable(const community::ApiError& error) const {
  // The answer was lost or the API asked to try again: the same request (and key) is safe to repeat.
  return error.code == "network" || error.code == "try_again" || error.http_status == 502 || error.http_status == 503 ||
         error.http_status == 504;
}

void SharingService::Sleep(std::uint32_t milliseconds) {
  if (config_.sleep) {
    config_.sleep(milliseconds, shared_->cancel);
    return;
  }
  // In short steps, so Shutdown doesn't wait for the whole delay.
  for (std::uint32_t waited = 0; waited < milliseconds && !shared_->cancel; waited += 100) {
    timespec step{0, 100 * 1000 * 1000};
    nanosleep(&step, nullptr);
  }
}

std::optional<std::string> SharingService::Secret(std::string* error) {
  if (secret_) return secret_;
  std::string note;
  secret_ = community::LoadOrCreateInstallSecret(config_.store_root, error, &note);
  if (!note.empty()) Log("sharing: " + note);
  return secret_;
}

// The sharing ID for GET /v1/account, which pairs this console with the account; the account is checked without it
// when it can't be read.
std::string SharingService::AccountSecret() {
  std::string error;
  const auto secret = Secret(&error);
  if (!secret) Log("sharing: the sharing ID can't be read, the account is checked without it: " + error);
  return secret ? *secret : std::string();
}

void SharingService::SaveMemory() {
  std::string error;
  if (!community::SaveVoteState(config_.store_root, memory_, &error)) Log("sharing: vote memory not saved: " + error);
  {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->memory = memory_;
    ++shared_->memory_revision;
  }
}

void SharingService::Handle(SharingRequest request) {
  SharingResult result;
  result.kind = request.kind;
  result.ticket = request.ticket;
  result.game_id = request.game_id;
  const auto context = Context();
  const auto attempts = static_cast<std::uint32_t>(std::max(0, config_.retries)) + 1;
  switch (request.kind) {
    case SharingRequestKind::Submit: {
      auto& submission = request.submission;
      // One key per share attempt: made here the first time, sent back by the model on Try again.
      if (submission.idempotency_key.empty())
        if (const auto key = community::NewIdempotencyKey()) submission.idempotency_key = *key;
      result.idempotency_key = submission.idempotency_key;
      std::string error;
      const auto secret = Secret(&error);
      if (submission.idempotency_key.empty()) {
        result.submission.error = LocalError("invalid_request", "no random bytes for the request key");
      } else if (!secret) {
        Log("sharing: the sharing ID can't be read: " + error);
        result.submission.error = LocalError("sharing_id", "The sharing ID can't be read on this console.");
      } else {
        for (std::uint32_t attempt = 1; attempt <= attempts; ++attempt) {
          result.submission = community::SubmitRecipe(context, *secret, submission, shared_->cancel,
                                                      request.use_account ? AccountToken() : std::string());
          const auto& answer = result.submission;
          Log("sharing: share game=" + ToText(submission.game) + " attempt=" + std::to_string(attempt) +
              " outcome=" + OutcomeName(answer.outcome) + " status=" + std::to_string(answer.error.http_status) +
              " code=" + answer.error.code + " id=" + answer.id + " recipe=" + answer.recipe_id + " state=" + answer.state);
          if (answer.outcome != community::SubmissionOutcome::kError || !Retryable(answer.error) || attempt == attempts ||
              shared_->cancel)
            break;
          const std::uint32_t asked = answer.error.retry_after > 0 && answer.error.retry_after <= 10
                                          ? static_cast<std::uint32_t>(answer.error.retry_after) * 1000
                                          : 0;
          Sleep(std::max(asked, config_.retry_delay_ms * attempt));
        }
      }
      break;
    }
    case SharingRequestKind::Status: {
      // The sharing ID isn't sent here, but an answer echoing it is still refused.
      std::string ignored;
      const auto secret = Secret(&ignored);
      result.status = community::GetSubmission(context, request.submission_id, shared_->cancel, secret ? *secret : std::string());
      result.status.id = request.submission_id;
      Log("sharing: status id=" + request.submission_id + " ok=" + std::to_string(result.status.ok) + " state=" +
          result.status.state + " code=" + result.status.error.code);
      break;
    }
    case SharingRequestKind::Vote: {
      const auto& vote = request.vote;
      std::string error;
      const auto secret = Secret(&error);
      if (!secret) {
        Log("sharing: the sharing ID can't be read: " + error);
        result.vote.error = LocalError("sharing_id", "The sharing ID can't be read on this console.");
      } else {
        for (std::uint32_t attempt = 1; attempt <= attempts; ++attempt) {
          result.vote = community::SendVote(context, *secret, vote, shared_->cancel);
          Log("sharing: vote recipe=" + vote.recipe_id + " vote=" + vote.vote + " attempt=" + std::to_string(attempt) +
              " ok=" + std::to_string(result.vote.ok) + " status=" + std::to_string(result.vote.error.http_status) +
              " code=" + result.vote.error.code);
          if (result.vote.ok || !Retryable(result.vote.error) || attempt == attempts || shared_->cancel) break;
          Sleep(config_.retry_delay_ms * attempt);
        }
      }
      // Answered either way: the revision was asked about. A vote is remembered once the API took it, with when.
      memory_.MarkAsked(vote.recipe_id, vote.revision);
      if (result.vote.ok) {
        if (result.vote.accepted_at <= 0)
          result.vote.accepted_at = config_.now ? config_.now() : static_cast<std::int64_t>(::time(nullptr));
        community::CastVote cast{vote.recipe_id, vote.revision, vote.vote, vote.reason};
        cast.at = result.vote.accepted_at;
        memory_.Record(cast);
      }
      SaveMemory();
      break;
    }
    case SharingRequestKind::MarkAsked:
      if (!memory_.WasAsked(request.vote.recipe_id, request.vote.revision)) {
        memory_.MarkAsked(request.vote.recipe_id, request.vote.revision);
        SaveMemory();
      }
      break;
    case SharingRequestKind::Report: {
      auto& report = request.report;
      if (report.idempotency_key.empty())
        if (const auto key = community::NewIdempotencyKey()) report.idempotency_key = *key;
      result.idempotency_key = report.idempotency_key;
      std::string error;
      const auto secret = Secret(&error);
      if (report.idempotency_key.empty()) {
        result.report.error = LocalError("invalid_request", "no random bytes for the request key");
        break;
      }
      if (!secret) {
        Log("sharing: the sharing ID can't be read: " + error);
        result.report.error = LocalError("sharing_id", "The sharing ID can't be read on this console.");
        break;
      }
      std::string zip;
      std::vector<std::pair<std::string, std::string>> facts;
      const bool have_logs = ReportLogs(request.logs_app, request.logs_name, request.attach_logs ? &zip : nullptr, &facts);
      report.versions = ReportVersionRows(facts, std::move(report.versions));
      if (request.attach_logs) {
        if (!have_logs) {
          result.report.error = LocalError("logs", "The logs could not be collected on this console.");
          break;
        }
        // The upload's own key, made from the report's so a retry sends the same attachment.
        const auto key = report.idempotency_key.size() <= 123 ? report.idempotency_key + "-logs" : report.idempotency_key;
        community::AttachmentResult attachment;
        for (std::uint32_t attempt = 1; attempt <= attempts; ++attempt) {
          attachment = community::UploadAttachment(context, *secret, zip, key, shared_->cancel);
          Log("sharing: report logs bytes=" + std::to_string(zip.size()) + " attempt=" + std::to_string(attempt) +
              " ok=" + std::to_string(attachment.ok) + " status=" + std::to_string(attachment.error.http_status) +
              " code=" + attachment.error.code);
          if (attachment.ok || !Retryable(attachment.error) || attempt == attempts || shared_->cancel) break;
          Sleep(config_.retry_delay_ms * attempt);
        }
        if (!attachment.ok) {
          result.report.error = attachment.error;
          break;
        }
        report.attachment = attachment.id;
      }
      for (std::uint32_t attempt = 1; attempt <= attempts; ++attempt) {
        result.report = community::SendReport(context, *secret, report, shared_->cancel,
                                              request.use_account ? AccountToken() : std::string());
        Log("sharing: report store=" + report.store + " id=" + report.store_id + " result=" + report.result +
            " attempt=" + std::to_string(attempt) + " ok=" + std::to_string(result.report.ok) + " status=" +
            std::to_string(result.report.error.http_status) + " code=" + result.report.error.code + " state=" +
            result.report.state + " updated=" + std::to_string(result.report.updated));
        if (result.report.ok || !Retryable(result.report.error) || attempt == attempts || shared_->cancel) break;
        Sleep(config_.retry_delay_ms * attempt);
      }
      break;
    }
    case SharingRequestKind::AccountStart: {
      const auto start = community::StartAccountLink(context, shared_->cancel);
      device_code_ = start.ok ? start.device_code : std::string();
      result.account.state = start.ok ? "started" : "error";
      result.account.user_code = start.user_code;
      result.account.verification_uri = start.verification_uri_complete;
      result.account.interval = start.interval;
      result.account.expires_in = start.expires_in;
      result.account.error = start.ok ? std::string() : start.error.message;
      Log("sharing: account link start ok=" + std::to_string(start.ok) + " code=" + start.error.code);
      break;
    }
    case SharingRequestKind::AccountPoll: {
      const auto poll = community::PollAccountLink(context, device_code_, shared_->cancel);
      using community::AccountLinkState;
      result.account.state = poll.state == AccountLinkState::kPending ? "pending" : poll.state == AccountLinkState::kSlowDown ? "slow"
                           : poll.state == AccountLinkState::kExpired ? "expired" : poll.state == AccountLinkState::kDenied ? "denied"
                           : poll.state == AccountLinkState::kLinked ? "linked" : "error";
      if (poll.state == AccountLinkState::kLinked) {
        device_code_.clear();
        std::string error;
        if (!community::SaveAccountToken(config_.store_root, poll.token, &error)) {
          result.account.state = "error";
          result.account.error = "The account link could not be saved on this console.";
          Log("sharing: account link not saved: " + error);
          break;
        }
        account_token_ = poll.token;
        const auto account = community::GetLinkedAccount(context, poll.token, shared_->cancel, AccountSecret());
        result.account.name = account.name;
        result.account.trusted = account.trusted;
      } else if (poll.state != AccountLinkState::kPending && poll.state != AccountLinkState::kSlowDown) {
        device_code_.clear();
        result.account.error = poll.error.message;
      }
      Log("sharing: account link poll state=" + result.account.state);
      break;
    }
    case SharingRequestKind::AccountCheck: {
      const auto& token = AccountToken();
      if (token.empty()) {
        result.account.state = "none";
        break;
      }
      const auto account = community::GetLinkedAccount(context, token, shared_->cancel, AccountSecret());
      if (account.unlinked) ForgetAccount();
      result.account.state = account.ok ? "linked" : account.unlinked ? "none" : "error";
      result.account.name = account.name;
      result.account.trusted = account.trusted;
      result.account.error = account.ok ? std::string() : account.error.message;
      Log("sharing: account check state=" + result.account.state);
      break;
    }
    case SharingRequestKind::AccountUnlink: {
      community::ApiError error;
      const auto& token = AccountToken();
      if (!token.empty() && !community::UnlinkAccount(context, token, shared_->cancel, &error))
        Log("sharing: account unlink on the API failed: " + error.code);
      ForgetAccount();
      result.account.state = "none";
      break;
    }
    case SharingRequestKind::FeedbackSeen:
      if (!request.retest_playden.empty()) memory_.MarkRetestAsked(request.feedback_game, request.retest_playden);
      else memory_.NoteFeedback(request.feedback_game, request.feedback_kit, request.feedback_settings, request.feedback_answered);
      SaveMemory();
      break;
    case SharingRequestKind::ResetSharingId: {
      std::string error;
      auto fresh = community::ResetInstallSecret(config_.store_root, &error);
      result.ok = fresh.has_value();
      if (fresh) secret_ = std::move(fresh);
      else result.error = "It could not be saved: " + error;
      Log(std::string("sharing: reset sharing ID ok=") + (result.ok ? "1" : "0") + (result.ok ? "" : " " + error));
      break;
    }
  }
  if (request.kind == SharingRequestKind::MarkAsked || request.kind == SharingRequestKind::FeedbackSeen) return;
  // A share or report the API refused because the account link ended: forget it, and say so.
  if ((request.kind == SharingRequestKind::Submit && result.submission.error.code == "account_unlinked") ||
      (request.kind == SharingRequestKind::Report && result.report.error.code == "account_unlinked")) {
    ForgetAccount();
    result.account_unlinked = true;
  }
  std::lock_guard<std::mutex> lock(shared_->mutex);
  shared_->results.push_back(std::move(result));
}

const std::string& SharingService::AccountToken() {
  if (!account_token_) {
    std::string error;
    account_token_ = community::LoadAccountToken(config_.store_root, &error).value_or(std::string());
    if (!error.empty()) Log("sharing: " + error);
  }
  return *account_token_;
}

void SharingService::ForgetAccount() {
  std::string error;
  if (!community::DeleteAccountToken(config_.store_root, &error)) Log("sharing: " + error);
  account_token_ = std::string();
}

void SharingService::SetAccount(web::Redaction account) {
  std::lock_guard<std::mutex> lock(shared_->mutex);
  shared_->account = std::move(account);
}

bool SharingService::ReportLogs(std::uint32_t app, const std::string& name, std::string* zip,
                                std::vector<std::pair<std::string, std::string>>* facts) {
  if (!config_.logs) return false;
  web::Redaction account;
  {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    account = shared_->account;
  }
  const std::int64_t now = config_.now ? config_.now() : static_cast<std::int64_t>(::time(nullptr));
  const web::LogsSource source(*config_.logs);
  for (auto& fact : source.Facts(now))
    if (fact.first != "collected") facts->push_back(std::move(fact));
  if (!zip) return true;
  auto index = source.Index();
  // A report carries logs only: not screenshots or dumps another tool left in the folder (web access keeps them).
  std::erase_if(index.playden, [](const web::PlaydenLog& log) { return !ReportLogName(log.name); });
  // The game's own log; a title no log has gives Playden's logs only (never another game's). By name only a game still
  // on the console: a removed game's log keeps its name, and another store's game can have the same one.
  std::string title = "none";
  for (const auto& game : index.games)
    if ((app != 0 && game.app == app) || (app == 0 && !name.empty() && game.name == name && !game.removed)) {
      title = game.title;
      break;
    }
  const auto write = [&]() {
    zip->clear();
    const bool written = source.WriteReport(index, title, account, now, [zip](const char* data, std::size_t size) {
      if (zip->size() + size > community::kMaxAttachmentBytes) return false;
      zip->append(data, size);
      return true;
    });
    return written && !zip->empty();
  };
  if (write()) return true;
  // Over the API's limit: without the older, rotated logs (runtime.log.1 ...), the current ones still fit.
  const auto before = index.playden.size();
  std::erase_if(index.playden, [](const web::PlaydenLog& log) { return log.name.find(".log.") != std::string::npos; });
  if (index.playden.size() != before && write()) {
    Log("sharing: report logs over " + std::to_string(community::kMaxAttachmentBytes) + " bytes; sent without rotated logs");
    return true;
  }
  return false;
}

void SharingService::Log(const std::string& line) const {
  // The host's sink redacts too; only this worker knows the sharing ID itself.
  if (!config_.log) return;
  auto clean = diagnostics::RedactSecrets(line, secret_ ? std::string_view(*secret_) : std::string_view());
  if (account_token_ && account_token_->size() >= 8) clean = diagnostics::RedactSecrets(clean, *account_token_);
  config_.log(clean);
}

}  // namespace playden::homebrew
