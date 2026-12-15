cmake_minimum_required(VERSION 3.22)

set(_syncbot_resolved_version "")
if(DEFINED PROJECT_VERSION AND NOT "${PROJECT_VERSION}" STREQUAL "")
  string(REGEX REPLACE "^v" "" _syncbot_resolved_version "${PROJECT_VERSION}")
endif()

find_package(Git QUIET)
set(_syncbot_git_sha "")
if(DEFINED GIT_COMMIT_SHA AND NOT "${GIT_COMMIT_SHA}" STREQUAL "")
  set(_syncbot_git_sha "${GIT_COMMIT_SHA}")
elseif(Git_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE _syncbot_git_sha
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE _syncbot_git_res
  )
  if(NOT _syncbot_git_res EQUAL 0)
    set(_syncbot_git_sha "")
  endif()
endif()
if("${_syncbot_git_sha}" STREQUAL "")
  set(_syncbot_git_sha "unknown")
endif()

if("${_syncbot_resolved_version}" STREQUAL ""
   AND Git_FOUND
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" describe --tags --exact-match --match "v[0-9]*" HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE _syncbot_exact_tag
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE _syncbot_exact_res
  )
  if(_syncbot_exact_res EQUAL 0 AND NOT "${_syncbot_exact_tag}" STREQUAL "")
    string(REGEX REPLACE "^v" "" _syncbot_resolved_version "${_syncbot_exact_tag}")
  else()
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" describe --tags --abbrev=0 --match "v[0-9]*" HEAD
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
      OUTPUT_VARIABLE _syncbot_latest_tag
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
      RESULT_VARIABLE _syncbot_latest_res
    )
    if(_syncbot_latest_res EQUAL 0 AND NOT "${_syncbot_latest_tag}" STREQUAL "")
      string(REGEX REPLACE "^v" "" _syncbot_base_ver "${_syncbot_latest_tag}")
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-list "${_syncbot_latest_tag}..HEAD" --count
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _syncbot_ahead_count
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _syncbot_ahead_res
      )
      if(_syncbot_ahead_res EQUAL 0 AND _syncbot_ahead_count GREATER 0)
        set(_syncbot_resolved_version "${_syncbot_base_ver}+${_syncbot_ahead_count}")
      else()
        set(_syncbot_resolved_version "${_syncbot_base_ver}")
      endif()
    endif()
  endif()
endif()

set(_syncbot_cmake_version "0.1.0")
if("${_syncbot_resolved_version}" MATCHES "^([0-9]+(\\.[0-9]+){0,3})")
  set(_syncbot_cmake_version "${CMAKE_MATCH_1}")
elseif("${_syncbot_resolved_version}" STREQUAL "")
  set(_syncbot_resolved_version "${_syncbot_cmake_version}")
endif()

project(discord-github-sync VERSION ${_syncbot_cmake_version} LANGUAGES C CXX)

set(PROJECT_VERSION "${_syncbot_resolved_version}")
set(GIT_COMMIT_SHA "${_syncbot_git_sha}")

configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp"
  @ONLY
)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type (Debug, Release, RelWithDebInfo)" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ENABLE_LTO "Enable link-time optimization (LTO/IPO) for Release builds" ON)
option(ENABLE_SANITIZERS "Enable ASan/UBSan sanitizers for non-Release GCC/Clang builds" OFF)
option(BUILD_TESTS "Build unit tests" OFF)

find_package(Threads REQUIRED)

set(SYNCBOT_IPO_SUPPORTED FALSE)
if(ENABLE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT SYNCBOT_IPO_SUPPORTED OUTPUT SYNCBOT_IPO_ERROR)
  if(NOT SYNCBOT_IPO_SUPPORTED)
    message(STATUS "LTO/IPO not supported by toolchain: ${SYNCBOT_IPO_ERROR}")
  endif()
endif()

add_library(sync_build_options INTERFACE)
target_compile_options(sync_build_options INTERFACE
  $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /utf-8>
  $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>

  # Dev (Debug): no optimizations, full debug info, strict warnings as errors
  $<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:MSVC>>:/Od /Zi /RTC1 /WX>
  $<$<AND:$<CONFIG:Debug>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-O0 -g3 -fno-omit-frame-pointer -Wall -Wextra -Werror>
  $<$<AND:$<BOOL:${ENABLE_SANITIZERS}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>,$<NOT:$<CONFIG:Release>>>:-fsanitize=address,undefined -fno-omit-frame-pointer>

  # Prod (Release / RelWithDebInfo): O2, dead-strippable sections, and ELF visibility/PLT optimizations
  $<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>,$<CXX_COMPILER_ID:MSVC>>:/O2 /Oi /Gw>
  $<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-O2 -ffunction-sections -fdata-sections>
  $<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>,$<CXX_COMPILER_ID:GNU>>:-ffat-lto-objects>
  $<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>,$<PLATFORM_ID:Linux>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fvisibility=hidden -fvisibility-inlines-hidden -fno-plt>
  $<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>,$<PLATFORM_ID:Linux>,$<CXX_COMPILER_ID:GNU>>:-fno-semantic-interposition>
  $<$<AND:$<CONFIG:RelWithDebInfo>,$<CXX_COMPILER_ID:MSVC>>:/Zi>
  $<$<AND:$<CONFIG:RelWithDebInfo>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-g>
)
target_compile_definitions(sync_build_options INTERFACE
  $<$<CONFIG:Debug>:SYNCBOT_BUILD_DEV=1>
  $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:NDEBUG>
  $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:SYNCBOT_BUILD_PROD=1>
)
target_link_options(sync_build_options INTERFACE
  $<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>,$<CXX_COMPILER_ID:MSVC>>:/OPT:REF /OPT:ICF>
  $<$<AND:$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-Wl,--gc-sections>
  $<$<AND:$<CONFIG:Release>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-s>
  $<$<AND:$<BOOL:${ENABLE_SANITIZERS}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>,$<NOT:$<CONFIG:Release>>>:-fsanitize=address,undefined>
)

function(syncbot_apply_build_profile target_name)
  target_link_libraries(${target_name} PRIVATE sync_build_options)
  set_target_properties(${target_name} PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION_DEBUG FALSE
  )
  if(SYNCBOT_IPO_SUPPORTED)
    set_target_properties(${target_name} PROPERTIES
      INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
      INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO TRUE
    )
  endif()
endfunction()

add_library(sync_models INTERFACE)
target_include_directories(sync_models INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_BINARY_DIR}/generated
)
target_compile_features(sync_models INTERFACE cxx_std_20)

file(GLOB_RECURSE SYNC_LIB_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER SYNC_LIB_SOURCES EXCLUDE REGEX ".*[/\\\\]main\\.cpp$")

if(SYNC_LIB_SOURCES)
  add_library(sync_bot_lib STATIC ${SYNC_LIB_SOURCES})
  syncbot_apply_build_profile(sync_bot_lib)
  target_link_libraries(sync_bot_lib
    PUBLIC
      sync_models
      Threads::Threads
  )

  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/storage")
    find_package(SQLite3 QUIET)
    if(SQLite3_FOUND)
      if(TARGET SQLite3::SQLite3)
        target_link_libraries(sync_bot_lib PUBLIC SQLite3::SQLite3)
      else()
        target_link_libraries(sync_bot_lib PUBLIC SQLite::SQLite3)
      endif()
    else()
      get_filename_component(_cmake_bin_dir "${CMAKE_COMMAND}" DIRECTORY)
      if(WIN32 AND NOT DEFINED CMAKE_TLS_CAINFO AND EXISTS "${_cmake_bin_dir}/curl-ca-bundle.crt")
        set(CMAKE_TLS_CAINFO "${_cmake_bin_dir}/curl-ca-bundle.crt")
      endif()
      include(FetchContent)
      FetchContent_Declare(
        sqlite3_amalgamation
        URL https://sqlite.org/2024/sqlite-amalgamation-3470200.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
      )
      FetchContent_MakeAvailable(sqlite3_amalgamation)
      add_library(sqlite3_local STATIC "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c")
      target_include_directories(sqlite3_local PUBLIC "${sqlite3_amalgamation_SOURCE_DIR}")
      if(UNIX)
        target_link_libraries(sqlite3_local PUBLIC ${CMAKE_DL_LIBS})
      endif()
      target_link_libraries(sync_bot_lib PUBLIC sqlite3_local)
    endif()

    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(MARIADB_PKG QUIET IMPORTED_TARGET libmariadb)
      if(NOT MARIADB_PKG_FOUND)
        pkg_check_modules(MARIADB_PKG QUIET IMPORTED_TARGET mariadb)
      endif()
    endif()

    if(MARIADB_PKG_FOUND)
      target_link_libraries(sync_bot_lib PUBLIC PkgConfig::MARIADB_PKG)
    else()
      find_path(MYSQL_CLIENT_INCLUDE_DIR
        NAMES mysql.h
        PATH_SUFFIXES mariadb mysql
      )
      find_library(MYSQL_CLIENT_LIBRARY
        NAMES mariadb mariadbclient libmariadb mysqlclient
      )
      if(MYSQL_CLIENT_INCLUDE_DIR AND MYSQL_CLIENT_LIBRARY)
        target_include_directories(sync_bot_lib PUBLIC "${MYSQL_CLIENT_INCLUDE_DIR}")
        target_link_libraries(sync_bot_lib PUBLIC "${MYSQL_CLIENT_LIBRARY}")
      else()
        find_package(ZLIB REQUIRED)
        find_package(OpenSSL REQUIRED)
        include(FetchContent)
        set(WITH_UNIT_TESTS OFF CACHE BOOL "" FORCE)
        set(WITH_CURL OFF CACHE BOOL "" FORCE)
        set(WITH_DOCS OFF CACHE BOOL "" FORCE)
        set(WITH_SSL "OPENSSL" CACHE STRING "" FORCE)
        set(WITH_EXTERNAL_ZLIB ON CACHE BOOL "" FORCE)
        set(INSTALL_PLUGINDIR "lib/mariadb/plugin" CACHE STRING "" FORCE)
        set(CLIENT_PLUGIN_DIALOG "STATIC" CACHE STRING "" FORCE)
        set(CLIENT_PLUGIN_CLIENT_ED25519 "STATIC" CACHE STRING "" FORCE)
        set(CLIENT_PLUGIN_CACHING_SHA2_PASSWORD "STATIC" CACHE STRING "" FORCE)
        set(CLIENT_PLUGIN_SHA256_PASSWORD "STATIC" CACHE STRING "" FORCE)
        set(CLIENT_PLUGIN_MYSQL_CLEAR_PASSWORD "STATIC" CACHE STRING "" FORCE)
        FetchContent_Declare(
          mariadb_connector_c
          GIT_REPOSITORY https://github.com/mariadb-corporation/mariadb-connector-c.git
          GIT_TAG v3.4.9
          GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(mariadb_connector_c)
        target_include_directories(sync_bot_lib PUBLIC
          "${mariadb_connector_c_SOURCE_DIR}/include"
          "${mariadb_connector_c_BINARY_DIR}/include"
        )
        target_link_libraries(sync_bot_lib PUBLIC mariadbclient)
      endif()
    endif()

    find_package(PostgreSQL REQUIRED)
    target_link_libraries(sync_bot_lib PUBLIC PostgreSQL::PostgreSQL)

    if(PkgConfig_FOUND)
      pkg_check_modules(MONGOC_PKG QUIET IMPORTED_TARGET mongoc2)
      if(NOT MONGOC_PKG_FOUND)
        pkg_check_modules(MONGOC_PKG QUIET IMPORTED_TARGET libmongoc-1.0)
      endif()
    endif()

    if(MONGOC_PKG_FOUND)
      target_link_libraries(sync_bot_lib PUBLIC PkgConfig::MONGOC_PKG)
    else()
      find_path(MONGOC_INCLUDE_DIR
        NAMES mongoc/mongoc.h
        PATH_SUFFIXES libmongoc-1.0
      )
      find_path(BSON_INCLUDE_DIR
        NAMES bson/bson.h
        PATH_SUFFIXES libbson-1.0
      )
      find_library(MONGOC_LIBRARY NAMES mongoc2 mongoc-1.0 mongoc)
      find_library(BSON_LIBRARY NAMES bson2 bson-1.0 bson)
      if(MONGOC_INCLUDE_DIR AND BSON_INCLUDE_DIR AND MONGOC_LIBRARY AND BSON_LIBRARY)
        target_include_directories(sync_bot_lib PUBLIC "${MONGOC_INCLUDE_DIR}" "${BSON_INCLUDE_DIR}")
        target_link_libraries(sync_bot_lib PUBLIC "${MONGOC_LIBRARY}" "${BSON_LIBRARY}")
      else()
        find_package(mongoc-1.0 CONFIG QUIET)
        if(mongoc-1.0_FOUND AND TARGET mongo::mongoc_shared)
          target_link_libraries(sync_bot_lib PUBLIC mongo::mongoc_shared)
        elseif(mongoc-1.0_FOUND AND TARGET mongo::mongoc_static)
          target_link_libraries(sync_bot_lib PUBLIC mongo::mongoc_static)
        else()
          find_package(mongoc CONFIG QUIET)
          if(mongoc_FOUND AND TARGET mongoc::mongoc)
            target_link_libraries(sync_bot_lib PUBLIC mongoc::mongoc)
          else()
            message(FATAL_ERROR "Could not find libmongoc / libbson (install mongo-c-driver / libmongoc-dev).")
          endif()
        endif()
      endif()
    endif()
  endif()

  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/auth")
    find_package(OpenSSL REQUIRED)
    target_link_libraries(sync_bot_lib PUBLIC OpenSSL::SSL OpenSSL::Crypto)
  endif()

  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/adapters")
    find_package(dpp CONFIG QUIET)
    if(NOT dpp_FOUND)
      include(FetchContent)
      set(BUILD_VOICE_SUPPORT OFF CACHE BOOL "" FORCE)
      set(DPP_BUILD_TEST OFF CACHE BOOL "" FORCE)
      set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
      FetchContent_Declare(
        dpp
        GIT_REPOSITORY https://github.com/brainboxdotcc/DPP.git
        GIT_TAG v10.1.7
        GIT_SHALLOW TRUE
      )
      FetchContent_MakeAvailable(dpp)

      set(_dpp_discordclient_cpp "${dpp_SOURCE_DIR}/src/dpp/discordclient.cpp")
      if(EXISTS "${_dpp_discordclient_cpp}")
        file(READ "${_dpp_discordclient_cpp}" _dpp_dc_src)
        string(REPLACE "\r\n" "\n" _dpp_dc_norm "${_dpp_dc_src}")
        set(_dpp_dc_old
          "if ((time(nullptr) - this->last_heartbeat_ack) > heartbeat_interval * 2) {\n\t\t\tlog(dpp::ll_warning, \"Missed heartbeat ACK, forcing reconnection to session \" + sessionid);\n\t\t\tmessage_queue.clear();\n\t\t\tclose_socket(sfd);\n\t\t\treturn;\n\t\t}"
        )
        set(_dpp_dc_new
          "const time_t ack_timeout_sec = (heartbeat_interval >= 1000) ? ((static_cast<time_t>(heartbeat_interval) * 2) / 1000) : 2;\n\t\tif (heartbeat_interval > 0 && (time(nullptr) - this->last_heartbeat_ack) > ack_timeout_sec) {\n\t\t\tlog(dpp::ll_warning, \"Missed heartbeat ACK, forcing reconnection to session \" + sessionid);\n\t\t\tmessage_queue.clear();\n\t\t\tthis->close();\n\t\t\treturn;\n\t\t}"
        )
        string(REPLACE "${_dpp_dc_old}" "${_dpp_dc_new}" _dpp_dc_patched "${_dpp_dc_norm}")
        if(NOT _dpp_dc_patched STREQUAL "${_dpp_dc_norm}")
          file(WRITE "${_dpp_discordclient_cpp}" "${_dpp_dc_patched}")
          message(STATUS "Patched DPP discordclient.cpp missed-heartbeat-ACK reconnect handling")
        endif()
      endif()
    endif()

    find_package(httplib CONFIG QUIET)
    if(NOT httplib_FOUND)
      include(FetchContent)
      set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
      set(HTTPLIB_REQUIRE_OPENSSL OFF CACHE BOOL "" FORCE)
      set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
      set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
      set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
      set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
      set(HTTPLIB_USE_NON_BLOCKING_GETADDRINFO OFF CACHE BOOL "" FORCE)
      FetchContent_Declare(
        httplib
        GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
        GIT_TAG v0.26.0
        GIT_SHALLOW TRUE
      )
      FetchContent_MakeAvailable(httplib)
    endif()

    if(TARGET dpp)
      if(NOT BUILD_SHARED_LIBS)
        target_compile_definitions(dpp PUBLIC DPP_STATIC)
      endif()
      target_link_libraries(sync_bot_lib PUBLIC dpp)
    elseif(TARGET dpp::dpp)
      target_link_libraries(sync_bot_lib PUBLIC dpp::dpp)
    elseif(TARGET dppstatic)
      target_link_libraries(sync_bot_lib PUBLIC dppstatic)
    endif()

    foreach(_dpp_tgt IN ITEMS dpp dpp::dpp dppstatic)
      if(TARGET ${_dpp_tgt})
        get_target_property(_dpp_alias ${_dpp_tgt} ALIASED_TARGET)
        if(NOT _dpp_alias)
          get_target_property(_dpp_inc ${_dpp_tgt} INTERFACE_INCLUDE_DIRECTORIES)
          if(_dpp_inc)
            set_target_properties(${_dpp_tgt} PROPERTIES
              INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_dpp_inc}"
            )
          endif()
        endif()
      endif()
    endforeach()

    if(MINGW)
      foreach(_dpp_tgt IN ITEMS dpp dppstatic)
        if(TARGET ${_dpp_tgt})
          target_compile_options(${_dpp_tgt} PRIVATE -fpermissive)
        endif()
      endforeach()
    endif()

    if(TARGET httplib::httplib)
      target_link_libraries(sync_bot_lib PUBLIC httplib::httplib)
    elseif(TARGET httplib)
      target_link_libraries(sync_bot_lib PUBLIC httplib)
    endif()

    if(WIN32)
      target_compile_definitions(sync_bot_lib PUBLIC _WIN32_WINNT=0x0A00 WINVER=0x0A00)
      target_link_libraries(sync_bot_lib PUBLIC ws2_32 crypt32)
    endif()
  endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
  add_executable(discord-github-sync "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
  syncbot_apply_build_profile(discord-github-sync)
  target_link_libraries(discord-github-sync PRIVATE sync_models Threads::Threads)
  if(TARGET sync_bot_lib)
    target_link_libraries(discord-github-sync PRIVATE sync_bot_lib)
  endif()
endif()

if(BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  enable_testing()
  file(GLOB SYNC_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
  foreach(_test_src IN LISTS SYNC_TEST_SOURCES)
    get_filename_component(_test_name "${_test_src}" NAME_WE)
    add_executable(${_test_name} "${_test_src}")
    syncbot_apply_build_profile(${_test_name})
    target_link_libraries(${_test_name} PRIVATE sync_models Threads::Threads)
    if(TARGET sync_bot_lib)
      target_link_libraries(${_test_name} PRIVATE sync_bot_lib)
    endif()
    add_test(NAME ${_test_name} COMMAND ${_test_name})
  endforeach()
endif()
