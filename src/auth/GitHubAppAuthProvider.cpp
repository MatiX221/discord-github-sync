#include "auth/GitHubAppAuthProvider.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "auth/IGitHubAuthProvider.hpp"
#include "logging/Logger.hpp"
#include "models/RepoBinding.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

namespace {

constexpr int64_t kTokenRefreshMarginSec = 120;
constexpr int64_t kDefaultTokenTtlSec = 3600;

[[noreturn]] void throw_logged_error(const std::string& msg) {
  Logger::error("[auth] " + msg);
  throw std::runtime_error(msg);
}

int64_t current_epoch_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string openssl_last_error() {
  unsigned long err = ERR_get_error();
  if (err == 0) {
    return "unknown OpenSSL error";
  }
  char buf[256] = {};
  ERR_error_string_n(err, buf, sizeof(buf));
  return std::string(buf);
}

std::string base64url_encode(const unsigned char* data, std::size_t len) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);

  std::size_t i = 0;
  while (i + 2 < len) {
    uint32_t triple = (static_cast<uint32_t>(data[i]) << 16) |
                      (static_cast<uint32_t>(data[i + 1]) << 8) |
                      static_cast<uint32_t>(data[i + 2]);
    out.push_back(kTable[(triple >> 18) & 0x3F]);
    out.push_back(kTable[(triple >> 12) & 0x3F]);
    out.push_back(kTable[(triple >> 6) & 0x3F]);
    out.push_back(kTable[triple & 0x3F]);
    i += 3;
  }

  const std::size_t rem = len - i;
  if (rem == 1) {
    uint32_t val = static_cast<uint32_t>(data[i]) << 16;
    out.push_back(kTable[(val >> 18) & 0x3F]);
    out.push_back(kTable[(val >> 12) & 0x3F]);
  } else if (rem == 2) {
    uint32_t val =
        (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8);
    out.push_back(kTable[(val >> 18) & 0x3F]);
    out.push_back(kTable[(val >> 12) & 0x3F]);
    out.push_back(kTable[(val >> 6) & 0x3F]);
  }
  return out;
}

std::string base64url_encode(std::string_view text) {
  return base64url_encode(reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

std::string escape_json_string(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (char c : input) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::optional<std::string> extract_json_string_field(std::string_view json, std::string_view key) {
  const std::string needle = "\"" + std::string(key) + "\"";
  std::size_t pos = json.find(needle);
  while (pos != std::string_view::npos) {
    std::size_t cursor = pos + needle.size();
    while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t' ||
                                    json[cursor] == '\r' || json[cursor] == '\n')) {
      ++cursor;
    }
    if (cursor < json.size() && json[cursor] == ':') {
      ++cursor;
      while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t' ||
                                      json[cursor] == '\r' || json[cursor] == '\n')) {
        ++cursor;
      }
      if (cursor < json.size() && json[cursor] == '"') {
        ++cursor;
        std::string value;
        bool escaped = false;
        for (; cursor < json.size(); ++cursor) {
          char c = json[cursor];
          if (escaped) {
            switch (c) {
              case '"':
              case '\\':
              case '/':
                value.push_back(c);
                break;
              case 'n':
                value.push_back('\n');
                break;
              case 'r':
                value.push_back('\r');
                break;
              case 't':
                value.push_back('\t');
                break;
              default:
                value.push_back(c);
                break;
            }
            escaped = false;
          } else if (c == '\\') {
            escaped = true;
          } else if (c == '"') {
            return value;
          } else {
            value.push_back(c);
          }
        }
      }
    }
    pos = json.find(needle, pos + needle.size());
  }
  return std::nullopt;
}

std::optional<int64_t> parse_iso8601_utc(const std::string& iso) {
  std::tm tm{};
  std::istringstream ss(iso);
  ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
  if (ss.fail()) {
    return std::nullopt;
  }
#ifdef _WIN32
  std::time_t t = _mkgmtime(&tm);
#else
  std::time_t t = timegm(&tm);
#endif
  if (t == static_cast<std::time_t>(-1)) {
    return std::nullopt;
  }
  return static_cast<int64_t>(t);
}

std::string read_file_text(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw_logged_error("Failed to open GitHub App private key file: " + path.string());
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

GitHubAppAuthProvider::GitHubAppAuthProvider(std::string app_id,
                                             const std::filesystem::path& private_key_path,
                                             ISyncDatabase& db,
                                             TokenExchangePostFn exchange_post_fn)
    : GitHubAppAuthProvider(std::move(app_id),
                            load_private_key_from_pem(read_file_text(private_key_path)), db,
                            std::move(exchange_post_fn)) {
}

std::unique_ptr<GitHubAppAuthProvider> GitHubAppAuthProvider::from_pem_string(
    std::string app_id, const std::string& pem_contents, ISyncDatabase& db,
    TokenExchangePostFn exchange_post_fn) {
  return std::unique_ptr<GitHubAppAuthProvider>(new GitHubAppAuthProvider(
      std::move(app_id), load_private_key_from_pem(pem_contents), db, std::move(exchange_post_fn)));
}

GitHubAppAuthProvider::GitHubAppAuthProvider(std::string app_id,
                                             std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> private_key,
                                             ISyncDatabase& db,
                                             TokenExchangePostFn exchange_post_fn)
    : app_id_(std::move(app_id)),
      private_key_(std::move(private_key)),
      db_(db),
      exchange_post_fn_(std::move(exchange_post_fn)) {
  if (app_id_.empty()) {
    throw_logged_error("GitHub App ID must not be empty");
  }
  if (!exchange_post_fn_) {
    throw_logged_error("GitHubAppAuthProvider requires a valid token exchange HTTP callback");
  }
  Logger::info("[auth] Initialized GitHub App provider (app_id=" + app_id_ + ")");
}

std::unique_ptr<EVP_PKEY, GitHubAppAuthProvider::EvpPkeyDeleter>
GitHubAppAuthProvider::load_private_key_from_pem(const std::string& pem_contents) {
  if (pem_contents.empty()) {
    throw_logged_error("GitHub App PEM private key is empty");
  }
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
      BIO_new_mem_buf(pem_contents.data(), static_cast<int>(pem_contents.size())), &BIO_free);
  if (!bio) {
    throw_logged_error("Failed to allocate OpenSSL BIO: " + openssl_last_error());
  }

  std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> pkey(
      PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
  if (!pkey) {
    throw_logged_error("Failed to parse RSA private key PEM: " + openssl_last_error());
  }
  return pkey;
}

bool GitHubAppAuthProvider::supports_mode(AuthMode mode) const noexcept {
  return mode == AuthMode::GitHubApp && private_key_ != nullptr;
}

std::string GitHubAppAuthProvider::create_app_jwt(std::optional<int64_t> now_epoch_override) const {
  const int64_t now = now_epoch_override.value_or(current_epoch_seconds());
  const int64_t iat = now - 60;
  const int64_t exp = now + 540;

  const std::string header_json = R"({"alg":"RS256","typ":"JWT"})";
  const std::string payload_json = "{\"iat\":" + std::to_string(iat) +
                                   ",\"exp\":" + std::to_string(exp) + ",\"iss\":\"" +
                                   escape_json_string(app_id_) + "\"}";

  const std::string signing_input =
      base64url_encode(header_json) + "." + base64url_encode(payload_json);

  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md_ctx(EVP_MD_CTX_new(),
                                                                 &EVP_MD_CTX_free);
  if (!md_ctx) {
    throw_logged_error("EVP_MD_CTX_new failed: " + openssl_last_error());
  }

  if (EVP_DigestSignInit(md_ctx.get(), nullptr, EVP_sha256(), nullptr, private_key_.get()) != 1) {
    throw_logged_error("EVP_DigestSignInit failed: " + openssl_last_error());
  }
  if (EVP_DigestSignUpdate(md_ctx.get(), signing_input.data(), signing_input.size()) != 1) {
    throw_logged_error("EVP_DigestSignUpdate failed: " + openssl_last_error());
  }

  std::size_t sig_len = 0;
  if (EVP_DigestSignFinal(md_ctx.get(), nullptr, &sig_len) != 1) {
    throw_logged_error("EVP_DigestSignFinal (length) failed: " + openssl_last_error());
  }

  std::vector<unsigned char> signature(sig_len);
  if (EVP_DigestSignFinal(md_ctx.get(), signature.data(), &sig_len) != 1) {
    throw_logged_error("EVP_DigestSignFinal failed: " + openssl_last_error());
  }
  signature.resize(sig_len);
  Logger::debug("[auth] Generated GitHub App JWT (app_id=" + app_id_ + ")");

  return signing_input + "." + base64url_encode(signature.data(), signature.size());
}

void GitHubAppAuthProvider::invalidate_installation_token(int64_t installation_id) {
  std::lock_guard<std::mutex> lock(cache_mtx_);
  if (installation_tokens_.erase(installation_id) > 0) {
    Logger::warn("[auth] Invalidated cached installation token (installation=" +
                 std::to_string(installation_id) + ")");
  }
}

std::string GitHubAppAuthProvider::fetch_installation_token(int64_t installation_id,
                                                            int64_t& out_expires_at) {
  Logger::debug("[auth] Exchanging App JWT for installation token (installation=" +
                std::to_string(installation_id) + ")");
  const std::string jwt = create_app_jwt();
  const std::string url = "https://api.github.com/app/installations/" +
                          std::to_string(installation_id) + "/access_tokens";

  auto [status, body] = exchange_post_fn_(url, jwt, "{}");
  if (status < 200 || status >= 300) {
    Logger::error("[auth] Installation token exchange failed (installation=" +
                  std::to_string(installation_id) + ", HTTP " + std::to_string(status) + ")");
    throw std::runtime_error("GitHub installation token exchange failed (HTTP " +
                             std::to_string(status) + "): " + body);
  }

  auto token = extract_json_string_field(body, "token");
  if (!token.has_value() || token->empty()) {
    Logger::error("[auth] Installation token response missing 'token' (installation=" +
                  std::to_string(installation_id) + ")");
    throw std::runtime_error("GitHub installation token response missing 'token' field");
  }

  const int64_t now = current_epoch_seconds();
  out_expires_at = now + kDefaultTokenTtlSec;
  if (auto expires_str = extract_json_string_field(body, "expires_at")) {
    if (auto parsed = parse_iso8601_utc(*expires_str)) {
      out_expires_at = *parsed;
    }
  }
  return *token;
}

AuthHeaderResult GitHubAppAuthProvider::get_auth_header(const std::string& repo_full_name,
                                                        std::optional<AuthMode> preferred_mode,
                                                        std::optional<int64_t> installation_id) {
  if (preferred_mode.has_value() && *preferred_mode != AuthMode::GitHubApp) {
    throw_logged_error("GitHubAppAuthProvider does not support PAT authentication");
  }

  std::optional<int64_t> resolved_id = installation_id;
  if (!resolved_id.has_value()) {
    resolved_id = db_.find_installation_id(repo_full_name);
  }
  if (!resolved_id.has_value()) {
    throw_logged_error("No GitHub App installation ID found for repository: " + repo_full_name);
  }

  const int64_t now = current_epoch_seconds();
  {
    std::lock_guard<std::mutex> lock(cache_mtx_);
    auto it = installation_tokens_.find(*resolved_id);
    if (it != installation_tokens_.end() &&
        it->second.expires_at_epoch - kTokenRefreshMarginSec > now) {
      Logger::debug("[auth] Using cached installation token (installation=" +
                    std::to_string(*resolved_id) + ", repo=" + repo_full_name + ")");
      return AuthHeaderResult{"Bearer " + it->second.token, AuthMode::GitHubApp};
    }
  }

  int64_t expires_at = 0;
  std::string fresh_token = fetch_installation_token(*resolved_id, expires_at);

  {
    std::lock_guard<std::mutex> lock(cache_mtx_);
    installation_tokens_[*resolved_id] = CachedToken{fresh_token, expires_at};
  }
  Logger::debug("[auth] Cached refreshed installation token (installation=" +
                std::to_string(*resolved_id) + ", repo=" + repo_full_name + ")");
  return AuthHeaderResult{"Bearer " + fresh_token, AuthMode::GitHubApp};
}

}  // namespace syncbot
