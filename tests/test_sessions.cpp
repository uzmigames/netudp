/**
 * @file test_sessions.cpp
 * @brief How connections begin and end: the same token again, leaving, being put out, several servers.
 */

#include "lossy_network.h"
#include "../src/connection/token_replay.h"

namespace {

using namespace lossy;

class SessionTest : public LossyNetworkTest {
protected:
    int connected = 0;
    std::vector<int> reasons; /* what on_disconnect got */
    int put_out_on_connect = -1;

    void configure(netudp_server_config_t& config) override {
        config.callback_context = this;
        config.on_connect = [](void* ctx, int index, uint64_t, const uint8_t*) {
            auto* self = static_cast<SessionTest*>(ctx);
            self->connected++;
            if (self->put_out_on_connect >= 0) {
                netudp_server_disconnect_client(self->server, index, self->put_out_on_connect);
            }
        };
        config.on_disconnect = [](void* ctx, int index, int reason) {
            auto* self = static_cast<SessionTest*>(ctx);
            self->reasons.push_back(reason);
            EXPECT_EQ(netudp_server_disconnect_client(self->server, index, 1), NETUDP_ERROR_NOT_CONNECTED);
        };
    }

    /* The client leaves and comes back with the same token from the same address. */
    bool come_back() {
        netudp_client_disconnect(client);
        step(3);
        at_server.clear();
        at_client.clear();
        netudp_client_connect(client, token);
        return connect();
    }
};

TEST_F(SessionTest, SameTokenAgainGetsNewKeys) {
    ASSERT_TRUE(connect());
    for (int i = 0; i < 5; ++i) {
        send_both("old message");
    }
    step(2);
    std::vector<uint8_t> to_server = relay.last[TO_SERVER];
    std::vector<uint8_t> to_client = relay.last[TO_CLIENT];
    ASSERT_EQ(at_server.size(), 5U);
    ASSERT_EQ(at_client.size(), 5U);

    ASSERT_TRUE(come_back());

    /* With the old keys both would be taken, and each nonce would be used a second time. */
    netudp::socket_send(&relay.socket, &relay.server, to_server.data(), static_cast<int>(to_server.size()));
    netudp::socket_send(&relay.socket, &relay.client, to_client.data(), static_cast<int>(to_client.size()));
    step(3);
    EXPECT_TRUE(at_server.empty());
    EXPECT_TRUE(at_client.empty());

    send_both("new message");
    step(2);
    EXPECT_EQ(at_server, Texts{"new message"});
    EXPECT_EQ(at_client, Texts{"new message"});
}

TEST_F(SessionTest, ServerLearnsAtOnceThatAClientLeft) {
    ASSERT_TRUE(connect());
    relay.drop[TO_SERVER] = 5; /* the first notices are lost */
    netudp_client_disconnect(client);
    step(3);
    EXPECT_EQ(reasons, std::vector<int>{NETUDP_REASON_LEFT});
    EXPECT_EQ(netudp_client_disconnect_reason(client), -1);

    ASSERT_TRUE(come_back());
    EXPECT_EQ(connected, 2);
    netudp_client_destroy(client);
    client = nullptr;
    step(3);
    EXPECT_EQ(reasons.size(), 2U);
}

TEST_F(SessionTest, ServerPutsAClientOut) {
    ASSERT_TRUE(connect());
    EXPECT_EQ(netudp_server_disconnect_client(nullptr, 0, 1), NETUDP_ERROR_INVALID_PARAM);
    EXPECT_EQ(netudp_server_disconnect_client(server, 4, 1), NETUDP_ERROR_INVALID_PARAM);
    EXPECT_EQ(netudp_server_disconnect_client(server, 0, 256), NETUDP_ERROR_INVALID_PARAM);
    EXPECT_EQ(netudp_server_disconnect_client(server, 1, 1), NETUDP_ERROR_NOT_CONNECTED);

    relay.drop[TO_CLIENT] = 5;
    EXPECT_EQ(netudp_server_disconnect_client(server, 0, 42), NETUDP_OK);
    EXPECT_EQ(reasons, std::vector<int>{42});
    EXPECT_EQ(netudp_server_disconnect_client(server, 0, 42), NETUDP_ERROR_NOT_CONNECTED);
    step(3);
    EXPECT_EQ(netudp_client_state(client), 0);
    EXPECT_EQ(netudp_client_disconnect_reason(client), 42);

    ASSERT_TRUE(come_back());
    EXPECT_EQ(netudp_client_disconnect_reason(client), -1);
    send_both("again");
    step(2);
    EXPECT_EQ(at_server, Texts{"again"});
    EXPECT_EQ(at_client, Texts{"again"});
    EXPECT_EQ(reasons.size(), 1U);
}

TEST_F(SessionTest, ServerPutsAClientOutAsItComes) {
    put_out_on_connect = 7;
    step(20);
    EXPECT_EQ(netudp_client_disconnect_reason(client), 7);
    EXPECT_EQ(connected, 1);
    EXPECT_EQ(reasons, std::vector<int>{7});
}

TEST_F(SessionTest, PacketHandlerPutsAClientOut) {
    ASSERT_TRUE(connect());
    netudp_server_set_packet_handler(server, 'x', [](void* ctx, int index, const void*, int, int) {
        netudp_server_disconnect_client(static_cast<netudp_server_t*>(ctx), index, 9);
    }, server);
    EXPECT_EQ(netudp_client_send(client, ORDERED, "x1", 2, NETUDP_SEND_RELIABLE), NETUDP_OK);
    EXPECT_EQ(netudp_client_send(client, ORDERED, "x2", 2, NETUDP_SEND_RELIABLE), NETUDP_OK);
    step(4);
    EXPECT_EQ(reasons, std::vector<int>{9});
    EXPECT_EQ(netudp_client_disconnect_reason(client), 9);
}

TEST_F(SessionTest, ServerThatStopsTellsItsClients) {
    ASSERT_TRUE(connect());
    netudp_server_stop(server);
    step(3);
    EXPECT_EQ(netudp_client_disconnect_reason(client), NETUDP_REASON_SERVER_STOPPED);
}

TEST_F(SessionTest, TokenLifeIsMeasuredByTheClock) {
    time = 4.0e9; /* the time of the game is not the clock: it may be far beyond the life of every token */
    step();
    netudp_client_connect(client, token);
    EXPECT_TRUE(connect());
    netudp_client_disconnect(client);
    step(3);

    time = 4.0e9 + 10.0;
    const char* servers[] = {"127.0.0.1:19711"};
    ASSERT_EQ(netudp_generate_connect_token(1, servers, 1, 10, 7, kProtocol, key, nullptr, token), NETUDP_OK);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    netudp_client_connect(client, token);
    EXPECT_FALSE(connect());
}

TEST_F(SessionTest, ExpiredTokenIsRefusedAlsoWhenTheGameJustBegan) {
    const char* servers[] = {"127.0.0.1:19711"};
    ASSERT_EQ(netudp_generate_connect_token(1, servers, 1, 10, 7, kProtocol, key, nullptr, token), NETUDP_OK);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    netudp_client_connect(client, token);
    EXPECT_FALSE(connect());
}

TEST_F(SessionTest, ClientGoesOnToTheNextServerOfTheToken) {
    const char* servers[] = {"127.0.0.1:19719", "127.0.0.1:19711"}; /* nobody answers at the first */
    ASSERT_EQ(netudp_generate_connect_token(2, servers, 300, 1, 7, kProtocol, key, nullptr, token), NETUDP_OK);
    netudp_client_connect(client, token);
    for (int i = 0; i < 2 && !connect(); ++i) {
    }
    EXPECT_EQ(netudp_client_state(client), 3);
}

TEST(TokenReplay, RemembersEveryTokenUntilItExpires) {
    netudp::TokenReplayGuard used;
    netudp_address_t first = {};
    netudp_address_t other = {};
    ASSERT_EQ(netudp_parse_address("10.0.0.1:1000", &first), NETUDP_OK);
    ASSERT_EQ(netudp_parse_address("10.0.0.2:1000", &other), NETUDP_OK);

    constexpr uint64_t kTokens = 5000;
    for (uint64_t i = 0; i < kTokens; ++i) {
        ASSERT_TRUE(used.may_use(i, first));
        used.record(i, first, i < 1000 ? 100 : 200);
    }
    for (uint64_t i = 0; i < kTokens; ++i) {
        ASSERT_FALSE(used.may_use(i, other)) << i;
        ASSERT_TRUE(used.may_use(i, first)) << i;
    }
    used.remove_expired(100);
    EXPECT_EQ(used.size(), 4000);
    used.remove_expired(200);
    EXPECT_EQ(used.size(), 0);
}

} // namespace
