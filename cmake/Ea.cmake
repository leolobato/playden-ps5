# The EA app's store client (src/ea/): EA's service aggregation layer (the account's games and their catalog
# definitions). A lower layer: no UI.

add_library(playden_ea STATIC
    "${CMAKE_SOURCE_DIR}/src/ea/api.cpp")
target_include_directories(playden_ea PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_compile_features(playden_ea PUBLIC cxx_std_17)
target_link_libraries(playden_ea PUBLIC playden_steam_http playden_steam_protocol Threads::Threads)
if(PLAYDEN_PLATFORM_PS5)
    target_compile_definitions(playden_ea PRIVATE PLAYDEN_PLATFORM_PS5=1)
    target_compile_options(playden_ea PRIVATE -fno-exceptions -fno-rtti)
endif()

# Host probe tool (tools/ea-dev/main.cpp), signed in with the EA publisher pack's sign-in. Not shipped on PS5.
if(NOT PLAYDEN_PLATFORM_PS5)
    add_executable(playden-ea-dev "${CMAKE_SOURCE_DIR}/tools/ea-dev/main.cpp")
    target_compile_definitions(playden-ea-dev PRIVATE PLAYDEN_EA_DEV_CA_BUNDLE="${playden_staged_ca}")
    target_link_libraries(playden-ea-dev PRIVATE playden_ea playden_runtime_publisher)
    add_dependencies(playden-ea-dev playden_steam_trust)
endif()

if(BUILD_TESTING AND NOT PLAYDEN_PLATFORM_PS5)
    add_executable(ea_api_test "${CMAKE_SOURCE_DIR}/tests/ea_api_test.cpp")
    target_link_libraries(ea_api_test PRIVATE playden_ea)
    add_test(NAME ea_api COMMAND ea_api_test)
endif()
