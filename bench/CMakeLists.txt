add_executable(netudp_bench
    bench_main.cpp
    bench_pps.cpp
    bench_latency.cpp
    bench_simd_compare.cpp
    bench_scalability.cpp
    bench_memory.cpp
    bench_crowd.cpp
    bench_coalescing.cpp
    bench_throughput.cpp
    bench_crypto.cpp
    bench_pvp_sim.cpp
    bench_compression.cpp
)

target_include_directories(netudp_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(netudp_bench PRIVATE netudp)

if(WIN32)
    target_link_libraries(netudp_bench PRIVATE Psapi)
endif()

target_compile_definitions(netudp_bench PRIVATE
    $<$<BOOL:${WIN32}>:NOMINMAX>
    $<$<BOOL:${WIN32}>:_CRT_SECURE_NO_WARNINGS>
    $<$<BOOL:${NETUDP_HAS_NETC}>:NETUDP_HAS_NETC=1>
)

if(NETUDP_HAS_NETC)
    target_link_libraries(netudp_bench PRIVATE netc)
    target_include_directories(netudp_bench PRIVATE ${netc_SOURCE_DIR}/include)
endif()
