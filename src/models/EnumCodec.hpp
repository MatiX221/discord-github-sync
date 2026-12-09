#ifndef SYNCBOT_MODELS_ENUM_CODEC_HPP
#define SYNCBOT_MODELS_ENUM_CODEC_HPP

#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace syncbot {

template <typename E, std::size_t N>
struct EnumMapping {
  std::array<std::pair<E, std::string_view>, N> entries;

  constexpr bool has_unique_strings() const {
    for (std::size_t i = 0; i < N; ++i) {
      for (std::size_t j = i + 1; j < N; ++j) {
        if (entries[i].second == entries[j].second) {
          return false;
        }
      }
    }
    return true;
  }

  std::string to_string(E value, std::string_view type_name) const {
    for (const auto& [enumerator, name] : entries) {
      if (enumerator == value) {
        return std::string(name);
      }
    }
    throw std::invalid_argument("Unknown " + std::string(type_name) + " value");
  }

  E from_string(std::string_view value, std::string_view type_name) const {
    for (const auto& [enumerator, name] : entries) {
      if (name == value) {
        return enumerator;
      }
    }
    throw std::invalid_argument("Invalid " + std::string(type_name) + " string: " +
                                std::string(value));
  }
};

#define SYNCBOT_ENUM_DECL_ITEM(Name, Str) Name,
#define SYNCBOT_ENUM_MAP_ITEM(Name, Str) std::pair{EnumCurrent::Name, std::string_view{Str}},

#define SYNCBOT_DEFINE_STRING_ENUM(EnumType, FnPrefix, ITEMS_MACRO)                      \
  enum class EnumType { ITEMS_MACRO(SYNCBOT_ENUM_DECL_ITEM) };                           \
                                                                                         \
  namespace detail {                                                                     \
  inline constexpr auto FnPrefix##_mapping = []() constexpr {                            \
    using EnumCurrent = EnumType;                                                        \
    constexpr std::array entries{ITEMS_MACRO(SYNCBOT_ENUM_MAP_ITEM)};                    \
    return EnumMapping<EnumType, entries.size()>{entries};                               \
  }();                                                                                   \
  static_assert(FnPrefix##_mapping.has_unique_strings(),                                 \
                "Duplicate string mapping in " #EnumType);                               \
  }                                                                                      \
                                                                                         \
  inline std::string FnPrefix##_to_string(EnumType value) {                              \
    return detail::FnPrefix##_mapping.to_string(value, #EnumType);                       \
  }                                                                                      \
                                                                                         \
  inline EnumType FnPrefix##_from_string(std::string_view value) {                       \
    return detail::FnPrefix##_mapping.from_string(value, #EnumType);                     \
  }

}  // namespace syncbot

#endif  // SYNCBOT_MODELS_ENUM_CODEC_HPP
