/**
 * @file lossy_network.h
 * @brief A server and a client with a relay between them that loses, reorders, repeats and forges packets.
 */
#ifndef NETUDP_TESTS_LOSSY_NETWORK_H
#define NETUDP_TESTS_LOSSY_NETWORK_H

#include <gtest/gtest.h>
#include <netudp/netudp.h>
#include <netudp/netudp_token.h>
#include "../src/socket/socket.h"
#include "../src/core/address.h"
#include "../src/connection/packet_io.h"
#include "../src/connection/connect_token.h"
#include "../src/wire/frame.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace lossy {

enum Direction { TO_SERVER = 0, TO_CLIENT = 1 };

struct Relay {
    netudp::Socket socket;
    netudp_address_t server = {};
    netudp_address_t client = {};
    int  drop[2] = {0, 0};            /* how many of the next packets to lose */
    bool swap_next[2] = {false, false}; /* deliver the next packet after the one behind it */
    bool repeat_next[2] = {false, false};
    std::vector<uint8_t> held[2];
    bool bad_line = false; /* lose 20%, reorder 15% and repeat 10% of all packets */
    std::mt19937 random{20261231};
    bool client_without_aes = false; /* as if the client ran where AES-GCM does not exist */
    std::string watch;               /* text to look for in the packets */
    bool watch_seen = false;
    uint8_t client_nonce[netudp::CLIENT_NONCE_BYTES] = {};
    uint8_t server_salt[netudp::SERVER_SALT_BYTES] = {};
    std::vector<uint8_t> last[2];     /* last packet each way, also a lost one */

    netudp_address_t self = {};
    bool mark_back = false;

    /* Hands over everything that was sent up to now. Loopback keeps the order of packets but not every system
     * delivers them at once (macOS does it in a thread of its own), so a mark is sent behind them, and waited for. */
    void settle() {
        mark_back = false;
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        const uint8_t mark = 0;
        netudp::socket_send(&socket, &self, &mark, 1);
        do {
            pump();
            if (!mark_back) {
                std::this_thread::yield();
            }
        } while (!mark_back && std::chrono::steady_clock::now() < limit);
        EXPECT_TRUE(mark_back) << "the loopback did not deliver in 2 seconds";
    }

    void pump() {
        uint8_t buf[2048];
        netudp_address_t from = {};
        int len = 0;
        while ((len = netudp::socket_recv(&socket, &from, buf, sizeof(buf))) > 0) {
            if (netudp_address_equal(&from, &self)) {
                mark_back = true;
                continue;
            }
            int dir = netudp_address_equal(&from, &server) ? TO_CLIENT : TO_SERVER;
            if (dir == TO_SERVER) {
                client = from;
                if (client_without_aes && len == netudp::CONNECTION_REQUEST_BYTES && (buf[0] & 0x0FU) == 0) {
                    buf[0] = 0;
                }
            }
            if (!watch.empty() && std::search(buf, buf + len, watch.begin(), watch.end()) != buf + len) {
                watch_seen = true;
            }
            last[dir].assign(buf, buf + len);
            if (buf[0] == netudp::PACKET_PREFIX_ACCEPTED) {
                std::memcpy(server_salt, buf + 1, sizeof(server_salt));
            } else if ((buf[0] & 0x0FU) == 0) {
                std::memcpy(client_nonce, buf + len - sizeof(client_nonce), sizeof(client_nonce));
            }
            const netudp_address_t* to = (dir == TO_SERVER) ? &server : &client;
            if (bad_line) {
                unsigned dice = random() % 100;
                if (dice < 20) {
                    continue;
                }
                swap_next[dir] = dice < 35 && held[dir].empty();
                repeat_next[dir] = dice >= 90;
            }
            if (drop[dir] > 0) {
                drop[dir]--;
                continue;
            }
            if (swap_next[dir]) {
                swap_next[dir] = false;
                held[dir].assign(buf, buf + len);
                continue;
            }
            netudp::socket_send(&socket, to, buf, len);
            if (repeat_next[dir]) {
                repeat_next[dir] = false;
                netudp::socket_send(&socket, to, buf, len);
            }
            if (!held[dir].empty()) {
                netudp::socket_send(&socket, to, held[dir].data(), static_cast<int>(held[dir].size()));
                held[dir].clear();
            }
        }
    }
};

class LossyNetworkTest : public ::testing::Test {
protected:
    static constexpr uint64_t kProtocol = 0x10551055ULL;

    enum { UNRELIABLE, ORDERED, UNORDERED, SEQUENCED };
    static constexpr uint8_t kTypes[4] = {NETUDP_CHANNEL_UNRELIABLE, NETUDP_CHANNEL_RELIABLE_ORDERED,
                                          NETUDP_CHANNEL_RELIABLE_UNORDERED,
                                          NETUDP_CHANNEL_UNRELIABLE_SEQUENCED};

    netudp_server_t* server = nullptr;
    netudp_client_t* client = nullptr;
    Relay relay;
    uint8_t crypto_mode = 0;
    double time = 1000.0;
    double dt = 0.016;
    uint8_t key[32] = {};
    uint8_t token[2048] = {};
    std::vector<std::string> at_server;
    std::vector<std::string> at_client;

    virtual void configure(netudp_server_config_t&) {}

    void SetUp() override {
        netudp_init();

        ASSERT_EQ(netudp_parse_address("127.0.0.1:19711", &relay.self), NETUDP_OK);
        ASSERT_EQ(netudp_parse_address("127.0.0.1:19710", &relay.server), NETUDP_OK);
        ASSERT_EQ(netudp::socket_create(&relay.socket, &relay.self, 1 << 20, 1 << 20), NETUDP_OK);

        for (int i = 0; i < 32; ++i) {
            key[i] = static_cast<uint8_t>(i + 1);
        }

        netudp_server_config_t scfg = {};
        scfg.protocol_id = kProtocol;
        std::memcpy(scfg.private_key, key, 32);
        scfg.num_channels = 4;
        scfg.crypto_mode = crypto_mode;
        for (int i = 0; i < 4; ++i) {
            scfg.channels[i].type = kTypes[i];
            scfg.channels[i].max_message_size = NETUDP_MAX_MESSAGE_SIZE;
        }
        configure(scfg);
        server = netudp_server_create("127.0.0.1:19710", &scfg, time);
        ASSERT_NE(server, nullptr);
        netudp_server_start(server, 4);

        netudp_client_config_t ccfg = {};
        ccfg.protocol_id = kProtocol;
        ccfg.num_channels = 4;
        for (int i = 0; i < 4; ++i) {
            ccfg.channels[i].type = kTypes[i];
            ccfg.channels[i].max_message_size = NETUDP_MAX_MESSAGE_SIZE;
        }
        client = netudp_client_create(nullptr, &ccfg, time);
        ASSERT_NE(client, nullptr);

        const char* servers[] = {"127.0.0.1:19711"};
        ASSERT_EQ(netudp_generate_connect_token(1, servers, 300, 10, 7, kProtocol,
                                                key, nullptr, token), NETUDP_OK);
        netudp_client_connect(client, token);
    }

    void TearDown() override {
        netudp_client_destroy(client);
        if (server != nullptr) {
            netudp_server_stop(server);
            netudp_server_destroy(server);
        }
        netudp::socket_destroy(&relay.socket);
        netudp_term();
    }

    void step(int count = 1) {
        for (int i = 0; i < count; ++i) {
            time += dt;
            netudp_client_update(client, time);
            netudp_server_update(server, time);
            relay.settle(); /* what both sent is at the relay, and passed on */
            relay.settle(); /* what the relay passed on is at both */
            collect();
        }
    }

    bool reading = true;

    void collect() {
        if (!reading) {
            return;
        }
        netudp_message_t* msgs[16];
        int n = netudp_server_receive(server, 0, msgs, 16);
        for (int i = 0; i < n; ++i) {
            at_server.emplace_back(static_cast<const char*>(msgs[i]->data), msgs[i]->size);
            netudp_message_release(msgs[i]);
        }
        n = netudp_client_receive(client, msgs, 16);
        for (int i = 0; i < n; ++i) {
            at_client.emplace_back(static_cast<const char*>(msgs[i]->data), msgs[i]->size);
            netudp_message_release(msgs[i]);
        }
    }

    bool connect() {
        for (int i = 0; i < 60 && netudp_client_state(client) != 3; ++i) {
            step();
        }
        return netudp_client_state(client) == 3;
    }

    /* A packet with valid keys but a payload that the library would never write. */
    void forge(Direction dir, const std::vector<uint8_t>& frame, uint8_t cipher = 0, uint32_t epoch = 0) {
        uint8_t addr[20];
        int keys_at = netudp::TOKEN_AFTER_PRIVATE + 8 + netudp::write_address_to_token(&relay.server, addr);
        netudp::crypto::KeyEpoch keys;
        const uint8_t* token_key = token + keys_at + (dir == TO_SERVER ? 0 : 32);
        netudp::crypto::begin_session(keys, token_key, token_key, relay.client_nonce, relay.server_salt);
        keys.epoch_start_time = time;
        keys.cipher = cipher;
        keys.epoch_number = epoch;
        keys.tx_nonce_counter = 100 + epoch; /* not used yet by the real sender */

        std::vector<uint8_t> payload(8, 0); /* ack fields */
        payload.insert(payload.end(), frame.begin(), frame.end());
        uint8_t packet[NETUDP_MAX_PACKET_ON_WIRE];
        int len = netudp::seal_packet(keys, kProtocol, netudp::PACKET_PREFIX_DATA,
                                      dir == TO_SERVER ? 0 : netudp::PACKET_NO_SLOT,
                                      payload.data(), static_cast<int>(payload.size()), time, packet);
        ASSERT_GT(len, 0);
        netudp::socket_send(&relay.socket, dir == TO_SERVER ? &relay.server : &relay.client, packet, len);
        step(2);
    }

    static std::vector<uint8_t> unreliable_frame(int size) {
        std::vector<uint8_t> frame = {netudp::wire::FRAME_UNRELIABLE_DATA, 0,
                                      static_cast<uint8_t>(size & 0xFF), static_cast<uint8_t>(size >> 8)};
        frame.resize(frame.size() + static_cast<size_t>(size), 'x');
        return frame;
    }

    /* One message each way, in a packet of its own. */
    void send_both(const std::string& text, int channel = UNRELIABLE) {
        queue_both(text, channel);
        step();
    }

    void queue_both(const std::string& text, int channel) {
        int size = static_cast<int>(text.size());
        EXPECT_EQ(netudp_client_send(client, channel, text.data(), size, 0), NETUDP_OK);
        EXPECT_EQ(netudp_server_send(server, 0, channel, text.data(), size, 0), NETUDP_OK);
    }

    void wait_for(size_t messages, int max_steps) {
        for (int i = 0; i < max_steps && (at_server.size() < messages || at_client.size() < messages); ++i) {
            step();
        }
    }
};

using Texts = std::vector<std::string>;

} // namespace lossy

#endif /* NETUDP_TESTS_LOSSY_NETWORK_H */
