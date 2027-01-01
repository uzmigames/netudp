/**
 * @file test_crowd.cpp
 * @brief A minute of the game with 200 clients that come, go, are put out and come back on a bad line.
 */

#include "lossy_network.h"

#include <map>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define NETUDP_TEST_SANITIZED
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define NETUDP_TEST_SANITIZED
#endif
#endif

namespace {

using namespace lossy;

/* Memory that this process holds, in MB. 0 where it says nothing, as sanitizers keep what was freed. */
double memory_held() {
    double bytes = 0.0;
#if defined(NETUDP_TEST_SANITIZED)
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters = {};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) != 0) {
        bytes = static_cast<double>(counters.PagefileUsage);
    }
#elif defined(__linux__)
    unsigned long total = 0;
    unsigned long resident = 0;
    if (FILE* file = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(file, "%lu %lu", &total, &resident) == 2) {
            bytes = static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE));
        }
        std::fclose(file);
    }
#endif
    return bytes / (1024.0 * 1024.0);
}

constexpr uint64_t kProtocol = 0x200200ULL;
constexpr int kPlayers = 200;
constexpr int kFirstPort = 20000;
constexpr double kPatience = 15.0; /* seconds of the game that any wait may last */
constexpr int kPutOut = 42;
constexpr int kReliable = 1;

enum class Phase { AWAY, ENTERING, PLAYING, FINISHING, LEAVING };
enum class End { AFTER_LAST_MESSAGE, AT_ONCE, PUT_OUT };

struct Player {
    netudp_client_t* client = nullptr;
    Relay relay;
    uint8_t token[2048] = {};
    Phase phase = Phase::AWAY;
    End end = End::AT_ONCE;
    double until = 0.0;
    int slot = -1; /* at the server, -1 = not there */
    int visit = 0;
    int sent = 0; /* reliable messages of this visit, as many each way */
    int got[2] = {0, 0};
};

class CrowdTest : public ::testing::Test {
protected:
    std::vector<Player> players{static_cast<size_t>(kPlayers)};
    std::map<int, Player*> by_slot;
    netudp_server_t* server = nullptr;
    std::mt19937 random{20270101};
    double time = 1000.0;
    uint8_t key[32] = {7};
    bool open = true; /* players that left come back */
    std::map<int, int> reasons;
    int visits = 0;
    long messages = 0;

    double between(double low, double high) {
        return low + (high - low) * (static_cast<double>(random() % 10000) / 10000.0);
    }

    template <typename Config>
    static void set_channels(Config& config) {
        config.protocol_id = kProtocol;
        config.num_channels = 2;
        config.channels[0].type = NETUDP_CHANNEL_UNRELIABLE;
        config.channels[kReliable].type = NETUDP_CHANNEL_RELIABLE_ORDERED;
    }

    void new_token(Player& player) {
        const auto id = static_cast<uint64_t>(&player - players.data()) + 1;
        const std::string address = "127.0.0.1:" + std::to_string(kFirstPort + static_cast<int>(id));
        const char* servers[] = {address.c_str()};
        ASSERT_EQ(netudp_generate_connect_token(1, servers, 3000, 10, id, kProtocol, key, nullptr, player.token),
                  NETUDP_OK);
    }

    void SetUp() override {
        netudp_init();
        const char* server_address = "127.0.0.1:19720";
        netudp_server_config_t config = {};
        set_channels(config);
        std::memcpy(config.private_key, key, sizeof(key));
        config.callback_context = this;
        config.on_connect = [](void* ctx, int slot, uint64_t id, const uint8_t*) {
            auto* self = static_cast<CrowdTest*>(ctx);
            Player& player = self->players[static_cast<size_t>(id - 1)];
            EXPECT_EQ(player.slot, -1);
            EXPECT_EQ(self->by_slot.count(slot), 0U);
            player.slot = slot;
            self->by_slot[slot] = &player;
        };
        config.on_disconnect = [](void* ctx, int slot, int reason) {
            auto* self = static_cast<CrowdTest*>(ctx);
            self->reasons[reason]++;
            self->by_slot.at(slot)->slot = -1;
            self->by_slot.erase(slot);
        };
        server = netudp_server_create(server_address, &config, time);
        ASSERT_NE(server, nullptr);
        netudp_server_start(server, kPlayers);

        netudp_client_config_t client_config = {};
        set_channels(client_config);
        int port = kFirstPort;
        for (Player& player : players) {
            const std::string address = "127.0.0.1:" + std::to_string(++port);
            ASSERT_EQ(netudp_parse_address(address.c_str(), &player.relay.self), NETUDP_OK);
            ASSERT_EQ(netudp_parse_address(server_address, &player.relay.server), NETUDP_OK);
            ASSERT_EQ(netudp::socket_create(&player.relay.socket, &player.relay.self, 1 << 18, 1 << 18), NETUDP_OK);
            player.relay.bad_line = true;
            player.relay.random.seed(random());
            player.client = netudp_client_create(nullptr, &client_config, time);
            ASSERT_NE(player.client, nullptr);
            player.until = time + between(0.0, 3.0);
        }
    }

    void TearDown() override {
        for (Player& player : players) {
            netudp_client_destroy(player.client);
            netudp::socket_destroy(&player.relay.socket);
        }
        if (server != nullptr) {
            netudp_server_stop(server);
            netudp_server_destroy(server);
        }
        netudp_term();
    }

    /* Reliable messages come in order, without a gap, and only those of this visit. */
    void take(Player& player, int side, netudp_message_t* message) {
        const std::string text(static_cast<const char*>(message->data), static_cast<size_t>(message->size));
        if (message->channel == kReliable) {
            EXPECT_EQ(text, std::to_string(player.visit) + ":" + std::to_string(player.got[side]));
            player.got[side]++;
            messages++;
        }
        netudp_message_release(message);
    }

    void receive(Player& player) {
        netudp_message_t* msgs[32];
        for (int i = 0, n = netudp_client_receive(player.client, msgs, 32); i < n; ++i) {
            take(player, TO_CLIENT, msgs[i]);
        }
        if (player.slot >= 0) {
            for (int i = 0, n = netudp_server_receive(server, player.slot, msgs, 32); i < n; ++i) {
                take(player, TO_SERVER, msgs[i]);
            }
        }
    }

    void send(Player& player) {
        const std::string text = std::to_string(player.visit) + ":" + std::to_string(player.sent);
        const int size = static_cast<int>(text.size());
        for (int channel : {0, kReliable}) {
            EXPECT_EQ(netudp_client_send(player.client, channel, text.data(), size, 0), NETUDP_OK);
            EXPECT_EQ(netudp_server_send(server, player.slot, channel, text.data(), size, 0), NETUDP_OK);
        }
        player.sent++;
    }

    void enter_phase(Player& player, Phase phase, double seconds) {
        player.phase = phase;
        player.until = time + seconds;
    }

    void leave(Player& player) {
        if (player.end == End::PUT_OUT) {
            EXPECT_EQ(netudp_server_disconnect_client(server, player.slot, kPutOut), NETUDP_OK);
        } else {
            netudp_client_disconnect(player.client);
        }
        enter_phase(player, Phase::LEAVING, kPatience);
    }

    /* False when the player waited too long. */
    bool act(Player& player) {
        const bool late = time > player.until;
        const int state = netudp_client_state(player.client);
        switch (player.phase) {
        case Phase::AWAY:
            if (late && open) {
                if (player.visit == 0 || random() % 2 == 0) { /* else the same token once more */
                    new_token(player);
                }
                player.visit++;
                player.sent = player.got[0] = player.got[1] = 0;
                visits++;
                netudp_client_connect(player.client, player.token);
                enter_phase(player, Phase::ENTERING, kPatience);
            }
            return true;
        case Phase::ENTERING:
            if (state == 3 && player.slot >= 0) {
                player.end = static_cast<End>(random() % 3);
                enter_phase(player, Phase::PLAYING, between(1.0, 8.0));
                return true;
            }
            return !late;
        case Phase::PLAYING:
            if (state != 3 || player.slot < 0) {
                return false; /* lost in the middle of the game */
            }
            if (!late) {
                if (random() % 8 == 0) {
                    send(player);
                }
            } else if (player.end == End::AFTER_LAST_MESSAGE) {
                enter_phase(player, Phase::FINISHING, kPatience);
            } else {
                leave(player);
            }
            return true;
        case Phase::FINISHING:
            if (player.got[TO_SERVER] == player.sent && player.got[TO_CLIENT] == player.sent) {
                leave(player);
                return true;
            }
            return !late;
        case Phase::LEAVING:
            if (state <= 0 && player.slot < 0) {
                EXPECT_EQ(netudp_client_disconnect_reason(player.client), player.end == End::PUT_OUT ? kPutOut : -1);
                enter_phase(player, Phase::AWAY, between(0.0, 2.0));
                return true;
            }
            return !late;
        }
        return false;
    }

    void run(double seconds) {
        for (const double end = time + seconds; time < end;) {
            time += 0.016;
            for (Player& player : players) {
                netudp_client_update(player.client, time);
            }
            netudp_server_update(server, time);
            for (int way = 0; way < 2; ++way) { /* to the relays, and from them to both ends */
                players.back().relay.settle();
                for (Player& player : players) {
                    player.relay.pump();
                }
            }
            players.back().relay.settle();
            for (Player& player : players) {
                receive(player);
                ASSERT_TRUE(act(player)) << "player " << (&player - players.data()) << " phase "
                                         << static_cast<int>(player.phase) << " visit " << player.visit << " state "
                                         << netudp_client_state(player.client) << " slot " << player.slot << " sent "
                                         << player.sent << " got " << player.got[0] << " " << player.got[1];
            }
        }
    }

    /* Nobody comes in any more, and all who play come to their end. */
    void empty_the_server() {
        open = false;
        run(8.0 + 2 * kPatience);
        for (const Player& player : players) {
            EXPECT_EQ(player.phase, Phase::AWAY);
        }
        EXPECT_TRUE(by_slot.empty());
        open = true;
    }
};

TEST_F(CrowdTest, AMinuteOfComingAndGoing) {
    ASSERT_NO_FATAL_FAILURE(run(15.0));
    ASSERT_NO_FATAL_FAILURE(empty_the_server());
    const double before = memory_held();
    const int visits_before = visits;

    ASSERT_NO_FATAL_FAILURE(run(60.0));
    ASSERT_NO_FATAL_FAILURE(empty_the_server());
    const double after = memory_held();

    std::printf("%d visits, %ld reliable messages, %d left, %d put out, memory %.1f MB then %.1f MB\n", visits,
                messages, reasons[NETUDP_REASON_LEFT], reasons[kPutOut], before, after);
    EXPECT_GT(visits - visits_before, 5 * kPlayers);
    EXPECT_EQ(reasons[NETUDP_REASON_LEFT] + reasons[kPutOut], visits) << "someone went for another reason";
    EXPECT_LT(after, before + 8.0);
}

} // namespace
