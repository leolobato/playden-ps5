# The EA app's store client (src/ea/): EA's service aggregation layer (the account's games, catalog definitions,
# builds and download addresses) and the ZIP builds EA serves, read with range requests. A lower layer: no UI.

add_library(playden_ea STATIC
    "${CMAKE_SOURCE_DIR}/src/ea/api.cpp"
    "${CMAKE_SOURCE_DIR}/src/ea/install_manifest.cpp"
    "${CMAKE_SOURCE_DIR}/src/ea/installer.cpp"
    "${CMAKE_SOURCE_DIR}/src/ea/touchup_data.cpp"
    "${CMAKE_SOURCE_DIR}/src/ea/zip.cpp")
target_include_directories(playden_ea PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_compile_features(playden_ea PUBLIC cxx_std_17)
target_link_libraries(playden_ea PUBLIC playden_steam_http playden_steam_protocol playden_miniz Threads::Threads)
if(PLAYDEN_PLATFORM_PS5)
    target_compile_definitions(playden_ea PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_compile_options(playden_ea PRIVATE -fno-exceptions -fno-rtti)
endif()

# Host probe tool (tools/ea-dev/main.cpp), signed in with the EA publisher pack's sign-in. Not shipped on PS5.
if(NOT PLAYDEN_PLATFORM_PS5)
    add_executable(playden-ea-dev "${CMAKE_SOURCE_DIR}/tools/ea-dev/main.cpp")
    target_compile_definitions(playden-ea-dev PRIVATE PLAYDEN_EA_DEV_CA_BUNDLE="${playden_staged_ca}")
    target_link_libraries(playden-ea-dev PRIVATE playden_ea playden_ea_store playden_runtime_publisher)
    add_dependencies(playden-ea-dev playden_steam_trust)
endif()

if(BUILD_TESTING AND NOT PLAYDEN_PLATFORM_PS5)
    add_executable(ea_install_manifest_test "${CMAKE_SOURCE_DIR}/tests/ea_install_manifest_test.cpp")
    target_link_libraries(ea_install_manifest_test PRIVATE playden_ea)
    add_test(NAME ea_install_manifest COMMAND ea_install_manifest_test)

    add_executable(ea_touchup_data_test "${CMAKE_SOURCE_DIR}/tests/ea_touchup_data_test.cpp")
    target_link_libraries(ea_touchup_data_test PRIVATE playden_ea)
    add_test(NAME ea_touchup_data COMMAND ea_touchup_data_test)

    add_executable(ea_installer_test "${CMAKE_SOURCE_DIR}/tests/ea_installer_test.cpp")
    target_link_libraries(ea_installer_test PRIVATE playden_ea)
    add_test(NAME ea_installer COMMAND ea_installer_test "${CMAKE_CURRENT_BINARY_DIR}/ea_installer.tmp")

    add_executable(ea_zip_test "${CMAKE_SOURCE_DIR}/tests/ea_zip_test.cpp")
    target_link_libraries(ea_zip_test PRIVATE playden_ea)
    add_test(NAME ea_zip COMMAND ea_zip_test)

    add_executable(ea_api_test "${CMAKE_SOURCE_DIR}/tests/ea_api_test.cpp")
    target_link_libraries(ea_api_test PRIVATE playden_ea playden_runtime_artifact_hash)
    add_test(NAME ea_api COMMAND ea_api_test)
endif()

# The EA store (src/stores/ea*.cpp): the account, read from the EA publisher sign-in, its games as a library source,
# one game per content ID, and their install runner.
add_library(playden_ea_store STATIC "${CMAKE_SOURCE_DIR}/src/stores/ea.cpp"
    "${CMAKE_SOURCE_DIR}/src/stores/ea_details.cpp"
    "${CMAKE_SOURCE_DIR}/src/stores/ea_install.cpp"
    "${CMAKE_SOURCE_DIR}/src/stores/ea_library.cpp")
target_include_directories(playden_ea_store PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_compile_features(playden_ea_store PUBLIC cxx_std_17)
# playden_runtime_publisher: a language change takes the publisher pack's staged files out first.
target_link_libraries(playden_ea_store PUBLIC playden_ea playden_library_service playden_runtime_artifact_hash
    playden_runtime_publisher playden_steam_cm playden_steam_core Threads::Threads)
if(PLAYDEN_PLATFORM_PS5)
    target_compile_definitions(playden_ea_store PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_compile_options(playden_ea_store PRIVATE -fno-exceptions -fno-rtti)
endif()

if(BUILD_TESTING AND NOT PLAYDEN_PLATFORM_PS5)
    add_executable(ea_install_test "${CMAKE_SOURCE_DIR}/tests/ea_install_test.cpp")
    target_link_libraries(ea_install_test PRIVATE playden_ea_store)
    add_test(NAME ea_install COMMAND ea_install_test "${CMAKE_CURRENT_BINARY_DIR}/ea_install.tmp")

    add_executable(ea_details_test "${CMAKE_SOURCE_DIR}/tests/ea_details_test.cpp")
    target_link_libraries(ea_details_test PRIVATE playden_ea_store)
    add_test(NAME ea_details COMMAND ea_details_test)

    add_executable(ea_library_test "${CMAKE_SOURCE_DIR}/tests/ea_library_test.cpp")
    target_link_libraries(ea_library_test PRIVATE playden_ea_store)
    add_test(NAME ea_library COMMAND ea_library_test "${CMAKE_CURRENT_BINARY_DIR}/ea_library.tmp")

    add_executable(ea_account_test "${CMAKE_SOURCE_DIR}/tests/ea_account_test.cpp")
    target_link_libraries(ea_account_test PRIVATE playden_ea_store)
    add_test(NAME ea_account COMMAND ea_account_test)
endif()
