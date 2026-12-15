#ifndef SYNCBOT_CONFIG_CONFIG_LOADER_HPP
#define SYNCBOT_CONFIG_CONFIG_LOADER_HPP

#include <algorithm>
#include <cctype>
#include <charconv>
#include <concepts>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

#include "config/AppConfig.hpp"

namespace syncbot {

class ConfigLoader {
public:
  static AppConfig load();

  template <typename T>
  static T get_required_env(std::string_view name) {
    auto raw = read_env_raw(name);
    if (!raw.has_value() || raw->empty()) {
      throw std::runtime_error("Missing required environment variable: " + std::string(name));
    }
    return parse_value<T>(name, *raw);
  }

  template <typename T>
  static T get_env_with_default(std::string_view name, std::type_identity_t<T> default_value) {
    auto raw = read_env_raw(name);
    if (!raw.has_value() || raw->empty()) {
      return default_value;
    }
    return parse_value<T>(name, *raw);
  }

private:
  static std::optional<std::string> read_env_raw(std::string_view name);

  template <typename T>
  static T parse_value(std::string_view name, std::string_view raw) {
    if constexpr (std::is_same_v<T, std::string>) {
      return std::string(raw);
    } else if constexpr (std::is_same_v<T, std::filesystem::path>) {
      return std::filesystem::path(raw);
    } else if constexpr (std::is_same_v<T, bool>) {
      std::string lower(raw);
      std::transform(lower.begin(), lower.end(), lower.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
        return true;
      }
      if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
        return false;
      }
      throw std::runtime_error("Invalid boolean value for environment variable " +
                               std::string(name) + ": '" + std::string(raw) + "'");
    } else if constexpr (std::integral<T>) {
      T value{};
      const char* begin = raw.data();
      const char* end = raw.data() + raw.size();
      auto [ptr, ec] = std::from_chars(begin, end, value);
      if (ec == std::errc::result_out_of_range) {
        throw std::runtime_error("Out-of-range integer value for environment variable " +
                                 std::string(name) + ": '" + std::string(raw) + "'");
      }
      if (ec != std::errc{} || ptr != end) {
        throw std::runtime_error("Invalid integer value for environment variable " +
                                 std::string(name) + ": '" + std::string(raw) + "'");
      }
      return value;
    } else {
      static_assert(!sizeof(T), "Unsupported type passed to ConfigLoader");
    }
  }
};

}  // namespace syncbot

#endif  // SYNCBOT_CONFIG_CONFIG_LOADER_HPP
