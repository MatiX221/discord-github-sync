#ifndef SYNCBOT_SYNC_OUTBOX_WORKER_HPP
#define SYNCBOT_SYNC_OUTBOX_WORKER_HPP

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "models/OutboxJob.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

struct JobExecutionResult {
  enum class Outcome { Succeeded, RetryableFailure, PermanentFailure };

  Outcome outcome = Outcome::Succeeded;
  std::optional<int64_t> retry_after_seconds;
  std::string error_message;

  static JobExecutionResult ok() {
    return JobExecutionResult{Outcome::Succeeded, std::nullopt, {}};
  }

  static JobExecutionResult retry(std::string err,
                                  std::optional<int64_t> retry_after = std::nullopt) {
    return JobExecutionResult{Outcome::RetryableFailure, retry_after, std::move(err)};
  }

  static JobExecutionResult permanent_error(std::string err) {
    return JobExecutionResult{Outcome::PermanentFailure, std::nullopt, std::move(err)};
  }
};

using JobExecutorFn = std::function<JobExecutionResult(const OutboxJob&)>;
using JobMetadataResolverFn =
    std::function<void(const OutboxJob&, uint64_t& guild_id, std::string& repo_full_name)>;

class OutboxWorker {
public:
  OutboxWorker(ISyncDatabase& db, JobExecutorFn executor, int max_retries = 10,
               int poll_interval_ms = 500);
  ~OutboxWorker();

  OutboxWorker(const OutboxWorker&) = delete;
  OutboxWorker& operator=(const OutboxWorker&) = delete;

  void start();
  void stop();
  void notify();
  void set_metadata_resolver(JobMetadataResolverFn resolver);

  int64_t enqueue(const std::string& ordering_key, TargetPlatform platform, OutboxAction action,
                  const std::string& payload_json, uint64_t guild_id = 0,
                  const std::string& repo_full_name = "");

  static int64_t compute_backoff_seconds(int attempts, std::optional<int64_t> retry_after_seconds);

private:
  void run_loop();
  void process_job(const OutboxJob& job);

  ISyncDatabase& db_;
  JobExecutorFn executor_;
  JobMetadataResolverFn metadata_resolver_;
  int max_retries_;
  int poll_interval_ms_;

  std::atomic<bool> running_{false};
  std::mutex wake_mtx_;
  std::condition_variable wake_cv_;
  bool notified_ = false;
  std::thread worker_thread_;
};

}  // namespace syncbot

#endif  // SYNCBOT_SYNC_OUTBOX_WORKER_HPP
