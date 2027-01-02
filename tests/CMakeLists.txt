include(FetchContent)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
    GIT_SHALLOW    TRUE
)

# Prevent GoogleTest from overriding our compiler/linker options on Windows
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(googletest)

# --- Test executable ---
add_executable(netudp_tests
    test_init.cpp
    test_simd.cpp
    test_containers.cpp
    test_message_store.cpp
    test_address.cpp
    test_socket.cpp
    test_echo_integration.cpp
    test_crypto.cpp
    test_replay.cpp
    test_packet_crypto.cpp
    test_coverage_gaps.cpp
    test_connect_token.cpp
    test_simd_all_impls.cpp
    test_coverage_extra.cpp
    test_handshake.cpp
    test_lossy_network.cpp
    test_sessions.cpp
    test_congestion.cpp
    test_flood.cpp
    test_crowd.cpp
    test_server_threads.cpp
    test_reliability.cpp
    test_channels.cpp
    test_fragment.cpp
    test_phase5.cpp
    test_compressor.cpp
    test_network_sim.cpp
    test_buffer_api.cpp
    test_rekey.cpp
    test_batch_io.cpp
    test_batch_api.cpp
    test_frame_coalescing.cpp
    test_phase36_38.cpp
    test_groups.cpp
    test_state_overwrite.cpp
    test_replication.cpp
    test_priority_rate.cpp
    test_coverage_v13.cpp
)

# Tests need access to internal src/ headers for SIMD dispatch testing
target_include_directories(netudp_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(netudp_tests PRIVATE
    netudp
    GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(netudp_tests)
