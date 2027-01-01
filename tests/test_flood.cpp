/**
 * @file test_flood.cpp
 * @brief Honest players come in while someone floods the server with bad packets.
 */

#include "lossy_network.h"
#include "../src/connection/ddos.h"
#include "../src/connection/rate_limiter.h"

namespace {

using namespace lossy;

netudp_address_t address_number(int i) {
    netudp_address_t address = {};
    address.type = NETUDP_ADDRESS_IPV4;
    address.port = 1000;
    address.data.ipv4[0] = 10;
    address.data.ipv4[1] = static_cast<uint8_t>(i >> 16);
    address.data.ipv4[2] = static_cast<uint8_t>(i >> 8);
    address.data.ipv4[3] = static_cast<uint8_t>(i);
    return address;
}

class FloodTest : public LossyNetworkTest {
protected:
    netudp::Socket attacker;

    void SetUp() override {
        LossyNetworkTest::SetUp();
        netudp_address_t any = {};
        any.type = NETUDP_ADDRESS_IPV4;
        any.data.ipv4[0] = 127;
        any.data.ipv4[3] = 1;
        ASSERT_EQ(netudp::socket_create(&attacker, &any, 1 << 20, 1 << 20), NETUDP_OK);
    }

    void TearDown() override {
        netudp::socket_destroy(&attacker);
        LossyNetworkTest::TearDown();
    }

    /* More than 10 thousand bad packets in each second of the game. */
    void flooded_step() {
        uint8_t packet[netudp::CONNECTION_REQUEST_BYTES] = {};
        std::memcpy(packet + 1, NETUDP_VERSION_INFO, NETUDP_VERSION_INFO_BYTES);
        std::memcpy(packet + 14, &kProtocol, sizeof(kProtocol));
        std::memset(packet + 22, 0x7F, 8); /* expires in a far future */
        for (int i = 0; i < 250; ++i) {
            netudp::socket_send(&attacker, &relay.server, packet, i % 2 == 0 ? netudp::CONNECTION_REQUEST_BYTES : 30);
        }
        step();
    }
};

TEST_F(FloodTest, HonestPlayerComesIn) {
    netudp_client_disconnect(client); /* SetUp began to connect */
    for (int i = 0; i < 130; ++i) {
        flooded_step();
    }
    netudp_server_stats_t stats = {};
    netudp_server_get_stats(server, &stats);
    ASSERT_EQ(stats.ddos_severity, static_cast<uint8_t>(netudp::DDoSSeverity::Critical));

    netudp_client_connect(client, token);
    for (int i = 0; i < 60 && netudp_client_state(client) != 3; ++i) {
        flooded_step();
    }
    ASSERT_EQ(netudp_client_state(client), 3);
    for (int i = 0; i < 20; ++i) {
        queue_both("under the flood", ORDERED);
        flooded_step();
    }
    wait_for(20, 50);
    EXPECT_EQ(at_server.size(), 20U);
    EXPECT_EQ(at_client.size(), 20U);
}

TEST(RateLimiter, LimitsAnAddressAlsoAfterManyOthers) {
    netudp::RateLimiter limiter;
    for (int i = 0; i < 100000; ++i) {
        netudp_address_t address = address_number(i);
        ASSERT_TRUE(limiter.allow(&address, 1.0)) << i; /* an address never seen has its full burst */
    }
    netudp_address_t loud = address_number(200000);
    int allowed = 0;
    for (int i = 0; i < 1000; ++i) {
        allowed += limiter.allow(&loud, 1.0) ? 1 : 0;
    }
    EXPECT_EQ(allowed, netudp::RateLimiter::BURST);

    allowed = 0;
    for (int i = 0; i < 1000; ++i) {
        allowed += limiter.allow(&loud, 1.0 + 0.001 * i) ? 1 : 0;
    }
    EXPECT_NEAR(allowed, netudp::RateLimiter::RATE, 2);
}

} // namespace
