#include "sync/OutboxWorker.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "logging/Logger.hpp"
#include "models/OutboxJob.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

namespace {

constexpr int64_t kMaxBackoffSeconds = 300;
constexpr int64_t kMaxRetryAfterSeconds = 3600;

int64_t current_epoch_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

OutboxWorker::OutboxWorker(ISyncDatabase& db, JobExecutorFn executor, int max_retries,
                           int poll_interval_ms)
    : db_(db),
      executor_(std::move(executor)),
      max_retries_(std::max(1, max_retries)),
      poll_interval_ms_(std::max(25, poll_interval_ms)) {
  if (!executor_) {
    Logger::error("[outbox] OutboxWorker requires a valid executor callback");
    throw std::runtime_error("OutboxWorker requires a valid executor callback");
  }
}

OutboxWorker::~OutboxWorker() {
  stop();
}

void OutboxWorker::start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true)) {
    return;
  }
  worker_thread_ = std::thread(&OutboxWorker::run_loop, this);
}

void OutboxWorker::stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false)) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(wake_mtx_);
    notified_ = true;
  }
  wake_cv_.notify_all();
  if (worker_thread_.joinable()) {
    worker_thread_.join();
  }
}

void OutboxWorker::notify() {
  {
    std::lock_guard<std::mutex> lock(wake_mtx_);
    notified_ = true;
  }
  wake_cv_.notify_one();
}

void OutboxWorker::set_metadata_resolver(JobMetadataResolverFn resolver) {
  metadata_resolver_ = std::move(resolver);
}

int64_t OutboxWorker::enqueue(const std::string& ordering_key, TargetPlatform platform,
                              OutboxAction action, const std::string& payload_json,
                              uint64_t guild_id, const std::string& repo_full_name) {
  OutboxJob job;
  job.guild_id = guild_id;
  job.repo_full_name = repo_full_name;
  job.ordering_key = ordering_key;
  job.platform = platform;
  job.action = action;
  job.payload_json = payload_json;
  job.attempts = 0;
  job.next_run_at = 0;
  job.created_at = current_epoch_seconds();

  if (metadata_resolver_ && (job.guild_id == 0 || job.repo_full_name.empty())) {
    metadata_resolver_(job, job.guild_id, job.repo_full_name);
  }

  const int64_t id = db_.insert(job);
  Logger::debug("[outbox] Enqueued job #" + std::to_string(id) + " (" +
                outbox_action_to_string(action) + " -> " + target_platform_to_string(platform) +
                ", key=" + ordering_key + ", guild=" + std::to_string(job.guild_id) +
                (job.repo_full_name.empty() ? "" : ", repo=" + job.repo_full_name) + ")");
  notify();
  return id;
}

int64_t OutboxWorker::compute_backoff_seconds(int attempts,
                                              std::optional<int64_t> retry_after_seconds) {
  if (retry_after_seconds.has_value() && *retry_after_seconds > 0) {
    return std::min(*retry_after_seconds, kMaxRetryAfterSeconds);
  }
  const int shift = std::clamp(attempts, 1, 8);
  const int64_t exp_delay = int64_t{1} << shift;
  return std::min(exp_delay, kMaxBackoffSeconds);
}

void OutboxWorker::run_loop() {
  while (running_.load()) {
    bool did_work = false;
    try {
      while (running_.load()) {
        auto job = db_.claim_next_ready_job(current_epoch_seconds(), max_retries_);
        if (!job.has_value()) {
          break;
        }
        did_work = true;
        process_job(*job);
      }
    } catch (const std::exception& ex) {
      Logger::warn(std::string("[outbox] transient worker loop error: ") + ex.what());
    }

    if (!running_.load()) {
      break;
    }

    if (!did_work) {
      std::unique_lock<std::mutex> lock(wake_mtx_);
      wake_cv_.wait_for(lock, std::chrono::milliseconds(poll_interval_ms_),
                        [this]() { return notified_ || !running_.load(); });
      notified_ = false;
    }
  }
}

void OutboxWorker::process_job(const OutboxJob& job) {
  JobExecutionResult result;
  try {
    result = executor_(job);
  } catch (const std::exception& ex) {
    result = JobExecutionResult::retry(ex.what());
  }

  switch (result.outcome) {
    case JobExecutionResult::Outcome::Succeeded:
      Logger::debug("[outbox] job #" + std::to_string(job.id) + " (" +
                    outbox_action_to_string(job.action) + " -> " +
                    target_platform_to_string(job.platform) + ") succeeded");
      db_.complete_job(job.id);
      break;
    case JobExecutionResult::Outcome::RetryableFailure: {
      const int next_attempts = job.attempts + 1;
      const int64_t delay = compute_backoff_seconds(next_attempts, result.retry_after_seconds);
      Logger::warn(
          "[outbox] job #" + std::to_string(job.id) + " (" + outbox_action_to_string(job.action) +
          " -> " + target_platform_to_string(job.platform) + ", key=" + job.ordering_key +
          ") attempt " + std::to_string(next_attempts) + "/" + std::to_string(max_retries_) +
          " failed (retry in " + std::to_string(delay) + "s): " + result.error_message);
      db_.update_job_retry(job.id, next_attempts, current_epoch_seconds() + delay,
                           result.error_message);
      break;
    }
    case JobExecutionResult::Outcome::PermanentFailure:
      Logger::error("[outbox] job #" + std::to_string(job.id) + " (" +
                    outbox_action_to_string(job.action) + " -> " +
                    target_platform_to_string(job.platform) + ", key=" + job.ordering_key +
                    ") permanently halted: " + result.error_message);
      db_.update_job_retry(job.id, max_retries_, current_epoch_seconds(), result.error_message);
      break;
  }
}

}  // namespace syncbot
