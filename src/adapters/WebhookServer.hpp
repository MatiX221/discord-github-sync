#ifndef SYNCBOT_ADAPTERS_WEBHOOK_SERVER_HPP
#define SYNCBOT_ADAPTERS_WEBHOOK_SERVER_HPP

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "models/SyncedTypes.hpp"

namespace httplib {
class Server;
}  // namespace httplib

namespace syncbot {

using SyncEventHandler = std::function<void(SyncEvent)>;
using OAuthCallbackHandler =
    std::function<std::pair<bool, std::string>(const std::string& code, const std::string& state)>;

class WebhookServer {
public:
  WebhookServer(std::string host,
                uint16_t port,
                std::string webhook_secret,
                SyncEventHandler event_handler,
                OAuthCallbackHandler oauth_handler);
  ~WebhookServer();

  WebhookServer(const WebhookServer&) = delete;
  WebhookServer& operator=(const WebhookServer&) = delete;

  void start();
  void stop();

private:
  void register_routes();

  std::string host_;
  uint16_t port_;
  std::string webhook_secret_;
  SyncEventHandler event_handler_;
  OAuthCallbackHandler oauth_handler_;

  std::unique_ptr<httplib::Server> server_;
  std::atomic<bool> running_{false};
  std::thread listen_thread_;
};

}  // namespace syncbot

#endif  // SYNCBOT_ADAPTERS_WEBHOOK_SERVER_HPP
