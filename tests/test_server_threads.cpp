/**
 * @file test_server_threads.cpp
 * @brief Server with worker threads and many clients: every packet stays whole and no tick hangs.
 */

#include <gtest/gtest.h>
#include <netudp/netudp.h>
#include <netudp/netudp_token.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kProtocol = 0x7EAD7EADULL;
constexpr int kClients = 48;
constexpr const char* kAddress = "127.0.0.1:19720";

struct Network {
    netudp_server_t* server = nullptr;
    std::vector<netudp_client_t*> clients;
    double time = 1000.0;
    uint8_t key[32] = {9, 8, 7};

    explicit Network(int threads) {
        netudp_init();
        netudp_server_config_t cfg = {};
        cfg.protocol_id = kProtocol;
        std::memcpy(cfg.private_key, key, 32);
        cfg.num_channels = 1;
        cfg.channels[0].type = NETUDP_CHANNEL_UNRELIABLE;
        cfg.num_io_threads = threads;
        server = netudp_server_create(kAddress, &cfg, time);
        if (server != nullptr) {
            netudp_server_start(server, kClients);
        }
    }

    ~Network() {
        for (netudp_client_t* client : clients) {
            netudp_client_destroy(client);
        }
        if (server != nullptr) {
            netudp_server_stop(server);
            netudp_server_destroy(server);
        }
        netudp_term();
    }

    bool add_client() {
        netudp_client_config_t cfg = {};
        cfg.protocol_id = kProtocol;
        cfg.num_channels = 1;
        cfg.channels[0].type = NETUDP_CHANNEL_UNRELIABLE;
        netudp_client_t* client = netudp_client_create(nullptr, &cfg, time);
        if (client == nullptr) {
            return false;
        }
        clients.push_back(client);
        uint8_t token[2048] = {};
        const char* servers[] = {kAddress};
        if (netudp_generate_connect_token(1, servers, 300, 30, 100 + clients.size(), kProtocol, key,
                                          nullptr, token) != NETUDP_OK) {
            return false;
        }
        netudp_client_connect(client, token);
        for (int i = 0; i < 200 && netudp_client_state(client) != 3; ++i) {
            time += 0.02;
            netudp_client_update(client, time);
            netudp_server_update(server, time);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return netudp_client_state(client) == 3;
    }
};

/* A hung tick cannot be stopped from outside, so the process ends with a failure. */
template <typename Work>
void run_or_exit(int seconds, Work work) {
    std::future<void> done = std::async(std::launch::async, work);
    if (done.wait_for(std::chrono::seconds(seconds)) != std::future_status::ready) {
        std::fprintf(stderr, "server hangs between ticks\n");
        std::_Exit(1);
    }
    done.get();
}

TEST(ServerThreads, EveryClientGetsItsOwnMessagesWhole) {
    run_or_exit(60, [] {
        Network net(4);
        ASSERT_NE(net.server, nullptr);
        for (int i = 0; i < kClients; ++i) {
            ASSERT_TRUE(net.add_client()) << i;
        }

        constexpr int kRounds = 100;
        int total = 0;
        int wrong = 0;
        auto expected = [](int slot, int round) {
            return std::to_string(slot) + ":" + std::to_string(round) + ":" +
                   std::string(static_cast<size_t>(700 + slot), static_cast<char>('0' + slot));
        };
        for (int tick = 0; tick < kRounds + 50; ++tick) {
            net.time += 0.02;
            if (tick < kRounds) {
                for (int slot = 0; slot < kClients; ++slot) {
                    std::string text = expected(slot, tick);
                    ASSERT_EQ(netudp_server_send(net.server, slot, 0, text.data(),
                                                 static_cast<int>(text.size()), 0), NETUDP_OK);
                }
            }
            netudp_server_update(net.server, net.time);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            for (int slot = 0; slot < kClients; ++slot) {
                netudp_client_update(net.clients[slot], net.time);
                netudp_message_t* msgs[32];
                int n = netudp_client_receive(net.clients[slot], msgs, 32);
                for (int i = 0; i < n; ++i) {
                    std::string got(static_cast<const char*>(msgs[i]->data), msgs[i]->size);
                    int round = std::atoi(got.c_str() + got.find(':') + 1);
                    wrong += got != expected(slot, round) ? 1 : 0;
                    total++;
                    netudp_message_release(msgs[i]);
                }
            }
        }
        EXPECT_EQ(wrong, 0);
        /* Not resent, so a packet spoiled by another thread is missing here. 1% is left for the system. */
        EXPECT_GE(total, kClients * kRounds * 99 / 100);
    });
}

TEST(ServerThreads, NoTickHangs) {
    run_or_exit(60, [] {
        Network net(9);
        ASSERT_NE(net.server, nullptr);
        ASSERT_TRUE(net.add_client());
        for (int tick = 0; tick < 50000; ++tick) {
            netudp_server_update(net.server, net.time);
        }
    });
}

} // namespace
