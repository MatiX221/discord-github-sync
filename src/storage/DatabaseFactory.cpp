#include "storage/DatabaseFactory.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <stdexcept>
#include <string>

#include "config/AppConfig.hpp"
#include "storage/ISyncDatabase.hpp"
#include "storage/SqliteSyncDatabase.hpp"

namespace syncbot {

std::unique_ptr<ISyncDatabase> DatabaseFactory::create(const AppConfig& config) {
  std::string driver = config.db_driver;
  std::transform(driver.begin(), driver.end(), driver.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });

  std::unique_ptr<ISyncDatabase> db;
  if (driver == "sqlite" || driver == "sqlite3") {
    db = std::make_unique<SqliteSyncDatabase>(config.db_uri);
  } else if (driver == "postgres" || driver == "postgresql") {
    throw std::runtime_error(
        "PostgreSQL backend is not enabled in this build (compile with ENABLE_POSTGRES=ON once "
        "implemented)");
  } else if (driver == "mysql") {
    throw std::runtime_error(
        "MySQL backend is not enabled in this build (compile with ENABLE_MYSQL=ON once "
        "implemented)");
  } else if (driver == "mongodb" || driver == "mongo") {
    throw std::runtime_error(
        "MongoDB backend is not enabled in this build (compile with ENABLE_MONGODB=ON once "
        "implemented)");
  } else {
    throw std::runtime_error("Unsupported DB_DRIVER: '" + config.db_driver + "'");
  }

  db->initialize();
  return db;
}

}  // namespace syncbot
