#include <dpp/dpp.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "adapters/DiscordAdapter.hpp"
#include "adapters/GitHubClient.hpp"
#include "adapters/WebhookServer.hpp"
#include "auth/GitHubAppAuthProvider.hpp"
#include "auth/HybridAuthProvider.hpp"
#include "auth/PatAuthProvider.hpp"
#include "cli/CliOptions.hpp"
#include "config/AppConfig.hpp"
#include "config/ConfigLoader.hpp"
#include "logging/Logger.hpp"
#include "models/OutboxJob.hpp"
#include "models/SyncedTypes.hpp"
#include "storage/DatabaseFactory.hpp"
#include "storage/ISyncDatabase.hpp"
#include "sync/OutboxWorker.hpp"
#include "sync/SyncCoordinator.hpp"
#include "sync/TagSyncMapper.hpp"
#include "version.hpp"

namespace {

std::atomic<bool> g_shutdown_requested{false};
std::atomic<bool> g_restart_requested{false};
std::atomic<int> g_shutdown_signal{0};
std::atomic<int> g_missed_ack_streak{0};

constexpr int kMaxMissedAckStreakBeforeRestart = 5;

void signal_handler(int signum) {
  g_shutdown_signal.store(signum);
  g_shutdown_requested.store(true);
}

}  // namespace

int main(int argc, char* argv[]) {
  std::cout << std::unitbuf;
  std::cerr << std::unitbuf;

  if (const auto exit_code = syncbot::CliOptions::handle(argc, argv, std::cout, std::cerr)) {
    return *exit_code;
  }

  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);

  bool logger_initialized = false;
  try {
    const syncbot::AppConfig config = syncbot::ConfigLoader::load();
    const std::size_t max_log_bytes =
        static_cast<std::size_t>(config.log_max_size_mb) * 1024ULL * 1024ULL;
    syncbot::Logger::init(config.log_level, config.log_file, max_log_bytes);
    logger_initialized = true;

    syncbot::Logger::info(std::string("Starting discord-github-sync ") +
                          std::string(syncbot::build_info::PROJECT_VERSION) + " (" +
                          std::string(syncbot::build_info::GIT_COMMIT_SHA) + ")");
    syncbot::Logger::info(std::string("Logging initialized (level=") +
                          syncbot::log_level_to_string(config.log_level) + ", file=" +
                          (config.log_file.has_value() ? config.log_file->string() : "disabled") +
                          ")");

    auto db = syncbot::DatabaseFactory::create(config);

    dpp::cluster cluster(config.discord_token,
                         dpp::i_default_intents | dpp::i_message_content | dpp::i_guilds);
    cluster.on_log([](const dpp::log_t& log) {
      if (log.message.find("Missed heartbeat ACK") != std::string::npos) {
        const int streak = g_missed_ack_streak.fetch_add(1) + 1;
        if (streak == kMaxMissedAckStreakBeforeRestart) {
          syncbot::Logger::error(
              "[watchdog] Detected repeated DPP missed heartbeat ACK loop; requesting restart");
          g_restart_requested.store(true);
          g_shutdown_requested.store(true);
        }
      } else if (log.message.find("ready!") != std::string::npos ||
                 log.message.find("Resumed session") != std::string::npos ||
                 log.message.find("Reconnecting shard") != std::string::npos) {
        g_missed_ack_streak.store(0);
      }

      syncbot::LogLevel mapped = syncbot::LogLevel::Info;
      if (log.severity <= dpp::ll_debug) {
        mapped = syncbot::LogLevel::Debug;
      } else if (log.severity == dpp::ll_warning) {
        mapped = syncbot::LogLevel::Warn;
      } else if (log.severity >= dpp::ll_error) {
        mapped = syncbot::LogLevel::Error;
      }
      syncbot::Logger::log(mapped, "[dpp] " + log.message);
    });

    std::unique_ptr<syncbot::PatAuthProvider> pat_provider;
    if (config.has_pat()) {
      pat_provider = std::make_unique<syncbot::PatAuthProvider>(config.github_pat);
    }

    syncbot::GitHubClient* github_client_ptr = nullptr;
    std::unique_ptr<syncbot::GitHubAppAuthProvider> app_provider;
    if (config.has_github_app()) {
      app_provider = std::make_unique<syncbot::GitHubAppAuthProvider>(
          config.github_app_id,
          config.github_app_private_key_path,
          *db,
          [&github_client_ptr](const std::string& url,
                               const std::string& jwt,
                               const std::string& body) -> std::pair<int, std::string> {
            return github_client_ptr->exchange_installation_token(url, jwt, body);
          });
    }

    syncbot::HybridAuthProvider auth_provider(
        std::move(pat_provider), std::move(app_provider), *db);
    syncbot::GitHubClient github_client(cluster, auth_provider);
    github_client_ptr = &github_client;

    syncbot::DiscordAdapter discord_adapter(cluster);
    syncbot::TagSyncMapper tag_mapper(*db);

    syncbot::SyncCoordinator* coordinator_ptr = nullptr;
    syncbot::OutboxWorker outbox_worker(
        *db,
        [&coordinator_ptr](const syncbot::OutboxJob& job) {
          return coordinator_ptr->execute_outbox_job(job);
        },
        config.outbox_max_retries);

    syncbot::SyncCoordinator coordinator(
        config, *db, auth_provider, github_client, discord_adapter, tag_mapper, outbox_worker);
    coordinator_ptr = &coordinator;
    coordinator.wire_discord_events();

    syncbot::WebhookServer webhook_server(
        config.webhook_host,
        config.port,
        config.github_webhook_secret,
        [&coordinator](syncbot::SyncEvent ev) { coordinator.handle_sync_event(std::move(ev)); },
        [&coordinator](const std::string& code, const std::string& state) {
          return coordinator.handle_oauth_callback(code, state);
        });

    outbox_worker.start();
    webhook_server.start();
    coordinator.start_recovery();
    cluster.start(dpp::st_return);

    syncbot::Logger::info("discord-github-sync listening on " + config.webhook_host + ":" +
                          std::to_string(config.port));

    while (!g_shutdown_requested.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    const int shutdown_signal = g_shutdown_signal.load();
    if (g_restart_requested.load()) {
      syncbot::Logger::warn("Shutting down for restart due to gateway watchdog...");
    } else if (shutdown_signal != 0) {
      syncbot::Logger::info("Received signal " + std::to_string(shutdown_signal) +
                            ", shutting down gracefully...");
    } else {
      syncbot::Logger::info("Shutting down gracefully...");
    }
    coordinator.stop_recovery();
    webhook_server.stop();
    outbox_worker.stop();
    cluster.shutdown();
    db->shutdown();
    syncbot::Logger::shutdown();
    return g_restart_requested.load() ? EXIT_FAILURE : EXIT_SUCCESS;
  } catch (const std::exception& ex) {
    if (logger_initialized) {
      syncbot::Logger::error(std::string("Fatal startup error: ") + ex.what());
      syncbot::Logger::shutdown();
    } else {
      std::cerr << "Fatal startup error: " << ex.what() << std::endl;
    }
    return EXIT_FAILURE;
  }
}
