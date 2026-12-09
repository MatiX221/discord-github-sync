#ifndef SYNCBOT_AUTH_GITHUB_APP_AUTH_PROVIDER_HPP
#define SYNCBOT_AUTH_GITHUB_APP_AUTH_PROVIDER_HPP

#include <openssl/evp.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "auth/IGitHubAuthProvider.hpp"
#include "models/RepoBinding.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

class GitHubAppAuthProvider final : public IGitHubAuthProvider {
public:
  GitHubAppAuthProvider(std::string app_id,
                        const std::filesystem::path& private_key_path,
                        ISyncDatabase& db,
                        TokenExchangePostFn exchange_post_fn);

  static std::unique_ptr<GitHubAppAuthProvider> from_pem_string(
      std::string app_id,
      const std::string& pem_contents,
      ISyncDatabase& db,
      TokenExchangePostFn exchange_post_fn);

  bool supports_mode(AuthMode mode) const noexcept override;

  AuthHeaderResult get_auth_header(
      const std::string& repo_full_name,
      std::optional<AuthMode> preferred_mode = std::nullopt,
      std::optional<int64_t> installation_id = std::nullopt) override;

  std::string create_app_jwt(std::optional<int64_t> now_epoch_override = std::nullopt) const;
  void invalidate_installation_token(int64_t installation_id);

private:
  struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* key) const noexcept {
      if (key != nullptr) {
        EVP_PKEY_free(key);
      }
    }
  };

  struct CachedToken {
    std::string token;
    int64_t expires_at_epoch = 0;
  };

  GitHubAppAuthProvider(std::string app_id,
                        std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> private_key,
                        ISyncDatabase& db,
                        TokenExchangePostFn exchange_post_fn);

  static std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> load_private_key_from_pem(
      const std::string& pem_contents);
  std::string fetch_installation_token(int64_t installation_id, int64_t& out_expires_at);

  std::string app_id_;
  std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> private_key_;
  ISyncDatabase& db_;
  TokenExchangePostFn exchange_post_fn_;

  std::mutex cache_mtx_;
  std::unordered_map<int64_t, CachedToken> installation_tokens_;
};

}  // namespace syncbot

#endif  // SYNCBOT_AUTH_GITHUB_APP_AUTH_PROVIDER_HPP
