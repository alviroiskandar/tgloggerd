# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.16)

project(tgloggerd
	VERSION 0.1.0
	DESCRIPTION "Telegram logger daemon"
	LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

# Write build/compile_commands.json for clangd and other tools. A normal
# variable, so the empty cache entry TDLib's build loads does not turn it
# off for our own targets.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
endif()

# Build TDLib from the submodule.
add_subdirectory(submodules/td EXCLUDE_FROM_ALL)

# Build MySQL Connector/C++ from the submodule. Only the legacy JDBC API
# (connector-jdbc, classic protocol) is needed; it wraps libmysqlclient.
set(WITH_JDBC ON CACHE BOOL "Build the Connector/C++ legacy JDBC API" FORCE)
set(WITH_SSL system CACHE STRING "Use the system OpenSSL for Connector/C++" FORCE)
add_subdirectory(submodules/mysql-connector-cpp EXCLUDE_FROM_ALL)
# When consumed via add_subdirectory (rather than an install), the JDBC
# public headers are not staged, so expose the in-tree header locations
# (both the source headers and the generated cppconn headers) to anything
# that links connector-jdbc.
target_include_directories(connector-jdbc INTERFACE
	"${MySQL_CONCPP_SOURCE_DIR}/jdbc"
	"${MySQL_CONCPP_SOURCE_DIR}/jdbc/driver"
	"${MySQL_CONCPP_BINARY_DIR}/jdbc"
	"${MySQL_CONCPP_BINARY_DIR}/jdbc/cppconn")

add_executable(tgloggerd
	src/main.c
	src/mysql/ConnectionPool.cpp
	src/mysql/ConnectionPool.hpp
	src/mysql/Database.cpp
	src/mysql/Database.hpp
	src/tgloggerd/DB.cpp
	src/tgloggerd/DB.hpp
	src/tgloggerd/models/User.hpp
	src/tgloggerd/models/User.cpp
	src/tgloggerd/models/ContactName.hpp
	src/tgloggerd/models/ContactName.cpp
	src/tgloggerd/models/ContactLookup.cpp
	src/tgloggerd/models/File.hpp
	src/tgloggerd/models/File.cpp
	src/tgloggerd/models/FileAccess.cpp
	src/tgloggerd/models/FileEvict.cpp
	src/tgloggerd/models/FileFetch.cpp
	src/tgloggerd/models/Group.hpp
	src/tgloggerd/models/Group.cpp
	src/tgloggerd/models/Message.hpp
	src/tgloggerd/models/Message.cpp
	src/tgloggerd/models/PrivateMessage.hpp
	src/tgloggerd/models/PrivateMessage.cpp
	src/tgloggerd/models/GroupMessage.hpp
	src/tgloggerd/models/GroupMessage.cpp
	src/tgloggerd/models/GroupAdmin.hpp
	src/tgloggerd/models/GroupAdmin.cpp
	src/tgloggerd/models/Backfill.hpp
	src/tgloggerd/models/Poll.hpp
	src/tgloggerd/models/Poll.cpp
	src/tgloggerd/models/ForumTopic.hpp
	src/tgloggerd/models/ForumTopic.cpp
	src/tgloggerd/models/Emoji.hpp
	src/tgloggerd/models/Emoji.cpp
	src/tgloggerd/models/Community.hpp
	src/tgloggerd/models/Community.cpp
	src/tgloggerd/models/Stills.cpp
	src/tgloggerd/models/Backfill.cpp
	src/tgloggerd/helpers/common.c
	src/tgloggerd/helpers/common.h
	src/tgloggerd/helpers/log.c
	src/tgloggerd/helpers/log.h
	src/tgloggerd/ThreadPool.cpp
	src/tgloggerd/ThreadPool.hpp
	src/tgloggerd/BlobPublish.cpp
	src/tgloggerd/BlobPublish.hpp
	src/tgloggerd/PhotoApi.cpp
	src/tgloggerd/PhotoApi.hpp
	src/tgloggerd/EmojiApi.cpp
	src/tgloggerd/EmojiApi.hpp
	src/tgloggerd/EmojiBackend.cpp
	src/tgloggerd/MessageExtract.cpp
	src/tgloggerd/MessageExtract.hpp
	src/tgloggerd/EmojiExtract.cpp
	src/tgloggerd/EmojiExtract.hpp
	src/tgloggerd/CommunityExtract.cpp
	src/tgloggerd/CommunityExtract.hpp
	src/tgloggerd/TDLib.cpp
	src/tgloggerd/TDLib.hpp
	src/tgloggerd/FileToken.cpp
	src/tgloggerd/FileToken.hpp
	src/tgloggerd/InternalApi.cpp
	src/tgloggerd/InternalApi.hpp
	src/tgloggerd/FileApi.cpp
	src/tgloggerd/FileApi.hpp
	src/tgloggerd/BotWatch.cpp
	src/tgloggerd/BotWatch.hpp
	src/tgloggerd/EventBus.cpp
	src/tgloggerd/EventBus.hpp
	src/tgloggerd/EventApi.cpp
	src/tgloggerd/EventApi.hpp
	src/tgloggerd/FetchState.cpp
	src/tgloggerd/FetchState.hpp
	src/tgloggerd/FileFetcher.cpp
	src/tgloggerd/FileFetcher.hpp
	src/tgloggerd/FileIds.hpp
	src/tgloggerd/FileIndex.hpp
	src/tgloggerd/RecentDeletes.hpp
	src/tgloggerd/FileTouches.hpp
	src/tgloggerd/ChatRef.cpp
	src/tgloggerd/ChatRef.hpp
	src/tgloggerd/ChatApi.cpp
	src/tgloggerd/ChatApi.hpp
	src/tgloggerd/ChatRecheck.cpp
	src/tgloggerd/ChatRecheck.hpp
	src/tgloggerd/RecheckApi.cpp
	src/tgloggerd/RecheckApi.hpp
	src/tgloggerd/RecheckBackend.cpp
	src/tgloggerd/ContactLookup.cpp
	src/tgloggerd/ContactLookup.hpp
	src/tgloggerd/ContactApi.cpp
	src/tgloggerd/ContactApi.hpp
	src/tgloggerd/DiscordClient.cpp
	src/tgloggerd/DiscordClient.hpp
	src/tgloggerd/DiscordForwarder.cpp
	src/tgloggerd/DiscordForwarder.hpp
	src/tgloggerd/WebhookLanes.cpp
	src/tgloggerd/WebhookLanes.hpp
	src/tgloggerd/DiscordJournal.cpp
	src/tgloggerd/DiscordJournal.hpp
	src/tgloggerd/ForwardFilter.cpp
	src/tgloggerd/ForwardFilter.hpp
	src/tgloggerd/StoragePath.hpp
	src/tgloggerd/StorageJanitor.cpp
	src/tgloggerd/StorageJanitor.hpp
	src/tgloggerd/StorageApi.cpp
	src/tgloggerd/StorageApi.hpp
	src/tgloggerd/StillsClient.cpp
	src/tgloggerd/StillsClient.hpp
	src/tgloggerd/StillsWorker.cpp
	src/tgloggerd/StillsWorker.hpp
	src/tgloggerd/StatusApi.cpp
	src/tgloggerd/StatusApi.hpp
	src/tgloggerd/Shutdown.cpp
	src/tgloggerd/Shutdown.hpp
	src/tgloggerd/MessageIds.hpp
	src/tgloggerd/StoreHolds.hpp
	src/tgloggerd/tgloggerd_extern.cpp
	src/tgloggerd/tgloggerd_extern.h
	src/tgloggerd/TgLoggerd.cpp
	src/tgloggerd/TgLoggerd.hpp)

target_include_directories(tgloggerd PRIVATE src)
target_compile_definitions(tgloggerd PRIVATE _GNU_SOURCE)
target_compile_options(tgloggerd PRIVATE
	-Wall
	-Wextra)

# Link against the static TDLib C++ client interface (td::ClientManager).
# This also propagates the TDLib include directories so its interface
# headers can be included from TDLib.cpp. connector-jdbc is the MySQL
# Connector/C++ legacy JDBC library. OpenSSL::Crypto provides SHA-256 for
# hashing downloaded files.
#
# 3.5 at least: 1.1.1 and earlier carry the OpenSSL/SSLeay licence, which
# no version of the GPL can be combined with, and 3.0 to 3.4 are out of
# upstream support; 3.5 is the long-term-support series
# (docs/licensing-open-issues.md, item 1). TDLib's own find_package(OpenSSL)
# runs first and caches what it finds, so this also checks the library TDLib
# links.
find_package(OpenSSL 3.5 REQUIRED)
# libcurl (HTTPS) for the Discord webhook forwarder.
find_package(CURL REQUIRED)
# libsodium: the daemon mints the web's /files/<token> URLs for Discord
# avatar/media links, using the same construction as the web service
# (webapi/internal/auth/filetoken.go).
find_package(PkgConfig REQUIRED)
pkg_check_modules(SODIUM REQUIRED libsodium)
# std::thread in the background worker/file pools needs the platform threads
# library explicitly, rather than relying on it arriving transitively.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
# The internal API (src/tgloggerd/InternalApi.cpp) serves HTTP with
# Boost.Beast/Asio, which are header-only: nothing links a Boost binary.
# Only InternalApi.cpp includes them. Its JSON is nlohmann-json.
# CONFIG: Boost's own BoostConfig.cmake. CMake 3.30 and later deprecate the
# FindBoost module (policy CMP0167) and warn on every configure that uses it.
find_package(Boost CONFIG QUIET)
if(NOT Boost_FOUND)
	# Ubuntu's libboost-dev does not always ship a CMake config; the
	# headers are all that is needed, so locate them directly.
	find_path(Boost_INCLUDE_DIRS boost/beast/http.hpp)
	if(NOT Boost_INCLUDE_DIRS)
		message(FATAL_ERROR
			"Boost.Beast headers not found. Install libboost-dev.")
	endif()
endif()
find_package(nlohmann_json 3 REQUIRED)
target_link_libraries(tgloggerd PRIVATE Td::TdStatic tdjson_private connector-jdbc OpenSSL::Crypto CURL::libcurl ${SODIUM_LIBRARIES} Threads::Threads nlohmann_json::nlohmann_json)
target_include_directories(tgloggerd PRIVATE ${SODIUM_INCLUDE_DIRS} ${Boost_INCLUDE_DIRS})

# The logger writes a line only at or above its level (helpers/log.c); not
# part of the default build:
#   cmake --build build --target log_level_test && build/log_level_test
add_executable(log_level_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/log_level_test.c
	src/tgloggerd/helpers/log.c)
target_include_directories(log_level_test PRIVATE src)
target_compile_options(log_level_test PRIVATE -Wall -Wextra)

# BotWatch over a fake read of the bots; not part of the default build:
#   cmake --build build --target bot_watch_test && build/bot_watch_test
add_executable(bot_watch_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/bot_watch_test.cpp
	src/tgloggerd/BotWatch.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(bot_watch_test PRIVATE src)
target_link_libraries(bot_watch_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# GET /v1/status over a real InternalApi on loopback with a fake TDLib
# state; not part of the default build:
#   cmake --build build --target status_api_test && build/status_api_test
add_executable(status_api_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/status_api_test.cpp
	src/tgloggerd/StatusApi.cpp
	src/tgloggerd/InternalApi.cpp
	src/tgloggerd/ThreadPool.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(status_api_test PRIVATE src
	${SODIUM_INCLUDE_DIRS} ${Boost_INCLUDE_DIRS})
target_compile_options(status_api_test PRIVATE -Wall -Wextra)
target_link_libraries(status_api_test PRIVATE connector-jdbc
	${SODIUM_LIBRARIES} nlohmann_json::nlohmann_json Threads::Threads)

# message_extra_files() over hand-built TDLib messages; not part of the
# default build:
#   cmake --build build --target extra_files_test && build/extra_files_test
add_executable(extra_files_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/extra_files_test.cpp
	src/tgloggerd/MessageExtract.cpp)
target_include_directories(extra_files_test PRIVATE src)
target_compile_options(extra_files_test PRIVATE -Wall -Wextra)
target_link_libraries(extra_files_test PRIVATE Td::TdStatic tdjson_private
	nlohmann_json::nlohmann_json Threads::Threads)

# Which parts of a message each forwarding flag lets through to Discord
# (no TDLib, no database); not part of the default build:
#   cmake --build build --target forward_filter_test && build/forward_filter_test
add_executable(forward_filter_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/forward_filter_test.cpp
	src/tgloggerd/ForwardFilter.cpp)
target_include_directories(forward_filter_test PRIVATE src)
target_compile_options(forward_filter_test PRIVATE -Wall -Wextra)

# How a rich message is stored (text, content_extra, the media in its
# blocks) over hand-built TDLib objects; not part of the default build:
#   cmake --build build --target rich_message_test && build/rich_message_test
add_executable(rich_message_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/rich_message_test.cpp
	src/tgloggerd/MessageExtract.cpp)
target_include_directories(rich_message_test PRIVATE src)
target_compile_options(rich_message_test PRIVATE -Wall -Wextra)
target_link_libraries(rich_message_test PRIVATE Td::TdStatic tdjson_private
	nlohmann_json::nlohmann_json Threads::Threads)

# How a link preview's type is stored (extra, its own medium, the target
# of a message link) over hand-built TDLib objects; not part of the
# default build:
#   cmake --build build --target link_preview_test && build/link_preview_test
add_executable(link_preview_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/link_preview_test.cpp
	src/tgloggerd/MessageExtract.cpp)
target_include_directories(link_preview_test PRIVATE src)
target_compile_options(link_preview_test PRIVATE -Wall -Wextra)
target_link_libraries(link_preview_test PRIVATE Td::TdStatic tdjson_private
	nlohmann_json::nlohmann_json Threads::Threads)

# The custom emoji and message effect routes over a real listener, with
# stand-ins for the tables and TDLib; not part of the default build:
#   cmake --build build --target emoji_api_test && build/emoji_api_test
add_executable(emoji_api_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/emoji_api_test.cpp
	src/tgloggerd/EmojiApi.cpp
	src/tgloggerd/EmojiExtract.cpp
	src/tgloggerd/ChatRef.cpp
	src/tgloggerd/InternalApi.cpp
	src/tgloggerd/ThreadPool.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(emoji_api_test PRIVATE src
	${SODIUM_INCLUDE_DIRS} ${Boost_INCLUDE_DIRS})
target_compile_options(emoji_api_test PRIVATE -Wall -Wextra)
target_link_libraries(emoji_api_test PRIVATE Td::TdStatic tdjson_private
	connector-jdbc ${SODIUM_LIBRARIES} nlohmann_json::nlohmann_json
	Threads::Threads)

# How a chat background change and an animated chat photo are stored
# (content_extra, the files beyond the main one) over hand-built TDLib
# objects; not part of the default build:
#   cmake --build build --target chat_background_test && build/chat_background_test
add_executable(chat_background_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/chat_background_test.cpp
	src/tgloggerd/MessageExtract.cpp)
target_include_directories(chat_background_test PRIVATE src)
target_compile_options(chat_background_test PRIVATE -Wall -Wextra)
target_link_libraries(chat_background_test PRIVATE Td::TdStatic tdjson_private
	nlohmann_json::nlohmann_json Threads::Threads)

# How gift service messages are stored (curated keys, their stickers)
# over hand-built TDLib objects; not part of the default build:
#   cmake --build build --target gift_test && build/gift_test
add_executable(gift_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/gift_test.cpp
	src/tgloggerd/MessageExtract.cpp)
target_include_directories(gift_test PRIVATE src)
target_compile_options(gift_test PRIVATE -Wall -Wextra)
target_link_libraries(gift_test PRIVATE Td::TdStatic tdjson_private
	nlohmann_json::nlohmann_json Threads::Threads)

# What the community tables keep of TDLib's community, its full info
# and the service lines naming one, over hand-built TDLib objects; not
# part of the default build:
#   cmake --build build --target community_test && build/community_test
add_executable(community_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/community_test.cpp
	src/tgloggerd/CommunityExtract.cpp)
target_include_directories(community_test PRIVATE src)
target_compile_options(community_test PRIVATE -Wall -Wextra)
target_link_libraries(community_test PRIVATE Td::TdStatic tdjson_private
	Threads::Threads)

# The community upserts and chat-list replacement against a throwaway
# MySQL with every migration applied (TGL_TEST_MYSQL_* in the test's
# header); not part of the default build:
#   cmake --build build --target community_db_test && build/community_db_test
file(GLOB TGLOGGERD_MODEL_SOURCES src/tgloggerd/models/*.cpp)
add_executable(community_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/community_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(community_db_test PRIVATE src)
target_compile_options(community_db_test PRIVATE -Wall -Wextra)
target_link_libraries(community_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# The chat recheck's queue limits, deletion selection and restart
# catch-up over plain data; not part of the default build:
#   cmake --build build --target chat_recheck_test && build/chat_recheck_test
add_executable(chat_recheck_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/chat_recheck_test.cpp
	src/tgloggerd/ChatRecheck.cpp)
target_include_directories(chat_recheck_test PRIVATE src)
target_compile_options(chat_recheck_test PRIVATE -Wall -Wextra)

# POST /v1/chats/{chat_id}/recheck over a real loopback listener with
# stand-ins for TDLib, the database and the queue's clock; not part of
# the default build:
#   cmake --build build --target recheck_api_test && build/recheck_api_test
add_executable(recheck_api_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/recheck_api_test.cpp
	src/tgloggerd/RecheckApi.cpp
	src/tgloggerd/ChatRecheck.cpp
	src/tgloggerd/InternalApi.cpp
	src/tgloggerd/ThreadPool.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(recheck_api_test PRIVATE src
	${SODIUM_INCLUDE_DIRS} ${Boost_INCLUDE_DIRS})
target_compile_options(recheck_api_test PRIVATE -Wall -Wextra)
target_link_libraries(recheck_api_test PRIVATE connector-jdbc
	${SODIUM_LIBRARIES} nlohmann_json::nlohmann_json Threads::Threads)

# What a chat recheck reads and marks in the message tables, and the
# plans of its reads, against a throwaway MySQL with every migration
# applied (TGL_TEST_MYSQL_* as community_db_test); not part of the
# default build:
#   cmake --build build --target chat_recheck_db_test && build/chat_recheck_db_test
add_executable(chat_recheck_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/chat_recheck_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(chat_recheck_db_test PRIVATE src)
target_compile_options(chat_recheck_db_test PRIVATE -Wall -Wextra)
target_link_libraries(chat_recheck_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# The video of an animated profile or group photo in the photo history,
# against a throwaway MySQL with every migration applied
# (TGL_TEST_MYSQL_* in the test's header); not part of the default build:
#   cmake --build build --target photo_history_db_test && build/photo_history_db_test
add_executable(photo_history_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/photo_history_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(photo_history_db_test PRIVATE src)
target_compile_options(photo_history_db_test PRIVATE -Wall -Wextra)
target_link_libraries(photo_history_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# Which messages the old-row thumbnail pass re-reads, and the plan of
# that read, against a throwaway MySQL with every migration applied
# (TGL_TEST_MYSQL_* as community_db_test); not part of the default build:
#   cmake --build build --target thumbnails_db_test && build/thumbnails_db_test
add_executable(thumbnails_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/thumbnails_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(thumbnails_db_test PRIVATE src)
target_compile_options(thumbnails_db_test PRIVATE -Wall -Wextra)
target_link_libraries(thumbnails_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# A stored file's row and its blob agree on the extension (models/File.cpp),
# against a throwaway MySQL with every migration applied (TGL_TEST_MYSQL_*
# as community_db_test); not part of the default build:
#   cmake --build build --target file_ext_db_test && build/file_ext_db_test
add_executable(file_ext_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/file_ext_db_test.cpp
	src/tgloggerd/BlobPublish.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(file_ext_db_test PRIVATE src)
target_compile_options(file_ext_db_test PRIVATE -Wall -Wextra)
target_link_libraries(file_ext_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# Which row a file goes to when a row with its unique id exists
# (models/File.cpp), against a throwaway MySQL with every migration
# applied (TGL_TEST_MYSQL_* as community_db_test); not part of the
# default build:
#   cmake --build build --target file_unique_db_test && build/file_unique_db_test
add_executable(file_unique_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/file_unique_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(file_unique_db_test PRIVATE src)
target_compile_options(file_unique_db_test PRIVATE -Wall -Wextra)
target_link_libraries(file_unique_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# Which messages are linked to another message's file (DB.cpp), against
# a throwaway MySQL with every migration applied (TGL_TEST_MYSQL_* as
# community_db_test); not part of the default build:
#   cmake --build build --target shared_file_db_test && build/shared_file_db_test
add_executable(shared_file_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/shared_file_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(shared_file_db_test PRIVATE src)
target_compile_options(shared_file_db_test PRIVATE -Wall -Wextra)
target_link_libraries(shared_file_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# A file linked without a download counts as used as of the message's date
# (FileTouches.hpp, DB::touchFilesAt), against a throwaway MySQL with every
# migration applied (TGL_TEST_MYSQL_* as community_db_test); not part of
# the default build:
#   cmake --build build --target file_touch_db_test && build/file_touch_db_test
add_executable(file_touch_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/file_touch_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(file_touch_db_test PRIVATE src)
target_compile_options(file_touch_db_test PRIVATE -Wall -Wextra)
target_link_libraries(file_touch_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# What DB::upsertGroup and DB::upsertUser write when little or nothing
# is new, against a throwaway MySQL with every migration applied
# (TGL_TEST_MYSQL_* as community_db_test); not part of the default build:
#   cmake --build build --target group_user_upsert_db_test && build/group_user_upsert_db_test
add_executable(group_user_upsert_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/group_user_upsert_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(group_user_upsert_db_test PRIVATE src)
target_compile_options(group_user_upsert_db_test PRIVATE -Wall -Wextra)
target_link_libraries(group_user_upsert_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# ContactLookup over a fake Telegram and journal; not part of the
# default build:
#   cmake --build build --target contact_lookup_test && build/contact_lookup_test
add_executable(contact_lookup_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/contact_lookup_test.cpp
	src/tgloggerd/ContactLookup.cpp
	src/tgloggerd/models/ContactName.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(contact_lookup_test PRIVATE src)
target_compile_options(contact_lookup_test PRIVATE -Wall -Wextra)
target_link_libraries(contact_lookup_test PRIVATE Threads::Threads)

# One real StorageJanitor sweep against a throwaway MySQL with every
# migration applied (TGL_TEST_MYSQL_*); not part of the default build:
#   cmake --build build --target janitor_db_test && build/janitor_db_test
add_executable(janitor_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/janitor_db_test.cpp
	src/tgloggerd/StorageJanitor.cpp
	src/tgloggerd/BlobPublish.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(janitor_db_test PRIVATE src)
target_compile_options(janitor_db_test PRIVATE -Wall -Wextra)
target_link_libraries(janitor_db_test PRIVATE connector-jdbc
	OpenSSL::Crypto nlohmann_json::nlohmann_json Threads::Threads)

# The document a TDLib file id names (FileIds.hpp); not part of the
# default build:
#   cmake --build build --target file_ids_test && build/file_ids_test
add_executable(file_ids_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/file_ids_test.cpp)
target_include_directories(file_ids_test PRIVATE src)
target_compile_options(file_ids_test PRIVATE -Wall -Wextra)

# Which recorded row the in-memory file index (FileIndex.hpp) links a
# file to; not part of the default build:
#   cmake --build build --target file_index_test && build/file_index_test
add_executable(file_index_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/file_index_test.cpp)
target_include_directories(file_index_test PRIVATE src)
target_compile_options(file_index_test PRIVATE -Wall -Wextra)

# The extension a stored file gets and where its blob lives
# (StoragePath.hpp); not part of the default build:
#   cmake --build build --target storage_path_test && build/storage_path_test
add_executable(storage_path_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/storage_path_test.cpp)
target_include_directories(storage_path_test PRIVATE src)
target_compile_options(storage_path_test PRIVATE -Wall -Wextra)

# The Discord forwarder's set of recently deleted messages
# (RecentDeletes.hpp); not part of the default build:
#   cmake --build build --target recent_deletes_test && build/recent_deletes_test
add_executable(recent_deletes_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/recent_deletes_test.cpp)
target_include_directories(recent_deletes_test PRIVATE src)
target_compile_options(recent_deletes_test PRIVATE -Wall -Wextra)

# The queue per webhook of the Discord forwarder (WebhookLanes.hpp); not
# part of the default build:
#   cmake --build build --target webhook_lanes_test && build/webhook_lanes_test
add_executable(webhook_lanes_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/webhook_lanes_test.cpp
	src/tgloggerd/WebhookLanes.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(webhook_lanes_test PRIVATE src)
target_compile_options(webhook_lanes_test PRIVATE -Wall -Wextra)
target_link_libraries(webhook_lanes_test PRIVATE Threads::Threads)

# How the Discord forwarder's unfinished jobs are stored
# (DiscordJournal.hpp), over a fake table; not part of the default build:
#   cmake --build build --target discord_journal_test && build/discord_journal_test
add_executable(discord_journal_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/discord_journal_test.cpp
	src/tgloggerd/DiscordJournal.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(discord_journal_test PRIVATE src)
target_compile_options(discord_journal_test PRIVATE -Wall -Wextra)
target_link_libraries(discord_journal_test PRIVATE Threads::Threads)

# The Discord forwarder under rate limits, posting to a stand-in for
# Discord on loopback, against a throwaway MySQL with every migration
# applied (TGL_TEST_MYSQL_*); not part of the default build:
#   cmake --build build --target discord_forwarder_db_test && build/discord_forwarder_db_test
add_executable(discord_forwarder_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/discord_forwarder_db_test.cpp
	src/tgloggerd/DiscordForwarder.cpp
	src/tgloggerd/DiscordClient.cpp
	src/tgloggerd/WebhookLanes.cpp
	src/tgloggerd/DiscordJournal.cpp
	src/tgloggerd/ForwardFilter.cpp
	src/tgloggerd/FileToken.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(discord_forwarder_db_test PRIVATE src
	${SODIUM_INCLUDE_DIRS})
target_compile_options(discord_forwarder_db_test PRIVATE -Wall -Wextra)
target_link_libraries(discord_forwarder_db_test PRIVATE connector-jdbc
	OpenSSL::Crypto CURL::libcurl ${SODIUM_LIBRARIES}
	nlohmann_json::nlohmann_json Threads::Threads)

# Which name columns and name history rows a user report gives
# (models::planUserName); not part of the default build:
#   cmake --build build --target contact_name_test && build/contact_name_test
add_executable(contact_name_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/contact_name_test.cpp
	src/tgloggerd/models/ContactName.cpp)
target_include_directories(contact_name_test PRIVATE src)
target_compile_options(contact_name_test PRIVATE -Wall -Wextra)

# The TDLib message id helpers (MessageIds.hpp); not part of the default
# build:
#   cmake --build build --target message_ids_test && build/message_ids_test
add_executable(message_ids_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/message_ids_test.cpp)
target_include_directories(message_ids_test PRIVATE src)
target_compile_options(message_ids_test PRIVATE -Wall -Wextra)

# What an interaction update is stored as, over hand-built TDLib objects;
# not part of the default build:
#   cmake --build build --target interaction_test && build/interaction_test
add_executable(interaction_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/interaction_test.cpp
	src/tgloggerd/MessageExtract.cpp)
target_include_directories(interaction_test PRIVATE src)
target_compile_options(interaction_test PRIVATE -Wall -Wextra)
target_link_libraries(interaction_test PRIVATE Td::TdStatic tdjson_private
	nlohmann_json::nlohmann_json Threads::Threads)

# The flush of interaction totals against a throwaway MySQL with every
# migration applied (TGL_TEST_MYSQL_*); not part of the default build:
#   cmake --build build --target interaction_db_test && build/interaction_db_test
add_executable(interaction_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/interaction_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(interaction_db_test PRIVATE src)
target_compile_options(interaction_db_test PRIVATE -Wall -Wextra)
target_link_libraries(interaction_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# A message that is one emoji, over hand-built TDLib objects; not part of
# the default build:
#   cmake --build build --target animated_emoji_test && build/animated_emoji_test
add_executable(animated_emoji_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/animated_emoji_test.cpp
	src/tgloggerd/MessageExtract.cpp)
target_include_directories(animated_emoji_test PRIVATE src)
target_compile_options(animated_emoji_test PRIVATE -Wall -Wextra)
target_link_libraries(animated_emoji_test PRIVATE Td::TdStatic tdjson_private
	nlohmann_json::nlohmann_json Threads::Threads)

# A custom emoji's entity across copies and content updates, against a
# throwaway MySQL with every migration applied (TGL_TEST_MYSQL_*); not part
# of the default build:
#   cmake --build build --target animated_emoji_db_test && build/animated_emoji_db_test
add_executable(animated_emoji_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/animated_emoji_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(animated_emoji_db_test PRIVATE src)
target_compile_options(animated_emoji_db_test PRIVATE -Wall -Wextra)
target_link_libraries(animated_emoji_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# Which polls are read again, against a throwaway MySQL with every
# migration applied (TGL_TEST_MYSQL_*); not part of the default build:
#   cmake --build build --target poll_db_test && build/poll_db_test
add_executable(poll_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/poll_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(poll_db_test PRIVATE src)
target_compile_options(poll_db_test PRIVATE -Wall -Wextra)
target_link_libraries(poll_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# Edits the server hid (edit_date 0), against a throwaway MySQL with
# every migration applied (TGL_TEST_MYSQL_*); not part of the default
# build:
#   cmake --build build --target hidden_edit_db_test && build/hidden_edit_db_test
add_executable(hidden_edit_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/hidden_edit_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(hidden_edit_db_test PRIVATE src)
target_compile_options(hidden_edit_db_test PRIVATE -Wall -Wextra)
target_link_libraries(hidden_edit_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# Which users the contact backfill looks up, against a throwaway MySQL
# with every migration applied (TGL_TEST_MYSQL_*); not part of the
# default build:
#   cmake --build build --target contact_backfill_db_test && build/contact_backfill_db_test
add_executable(contact_backfill_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/contact_backfill_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(contact_backfill_db_test PRIVATE src)
target_compile_options(contact_backfill_db_test PRIVATE -Wall -Wextra)
target_link_libraries(contact_backfill_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# The order and bounds of the daemon's stop over a fake TDLib; not part
# of the default build:
#   cmake --build build --target shutdown_test && build/shutdown_test
add_executable(shutdown_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/shutdown_test.cpp
	src/tgloggerd/Shutdown.cpp)
target_include_directories(shutdown_test PRIVATE src)
target_compile_options(shutdown_test PRIVATE -Wall -Wextra)
target_link_libraries(shutdown_test PRIVATE Threads::Threads)

# The MySQL wrapper's error classes (and later its retry) against a
# throwaway MySQL (TGL_TEST_MYSQL_*); not part of the default build:
#   cmake --build build --target mysql_db_test && build/mysql_db_test
add_executable(mysql_db_test EXCLUDE_FROM_ALL
	src/mysql/tests/mysql_db_test.cpp
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(mysql_db_test PRIVATE src)
target_compile_options(mysql_db_test PRIVATE -Wall -Wextra)
target_link_libraries(mysql_db_test PRIVATE connector-jdbc Threads::Threads)

# The daemon's side of the stills service's protocol, against a stand-in
# service on a Unix socket; not part of the default build:
#   cmake --build build --target stills_client_test && build/stills_client_test
add_executable(stills_client_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/stills_client_test.cpp
	src/tgloggerd/StillsClient.cpp)
target_include_directories(stills_client_test PRIVATE src)
target_compile_options(stills_client_test PRIVATE -Wall -Wextra)
target_link_libraries(stills_client_test PRIVATE
	nlohmann_json::nlohmann_json Threads::Threads)

# How a blob gets into the file store: clone or copy through a temporary
# file, the size rule, a write cut short; TGL_TEST_STORE_DIR on btrfs for
# the clone check and TGL_TEST_XDEV_DIR on another mount for the copy
# across mounts (the test's header); not part of the default build:
#   cmake --build build --target blob_publish_test && build/blob_publish_test
add_executable(blob_publish_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/blob_publish_test.cpp
	src/tgloggerd/BlobPublish.cpp)
target_include_directories(blob_publish_test PRIVATE src)
target_compile_options(blob_publish_test PRIVATE -Wall -Wextra)
target_link_libraries(blob_publish_test PRIVATE Threads::Threads)

# Which videos the generated-still pass takes a still of, how a still is
# recorded and linked, and the plan of the pass's read, against a
# throwaway MySQL with every migration applied (TGL_TEST_MYSQL_* as
# community_db_test); not part of the default build:
#   cmake --build build --target stills_db_test && build/stills_db_test
add_executable(stills_db_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/stills_db_test.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp)
target_include_directories(stills_db_test PRIVATE src)
target_compile_options(stills_db_test PRIVATE -Wall -Wextra)
target_link_libraries(stills_db_test PRIVATE connector-jdbc
	nlohmann_json::nlohmann_json Threads::Threads)

# The generated-still pass end to end: StillsWorker (and a
# StorageJanitor evicting a still) against a throwaway MySQL with every
# migration applied and a running stills service (TGL_TEST_STILLS_* in
# the test's header); not part of the default build:
#   cmake --build build --target stills_worker_test && build/stills_worker_test
add_executable(stills_worker_test EXCLUDE_FROM_ALL
	src/tgloggerd/tests/stills_worker_test.cpp
	src/tgloggerd/StillsWorker.cpp
	src/tgloggerd/StorageJanitor.cpp
	src/tgloggerd/BlobPublish.cpp
	src/tgloggerd/StillsClient.cpp
	src/tgloggerd/DB.cpp
	${TGLOGGERD_MODEL_SOURCES}
	src/mysql/ConnectionPool.cpp
	src/mysql/Database.cpp
	src/tgloggerd/helpers/log.c)
target_include_directories(stills_worker_test PRIVATE src)
target_compile_options(stills_worker_test PRIVATE -Wall -Wextra)
target_link_libraries(stills_worker_test PRIVATE connector-jdbc
	OpenSSL::Crypto nlohmann_json::nlohmann_json Threads::Threads)

# discordd -- the Discord daemon (logs Discord messages, forwards them to
# Telegram). Added last: it links Td::TdStatic and connector-jdbc from the
# subprojects above, and pulls in the self-contained gwdiscord library. Its
# own CMakeLists owns those details.
add_subdirectory(src/discordd)
