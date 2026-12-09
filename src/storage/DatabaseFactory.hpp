#ifndef SYNCBOT_STORAGE_DATABASE_FACTORY_HPP
#define SYNCBOT_STORAGE_DATABASE_FACTORY_HPP

#include <memory>

#include "config/AppConfig.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

class DatabaseFactory {
public:
  static std::unique_ptr<ISyncDatabase> create(const AppConfig& config);
};

}  // namespace syncbot

#endif  // SYNCBOT_STORAGE_DATABASE_FACTORY_HPP

