/**
 * @file bench_crowd.cpp
 * @brief What a crowd costs the server: 100 clients that come in at once, and one step that sends to 300.
 *
 * Only the calls of the server are timed, and only what they take of new memory is counted:
 * the clients live in the same process.
 */

#include "bench_main.h"
#include <netudp/netudp.h>

#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#   ifndef WIN32_LEAN_AND_MEAN
#       define WIN32_LEAN_AND_MEAN
#   endif
#   include <windows.h>
#   include <psapi.h>
static size_t private_bytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    return pmc.PrivateUsage;
}
#else
static size_t private_bytes() { return 0U; } /* not measured */
#endif

static constexpr uint64_t kCrowdProtocolId = 0xBEEF00040000011ULL;
static constexpr uint16_t kCrowdPort       = 29700U;
static constexpr int      kCrowdAtOnce     = 100;
static constexpr int      kCrowdSize       = 300;
static constexpr int      kCrowdMessage    = 840; /* one step of 50 KB/s at 60 steps a second */
static constexpr double   kCrowdStep       = 1.0 / 60.0;
static constexpr double   kNsPerMs         = 1e6;

static const uint8_t kCrowdKey[32] = { 0x61, 0x62, 0x63, 0x64 };

static BenchResult run_crowd(const BenchConfig& cfg) {
    BenchResult r;
    r.name = "crowd_send_300";

    char address[64];
    std::snprintf(address, sizeof(address), "127.0.0.1:%u", static_cast<unsigned>(kCrowdPort));
    const char* addresses[] = { address };

    netudp_server_config_t server_config = {};
    server_config.protocol_id = kCrowdProtocolId;
    std::memcpy(server_config.private_key, kCrowdKey, 32);
    server_config.num_channels = 2;
    server_config.channels[0].type = NETUDP_CHANNEL_UNRELIABLE_SEQUENCED;
    server_config.channels[1].type = NETUDP_CHANNEL_RELIABLE_ORDERED;

    double time = 9000.0;
    netudp_server_t* server = netudp_server_create(address, &server_config, time);
    if (server == nullptr) {
        std::fprintf(stderr, "[crowd] server_create failed\n");
        return r;
    }
    netudp_server_start(server, kCrowdSize);

    std::vector<netudp_client_t*> clients;
    auto count_connected = [&]() {
        int connected = 0;
        for (netudp_client_t* client : clients) {
            connected += netudp_client_state(client) == 3 ? 1 : 0;
        }
        return connected;
    };

    /* All of a group ask before the server looks */
    for (int group = 0; group < kCrowdSize / kCrowdAtOnce; ++group) {
        for (int i = 0; i < kCrowdAtOnce; ++i) {
            netudp_client_config_t client_config = {};
            client_config.protocol_id = kCrowdProtocolId;
            client_config.num_channels = server_config.num_channels;
            std::memcpy(client_config.channels, server_config.channels, sizeof(client_config.channels));
            uint8_t token[2048] = {};
            netudp_client_t* client = netudp_client_create(nullptr, &client_config, time);
            if (client == nullptr ||
                netudp_generate_connect_token(1, addresses, 300, 10, static_cast<uint64_t>(9000 + clients.size()),
                                              kCrowdProtocolId, kCrowdKey, nullptr, token) != NETUDP_OK) {
                std::fprintf(stderr, "[crowd] client %zu failed\n", clients.size());
                netudp_client_destroy(client);
                break;
            }
            netudp_client_connect(client, token);
            netudp_client_update(client, time);
            clients.push_back(client);
        }

        double longest_ns = 0.0;
        size_t taken = 0;
        for (int step = 0; step < 300 && count_connected() < static_cast<int>(clients.size()); ++step) {
            time += kCrowdStep;
            size_t start = private_bytes();
            longest_ns = (std::max)(longest_ns, bench_time_ns([&] { netudp_server_update(server, time); }));
            size_t end = private_bytes();
            taken += end > start ? end - start : 0U;
            for (netudp_client_t* client : clients) {
                netudp_client_update(client, time);
            }
        }
        std::printf("          %d of %zu in: longest step %.2f ms, server took %.1f KB for each\n", count_connected(),
                    clients.size(), longest_ns / kNsPerMs, static_cast<double>(taken) / 1024.0 / kCrowdAtOnce);
    }

    const uint8_t message[kCrowdMessage] = {};
    const int steps = (std::max)(cfg.measure_iters, 10) * 30;
    std::vector<double> queue_ns;
    for (int step = 0; step < steps; ++step) {
        time += kCrowdStep;
        queue_ns.push_back(bench_time_ns([&] {
            for (int slot = 0; slot < kCrowdSize; ++slot) {
                netudp_server_send(server, slot, 0, message, kCrowdMessage, NETUDP_SEND_NO_DELAY);
            }
        }));
        r.samples_ns.push_back(bench_time_ns([&] { netudp_server_update(server, time); }));
        for (netudp_client_t* client : clients) {
            netudp_client_update(client, time);
            netudp_message_t* messages[16];
            int count = netudp_client_receive(client, messages, 16);
            for (int i = 0; i < count; ++i) {
                netudp_message_release(messages[i]);
            }
        }
    }
    std::printf("          queue for 300: p50 %.3f ms, p99 %.3f ms\n", bench_percentile(queue_ns, 50) / kNsPerMs,
                bench_percentile(queue_ns, 99) / kNsPerMs);

    for (netudp_client_t* client : clients) {
        netudp_client_destroy(client);
    }
    netudp_server_stop(server);
    netudp_server_destroy(server);
    return r;
}

void register_crowd_bench(BenchRegistry& reg) {
    reg.add("crowd_send_300", run_crowd);
}
