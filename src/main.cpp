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
#include "config/AppConfig.hpp"
#include "config/ConfigLoader.hpp"
#include "models/OutboxJob.hpp"
#include "models/SyncedTypes.hpp"
#include "storage/DatabaseFactory.hpp"
#include "storage/ISyncDatabase.hpp"
#include "sync/OutboxWorker.hpp"
#include "sync/SyncCoordinator.hpp"
#include "sync/TagSyncMapper.hpp"

namespace {

std::atomic<bool> g_shutdown_requested{false};

void signal_handler(int /*signum*/) {
  g_shutdown_requested.store(true);
}

}  // namespace

int main() {
  std::cout << std::unitbuf;
  std::cerr << std::unitbuf;
  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);

  try {
    const syncbot::AppConfig config = syncbot::ConfigLoader::load();
    auto db = syncbot::DatabaseFactory::create(config);

    dpp::cluster cluster(config.discord_token,
                         dpp::i_default_intents | dpp::i_message_content | dpp::i_guilds);
    cluster.on_log([](const dpp::log_t& log) {
      if (log.severity >= dpp::ll_info) {
        std::cout << "[" << dpp::utility::current_date_time() << "] ["
                  << dpp::utility::loglevel(log.severity) << "] " << log.message << std::endl;
      }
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

    std::cout << "discord-github-sync listening on " << config.webhook_host << ":" << config.port
              << std::endl;

    while (!g_shutdown_requested.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    std::cout << "Shutting down gracefully..." << std::endl;
    coordinator.stop_recovery();
    webhook_server.stop();
    outbox_worker.stop();
    cluster.shutdown();
    db->shutdown();
    return EXIT_SUCCESS;
  } catch (const std::exception& ex) {
    std::cerr << "Fatal startup error: " << ex.what() << std::endl;
    return EXIT_FAILURE;
  }
}
