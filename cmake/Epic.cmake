# The Epic Games Store client (src/epic/): client config, OAuth device-code and launcher sessions, the shared session
# file, catalog and asset APIs, BuildPatch binary/JSON manifests, and encrypted/zlib chunk decoding. A lower layer:
# no UI.

add_library(playden_epic STATIC
    "${CMAKE_SOURCE_DIR}/src/epic/api.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/auth.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/catalog_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/chunk.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/chunk_fetch.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/client_config.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/hash.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/http.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/installer.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/language_tags.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/manifest.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/path_rules.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/plan_file.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/session.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/session_store.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/store_graphql.cpp"
    "${CMAKE_SOURCE_DIR}/src/epic/update_diff.cpp"
    "${CMAKE_SOURCE_DIR}/src/runtime/epic_launch.cpp")
target_include_directories(playden_epic PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_compile_features(playden_epic PUBLIC cxx_std_17)
target_link_libraries(playden_epic PUBLIC playden_steam_http playden_steam_protocol playden_storage
    playden_managed_directory playden_runtime_artifact_hash playden_library playden_miniz Threads::Threads)
if(PLAYDEN_PLATFORM_PS5)
    target_compile_definitions(playden_epic PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_compile_options(playden_epic PRIVATE -fno-exceptions -fno-rtti)
endif()

add_library(playden_epic_store STATIC
    "${CMAKE_SOURCE_DIR}/src/stores/epic.cpp"
    "${CMAKE_SOURCE_DIR}/src/stores/epic_library.cpp"
    "${CMAKE_SOURCE_DIR}/src/stores/epic_details.cpp"
    "${CMAKE_SOURCE_DIR}/src/stores/epic_install.cpp"
    "${CMAKE_SOURCE_DIR}/src/stores/epic_update.cpp")
target_include_directories(playden_epic_store PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_compile_features(playden_epic_store PUBLIC cxx_std_17)
target_link_libraries(playden_epic_store PUBLIC playden_epic playden_library_service playden_steam_cm playden_steam_core
    Threads::Threads)
if(PLAYDEN_PLATFORM_PS5)
    target_compile_definitions(playden_epic_store PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_compile_options(playden_epic_store PRIVATE -fno-exceptions -fno-rtti)
endif()

# Host probe tool (tools/epic-dev/main.cpp). Not shipped on PS5.
if(NOT PLAYDEN_PLATFORM_PS5)
    add_executable(playden-epic-dev "${CMAKE_SOURCE_DIR}/tools/epic-dev/main.cpp")
    target_compile_definitions(playden-epic-dev PRIVATE PLAYDEN_EPIC_DEV_CA_BUNDLE="${playden_staged_ca}")
    target_link_libraries(playden-epic-dev PRIVATE playden_epic)
    add_dependencies(playden-epic-dev playden_steam_trust)
endif()

if(BUILD_TESTING AND NOT PLAYDEN_PLATFORM_PS5)
    add_executable(epic_auth_test "${CMAKE_SOURCE_DIR}/tests/epic_auth_test.cpp")
    target_link_libraries(epic_auth_test PRIVATE playden_epic)
    add_test(NAME epic_auth COMMAND epic_auth_test)

    add_executable(epic_session_store_test "${CMAKE_SOURCE_DIR}/tests/epic_session_store_test.cpp")
    target_link_libraries(epic_session_store_test PRIVATE playden_epic)
    add_test(NAME epic_session_store COMMAND epic_session_store_test "${CMAKE_CURRENT_BINARY_DIR}/epic_session_store.tmp")

    add_executable(epic_session_store_native_policy_test
        "${CMAKE_SOURCE_DIR}/tests/epic_session_store_test.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/session_store.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/auth.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/client_config.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/hash.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/http.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/managed_directory.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/storage.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/durable_storage.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/effective_uid.cpp")
    target_include_directories(epic_session_store_native_policy_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_features(epic_session_store_native_policy_test PRIVATE cxx_std_17)
    target_compile_definitions(epic_session_store_native_policy_test PRIVATE PLAYDEN_PLATFORM_PS5=1 PLAYDEN_TEST_AT_UNAVAILABLE=1)
    target_link_libraries(epic_session_store_native_policy_test PRIVATE playden_steam_http playden_steam_protocol
        playden_miniz Threads::Threads)
    add_test(NAME epic_session_store_native_policy COMMAND epic_session_store_native_policy_test
        "${CMAKE_CURRENT_BINARY_DIR}/epic_session_store_native_policy.tmp")

    add_executable(epic_api_test "${CMAKE_SOURCE_DIR}/tests/epic_api_test.cpp")
    target_link_libraries(epic_api_test PRIVATE playden_epic)
    add_test(NAME epic_api COMMAND epic_api_test)

    add_executable(epic_plan_memory_test "${CMAKE_SOURCE_DIR}/tests/epic_plan_memory_test.cpp")
    target_link_libraries(epic_plan_memory_test PRIVATE playden_epic)
    add_test(NAME epic_plan_memory COMMAND epic_plan_memory_test "${CMAKE_CURRENT_BINARY_DIR}/epic_plan_memory.tmp")

    add_executable(epic_store_graphql_test "${CMAKE_SOURCE_DIR}/tests/epic_store_graphql_test.cpp")
    target_link_libraries(epic_store_graphql_test PRIVATE playden_epic)
    add_test(NAME epic_store_graphql COMMAND epic_store_graphql_test "${CMAKE_SOURCE_DIR}/fixtures/epic-store")

    add_executable(epic_session_test "${CMAKE_SOURCE_DIR}/tests/epic_session_test.cpp")
    target_link_libraries(epic_session_test PRIVATE playden_epic)
    add_test(NAME epic_session COMMAND epic_session_test "${CMAKE_CURRENT_BINARY_DIR}/epic_session.tmp")

    add_executable(epic_catalog_cache_test "${CMAKE_SOURCE_DIR}/tests/epic_catalog_cache_test.cpp")
    target_link_libraries(epic_catalog_cache_test PRIVATE playden_epic)
    add_test(NAME epic_catalog_cache COMMAND epic_catalog_cache_test
        "${CMAKE_CURRENT_BINARY_DIR}/epic_catalog_cache.tmp")

    add_executable(epic_catalog_cache_native_policy_test
        "${CMAKE_SOURCE_DIR}/tests/epic_catalog_cache_test.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/catalog_cache.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/managed_directory.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/storage.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/durable_storage.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/effective_uid.cpp")
    target_include_directories(epic_catalog_cache_native_policy_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_features(epic_catalog_cache_native_policy_test PRIVATE cxx_std_17)
    target_compile_definitions(epic_catalog_cache_native_policy_test PRIVATE PLAYDEN_PLATFORM_PS5=1 PLAYDEN_TEST_AT_UNAVAILABLE=1)
    target_link_libraries(epic_catalog_cache_native_policy_test PRIVATE playden_library Threads::Threads)
    add_test(NAME epic_catalog_cache_native_policy COMMAND epic_catalog_cache_native_policy_test
        "${CMAKE_CURRENT_BINARY_DIR}/epic_catalog_cache_native_policy.tmp")

    add_executable(epic_account_test "${CMAKE_SOURCE_DIR}/tests/epic_account_test.cpp")
    target_link_libraries(epic_account_test PRIVATE playden_epic_store)
    add_test(NAME epic_account COMMAND epic_account_test "${CMAKE_CURRENT_BINARY_DIR}/epic_account.tmp")

    add_executable(epic_library_test "${CMAKE_SOURCE_DIR}/tests/epic_library_test.cpp")
    target_link_libraries(epic_library_test PRIVATE playden_epic_store)
    add_test(NAME epic_library COMMAND epic_library_test "${CMAKE_CURRENT_BINARY_DIR}/epic_library.tmp")

    add_executable(epic_path_rules_test "${CMAKE_SOURCE_DIR}/tests/epic_path_rules_test.cpp")
    target_link_libraries(epic_path_rules_test PRIVATE playden_epic)
    add_test(NAME epic_path_rules COMMAND epic_path_rules_test)

    add_executable(epic_language_tags_test "${CMAKE_SOURCE_DIR}/tests/epic_language_tags_test.cpp")
    target_link_libraries(epic_language_tags_test PRIVATE playden_epic)
    add_test(NAME epic_language_tags COMMAND epic_language_tags_test)

    add_executable(epic_launch_test
        "${CMAKE_SOURCE_DIR}/tests/epic_launch_test.cpp"
        "${CMAKE_SOURCE_DIR}/tools/epic-launch/core/elc.c")
    target_include_directories(epic_launch_test PRIVATE "${CMAKE_SOURCE_DIR}/tools/epic-launch/core")
    target_link_libraries(epic_launch_test PRIVATE playden_epic playden_steam_cm_codec)
    add_test(NAME epic_launch COMMAND epic_launch_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_launch.tmp")

    add_executable(epic_launch_native_policy_test
        "${CMAKE_SOURCE_DIR}/tests/epic_launch_test.cpp"
        "${CMAKE_SOURCE_DIR}/tools/epic-launch/core/elc.c"
        "${CMAKE_SOURCE_DIR}/src/runtime/epic_launch.cpp"
        "${CMAKE_SOURCE_DIR}/src/runtime/artifact_hash.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/session_store.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/auth.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/client_config.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/hash.cpp"
        "${CMAKE_SOURCE_DIR}/src/epic/http.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/managed_directory.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/storage.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/durable_storage.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/effective_uid.cpp")
    target_include_directories(epic_launch_native_policy_test PRIVATE
        "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/tools/epic-launch/core")
    target_compile_features(epic_launch_native_policy_test PRIVATE cxx_std_17)
    target_compile_definitions(epic_launch_native_policy_test PRIVATE PLAYDEN_PLATFORM_PS5=1 PLAYDEN_TEST_AT_UNAVAILABLE=1)
    target_link_libraries(epic_launch_native_policy_test PRIVATE playden_steam_cm_codec playden_steam_http
        playden_steam_protocol playden_miniz playden_curl_8_22 Threads::Threads)
    add_test(NAME epic_launch_native_policy COMMAND epic_launch_native_policy_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_launch_native_policy.tmp")

    add_executable(epic_installer_test "${CMAKE_SOURCE_DIR}/tests/epic_installer_test.cpp")
    target_link_libraries(epic_installer_test PRIVATE playden_epic_store playden_game_move)
    add_test(NAME epic_installer COMMAND epic_installer_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_installer.tmp")

    get_target_property(playden_epic_sources playden_epic SOURCES)
    add_executable(epic_installer_native_policy_test
        "${CMAKE_SOURCE_DIR}/tests/epic_installer_test.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_install.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_update.cpp"
        ${playden_epic_sources}
        "${CMAKE_SOURCE_DIR}/src/installs/game_move.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/local/copy_plan.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/managed_directory.cpp")
    target_include_directories(epic_installer_native_policy_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_features(epic_installer_native_policy_test PRIVATE cxx_std_17)
    target_compile_definitions(epic_installer_native_policy_test PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_link_libraries(epic_installer_native_policy_test PRIVATE playden_steam_cm playden_steam_core
        playden_storage playden_library playden_steam_http playden_steam_protocol playden_runtime_artifact_hash
        playden_miniz playden_curl_8_22 Threads::Threads)
    add_test(NAME epic_installer_native_policy COMMAND epic_installer_native_policy_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_installer_native_policy.tmp")

    add_executable(epic_update_test "${CMAKE_SOURCE_DIR}/tests/epic_update_test.cpp")
    target_link_libraries(epic_update_test PRIVATE playden_epic_store)
    add_test(NAME epic_update COMMAND epic_update_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_update.tmp")

    add_executable(epic_update_memory_test "${CMAKE_SOURCE_DIR}/tests/epic_update_memory_test.cpp")
    target_link_libraries(epic_update_memory_test PRIVATE playden_epic_store)
    add_test(NAME epic_update_memory COMMAND epic_update_memory_test
        "${CMAKE_CURRENT_BINARY_DIR}/epic_update_memory.tmp")

    add_executable(epic_update_native_policy_test
        "${CMAKE_SOURCE_DIR}/tests/epic_update_test.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_details.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_install.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_update.cpp"
        ${playden_epic_sources}
        "${CMAKE_SOURCE_DIR}/src/platform/managed_directory.cpp")
    target_include_directories(epic_update_native_policy_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_features(epic_update_native_policy_test PRIVATE cxx_std_17)
    target_compile_definitions(epic_update_native_policy_test PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_link_libraries(epic_update_native_policy_test PRIVATE playden_steam_cm playden_steam_core
        playden_storage playden_library playden_steam_http playden_steam_protocol playden_runtime_artifact_hash
        playden_miniz playden_curl_8_22 Threads::Threads)
    add_test(NAME epic_update_native_policy COMMAND epic_update_native_policy_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_update_native_policy.tmp")
    add_executable(epic_dlc_test "${CMAKE_SOURCE_DIR}/tests/epic_dlc_test.cpp")
    target_link_libraries(epic_dlc_test PRIVATE playden_epic_store)
    add_test(NAME epic_dlc COMMAND epic_dlc_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_dlc.tmp")

    add_executable(epic_dlc_native_policy_test
        "${CMAKE_SOURCE_DIR}/tests/epic_dlc_test.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_details.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_install.cpp"
        "${CMAKE_SOURCE_DIR}/src/stores/epic_update.cpp"
        ${playden_epic_sources}
        "${CMAKE_SOURCE_DIR}/src/platform/managed_directory.cpp")
    target_include_directories(epic_dlc_native_policy_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_features(epic_dlc_native_policy_test PRIVATE cxx_std_17)
    target_compile_definitions(epic_dlc_native_policy_test PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_link_libraries(epic_dlc_native_policy_test PRIVATE playden_steam_cm playden_steam_core
        playden_storage playden_library playden_steam_http playden_steam_protocol playden_runtime_artifact_hash
        playden_miniz playden_curl_8_22 Threads::Threads)
    add_test(NAME epic_dlc_native_policy COMMAND epic_dlc_native_policy_test
        "${CMAKE_SOURCE_DIR}/runtime/epic-launch/epic-launch.exe"
        "${CMAKE_CURRENT_BINARY_DIR}/epic_dlc_native_policy.tmp")
endif()
