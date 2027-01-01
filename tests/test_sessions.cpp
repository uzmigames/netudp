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
    /* The server forgets the client, then the client comes back with the same token from the same address. */
    bool come_back() {
        netudp_client_disconnect(client);
        time += 11.0;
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
