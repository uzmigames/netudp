/**
 * @file test_lossy_network.cpp
 * @brief Real client and server talking through a UDP relay that loses,
 *        reorders, repeats and forges packets.
 */

#include "lossy_network.h"

namespace {

using namespace lossy;

class CryptoModeTest : public LossyNetworkTest, public ::testing::WithParamInterface<netudp_crypto_mode_t> {
protected:
    void SetUp() override {
        crypto_mode = static_cast<uint8_t>(GetParam());
        LossyNetworkTest::SetUp();
    }
};

TEST_P(CryptoModeTest, ConfiguredModeIsUsed) {
    relay.watch = "readable text";
    ASSERT_TRUE(connect());
    for (int channel : {UNRELIABLE, ORDERED}) {
        at_server.clear();
        at_client.clear();
        send_both(relay.watch, channel);
        wait_for(1, 60);
        EXPECT_EQ(at_server, std::vector<std::string>{relay.watch});
        EXPECT_EQ(at_client, std::vector<std::string>{relay.watch});
    }
    EXPECT_EQ(relay.watch_seen, GetParam() == NETUDP_CRYPTO_NONE);
}

TEST_P(CryptoModeTest, OtherModesAndUnprovenKeysAreRefused) {
    ASSERT_TRUE(connect());
    step(5);
    uint8_t used = netudp::crypto::select_cipher(crypto_mode, true);
    for (Direction dir : {TO_SERVER, TO_CLIENT}) {
        std::vector<std::string>& got = (dir == TO_SERVER) ? at_server : at_client;
        if (netudp::crypto::cipher_has_tag(used)) {
            for (uint8_t other : {NETUDP_CRYPTO_XOR, NETUDP_CRYPTO_AES_GCM, NETUDP_CRYPTO_XCHACHA20, NETUDP_CRYPTO_NONE}) {
                /* AES-GCM is built only on Windows, so nobody can seal with it elsewhere. */
                bool can_seal = other != NETUDP_CRYPTO_AES_GCM || netudp::crypto::aesgcm_available();
                if (other != used && can_seal) {
                    forge(dir, unreliable_frame(20), other);
                }
            }
        }
        forge(dir, unreliable_frame(20), used, 1); /* next epoch, but sealed with the keys of this one */
        EXPECT_TRUE(got.empty());
        forge(dir, unreliable_frame(20), used);
        EXPECT_EQ(got.size(), 1U);
        got.clear();
    }
    send_both("still here", ORDERED);
    wait_for(1, 60);
    EXPECT_EQ(at_server, std::vector<std::string>{"still here"});
    EXPECT_EQ(at_client, std::vector<std::string>{"still here"});
}

TEST_P(CryptoModeTest, PeerWithoutAesStillConnects) {
    using namespace netudp;
    relay.client_without_aes = true;
    relay.watch = "readable text";
    ASSERT_TRUE(connect());
    step(5);
    uint8_t used = crypto::select_cipher(crypto_mode, false);
    EXPECT_NE(used, NETUDP_CRYPTO_AES_GCM);
    forge(TO_SERVER, unreliable_frame(20), used);
    forge(TO_CLIENT, unreliable_frame(20), used);
    EXPECT_EQ(at_server.size(), 1U);
    EXPECT_EQ(at_client.size(), 1U);
}

TEST(CryptoMode, UnknownModeIsRefused) {
    netudp_init();
    netudp_server_config_t cfg = {};
    cfg.crypto_mode = NETUDP_CRYPTO_NONE + 1;
    EXPECT_EQ(netudp_server_create("127.0.0.1:19712", &cfg, 0.0), nullptr);
    netudp_term();
}

INSTANTIATE_TEST_SUITE_P(AllModes, CryptoModeTest,
                         ::testing::Values(NETUDP_CRYPTO_AUTO, NETUDP_CRYPTO_XOR, NETUDP_CRYPTO_AES_GCM,
                                           NETUDP_CRYPTO_XCHACHA20, NETUDP_CRYPTO_NONE));

TEST_F(LossyNetworkTest, LostPacketDoesNotStopTheOnesBehindIt) {
    ASSERT_TRUE(connect());
    send_both("a");
    step(2);
    relay.drop[TO_SERVER] = relay.drop[TO_CLIENT] = 1;
    send_both("lost");
    send_both("b");
    send_both("c");
    step(3);
    EXPECT_EQ(at_server, (Texts{"a", "b", "c"}));
    EXPECT_EQ(at_client, (Texts{"a", "b", "c"}));
}

TEST_F(LossyNetworkTest, ReorderedPacketsAreAllDelivered) {
    ASSERT_TRUE(connect());
    send_both("a");
    step(2);
    relay.swap_next[TO_SERVER] = relay.swap_next[TO_CLIENT] = true;
    send_both("b");
    send_both("c");
    send_both("d");
    step(3);
    EXPECT_EQ(at_server, (Texts{"a", "c", "b", "d"}));
    EXPECT_EQ(at_client, (Texts{"a", "c", "b", "d"}));
}

TEST_F(LossyNetworkTest, RepeatedPacketIsDeliveredOnce) {
    ASSERT_TRUE(connect());
    relay.repeat_next[TO_SERVER] = relay.repeat_next[TO_CLIENT] = true;
    send_both("a");
    send_both("b");
    step(3);
    EXPECT_EQ(at_server, (Texts{"a", "b"}));
    EXPECT_EQ(at_client, (Texts{"a", "b"}));
}

TEST_F(LossyNetworkTest, LostReliableMessageIsSentAgain) {
    ASSERT_TRUE(connect());
    for (int channel : {ORDERED, UNORDERED}) {
        at_server.clear();
        at_client.clear();
        relay.drop[TO_SERVER] = relay.drop[TO_CLIENT] = 1;
        send_both("a", channel);
        send_both("b", channel);
        step(120);
        if (channel == UNORDERED) {
            std::sort(at_server.begin(), at_server.end());
            std::sort(at_client.begin(), at_client.end());
        }
        EXPECT_EQ(at_server, (Texts{"a", "b"}));
        EXPECT_EQ(at_client, (Texts{"a", "b"}));
    }
}

TEST_F(LossyNetworkTest, LostAckGivesNoSecondDelivery) {
    ASSERT_TRUE(connect());
    for (int channel : {ORDERED, UNORDERED}) {
        at_server.clear();
        ASSERT_EQ(netudp_client_send(client, channel, "a", 1, 0), NETUDP_OK);
        relay.drop[TO_CLIENT] = 3;
        step(200);
        EXPECT_EQ(relay.drop[TO_CLIENT], 0);
        EXPECT_EQ(at_server, (Texts{"a"}));
    }
}

TEST_F(LossyNetworkTest, ManyQueuedMessagesAllArrive) {
    ASSERT_TRUE(connect());
    nap_ms = 0;
    for (int channel : {ORDERED, UNORDERED}) {
        at_server.clear();
        at_client.clear();
        Texts sent;
        for (int i = 0; i < 200; ++i) {
            sent.push_back(std::to_string(1000 + i) + std::string(400, 'x'));
            queue_both(sent.back(), channel);
        }
        wait_for(sent.size(), 1500);
        step(50);
        if (channel == UNORDERED) {
            std::sort(at_server.begin(), at_server.end());
            std::sort(at_client.begin(), at_client.end());
        }
        EXPECT_EQ(at_server, sent);
        EXPECT_EQ(at_client, sent);
    }
}

/* The app does not read for a while: nothing may be lost when its queue of 256 is full. */
TEST_F(LossyNetworkTest, SlowReaderLosesNothing) {
    ASSERT_TRUE(connect());
    nap_ms = 0;
    Texts sent;
    reading = false;
    for (int i = 0; i < 400; ++i) {
        sent.push_back(std::to_string(i));
        queue_both(sent.back(), i % 2 == 0 ? ORDERED : UNORDERED);
        step();
    }
    step(50);
    reading = true;
    wait_for(sent.size(), 1500);
    step(50);
    std::sort(sent.begin(), sent.end());
    std::sort(at_server.begin(), at_server.end());
    std::sort(at_client.begin(), at_client.end());
    EXPECT_EQ(at_server, sent);
    EXPECT_EQ(at_client, sent);
}

TEST_F(LossyNetworkTest, LateSequencedMessageIsDropped) {
    ASSERT_TRUE(connect());
    send_both("a", SEQUENCED);
    step(2);
    relay.swap_next[TO_SERVER] = relay.swap_next[TO_CLIENT] = true;
    send_both("b", SEQUENCED);
    send_both("c", SEQUENCED);
    send_both("d", SEQUENCED);
    step(3);
    EXPECT_EQ(at_server, (Texts{"a", "c", "d"}));
    EXPECT_EQ(at_client, (Texts{"a", "c", "d"}));
}

/* Keys change after one hour: messages before, during and after it arrive. */
TEST_F(LossyNetworkTest, ReliableMessagesSurviveKeyChange) {
    ASSERT_TRUE(connect());
    nap_ms = 0;
    dt = 3.0;
    Texts sent;
    for (int i = 0; i < 1300; ++i) {
        if (i % 5 == 0) {
            relay.drop[TO_SERVER] = relay.drop[TO_CLIENT] = 1;
            sent.push_back(std::to_string(i));
            queue_both(sent.back(), ORDERED);
        }
        step();
    }
    wait_for(sent.size(), 100);
    EXPECT_EQ(at_server, sent);
    EXPECT_EQ(at_client, sent);
}

TEST_F(LossyNetworkTest, BadLineDeliversEveryReliableMessageOnceInOrder) {
    ASSERT_TRUE(connect());
    nap_ms = 0;
    relay.bad_line = true;
    for (int channel : {ORDERED, UNORDERED}) {
        at_server.clear();
        at_client.clear();
        Texts sent;
        for (int i = 0; i < 600; ++i) {
            sent.push_back(std::to_string(1000 + i) + std::string(static_cast<size_t>(i % 300), 'x'));
            queue_both(sent.back(), channel);
            if (i % 3 == 0) {
                step();
            }
        }
        wait_for(sent.size(), 3000);
        step(100);
        if (channel == UNORDERED) {
            std::sort(at_server.begin(), at_server.end());
            std::sort(at_client.begin(), at_client.end());
        }
        EXPECT_EQ(at_server, sent);
        EXPECT_EQ(at_client, sent);
    }
}

TEST_F(LossyNetworkTest, LostAcceptedAnswerIsSentAgain) {
    relay.drop[TO_CLIENT] = 1;
    ASSERT_TRUE(connect());
    send_both("a");
    step(3);
    EXPECT_EQ(at_server, (Texts{"a"}));
    EXPECT_EQ(at_client, (Texts{"a"}));
}

TEST_F(LossyNetworkTest, ForgedMessageOverMtuIsRefused) {
    ASSERT_TRUE(connect());
    forge(TO_SERVER, unreliable_frame(NETUDP_MTU + 100));
    forge(TO_CLIENT, unreliable_frame(NETUDP_MTU + 100));
    send_both("a");
    step(3);
    EXPECT_EQ(at_server, (Texts{"a"}));
    EXPECT_EQ(at_client, (Texts{"a"}));
}

/* Proves that the forged packets above are refused for their size only. */
TEST_F(LossyNetworkTest, ForgedMessageOfMtuSizeIsDelivered) {
    ASSERT_TRUE(connect());
    forge(TO_SERVER, unreliable_frame(NETUDP_MTU));
    forge(TO_CLIENT, unreliable_frame(NETUDP_MTU));
    EXPECT_EQ(at_server, (Texts{std::string(NETUDP_MTU, 'x')}));
    EXPECT_EQ(at_client, (Texts{std::string(NETUDP_MTU, 'x')}));
}

TEST_F(LossyNetworkTest, ForgedFragmentOfUnknownChannelIsRefused) {
    ASSERT_TRUE(connect());
    forge(TO_SERVER, {netudp::wire::FRAME_FRAGMENT_DATA, 200, 1, 0, 0, 1, 'x'});
    EXPECT_TRUE(at_server.empty());
}

/* Every 4 bytes hold their own position and the seed, so a fragment in the wrong place shows. */
std::string large_text(int size, int seed) {
    std::string text(static_cast<size_t>(size), '\0');
    for (int i = 0; i < size; ++i) {
        unsigned word = static_cast<unsigned>(i / 4) * 31U + static_cast<unsigned>(seed) * 1000003U;
        text[static_cast<size_t>(i)] = static_cast<char>(word >> ((i % 4) * 8));
    }
    return text;
}

TEST_F(LossyNetworkTest, LargeMessagesArriveOnEveryChannel) {
    ASSERT_TRUE(connect());
    for (int channel : {UNRELIABLE, ORDERED, UNORDERED, SEQUENCED}) {
        for (int size : {1186, 1187, 1190, 1200, 1201, 2372, 2373, 64 * 1024, NETUDP_MAX_MESSAGE_SIZE}) {
            at_server.clear();
            at_client.clear();
            std::string text = large_text(size, channel);
            queue_both(text, channel);
            wait_for(1, 1000);
            EXPECT_TRUE(at_server == Texts{text}) << "to server, channel " << channel << " size " << size;
            EXPECT_TRUE(at_client == Texts{text}) << "to client, channel " << channel << " size " << size;
        }
    }
    std::string over = large_text(NETUDP_MAX_MESSAGE_SIZE + 1, 0);
    EXPECT_NE(netudp_client_send(client, ORDERED, over.data(), static_cast<int>(over.size()), 0), NETUDP_OK);
    EXPECT_NE(netudp_server_send(server, 0, ORDERED, over.data(), static_cast<int>(over.size()), 0), NETUDP_OK);
}

TEST_F(LossyNetworkTest, LargeReliableMessagesSurviveBadLine) {
    ASSERT_TRUE(connect());
    nap_ms = 0;
    relay.bad_line = true;
    for (int channel : {ORDERED, UNORDERED}) {
        at_server.clear();
        at_client.clear();
        Texts sent;
        for (int i = 0; i < 60; ++i) {
            /* one of 288 KB, some of 20 KB, many of 2 fragments, small ones between them */
            int size = (i == 30) ? NETUDP_MAX_MESSAGE_SIZE : (i % 10 == 0) ? 20000 : (i % 3 == 0) ? 50 : 1300 + i;
            sent.push_back(large_text(size, i));
            queue_both(sent.back(), channel);
        }
        wait_for(sent.size(), 20000);
        step(100);
        if (channel == UNORDERED) {
            std::sort(sent.begin(), sent.end());
            std::sort(at_server.begin(), at_server.end());
            std::sort(at_client.begin(), at_client.end());
        }
        EXPECT_TRUE(at_server == sent) << "to server, channel " << channel << " got " << at_server.size();
        EXPECT_TRUE(at_client == sent) << "to client, channel " << channel << " got " << at_client.size();
    }
}

/* Lost fragments lose their own message only, also when many stay incomplete. */
TEST_F(LossyNetworkTest, LargeUnreliableMessagesArriveWholeOrNotAtAll) {
    ASSERT_TRUE(connect());
    nap_ms = 0;
    relay.bad_line = true;
    for (int channel : {UNRELIABLE, SEQUENCED}) {
        at_server.clear();
        at_client.clear();
        Texts sent;
        for (int i = 0; i < 200; ++i) {
            sent.push_back(large_text(4000, i));
            queue_both(sent.back(), channel);
            step();
        }
        step(1700); /* under this loss the send rate falls to its floor of 32 KB/s */
        for (const Texts* got : {&at_server, &at_client}) {
            EXPECT_GT(got->size(), 40U) << "channel " << channel;
            for (const std::string& text : *got) {
                EXPECT_EQ(std::count(got->begin(), got->end(), text), 1);
                EXPECT_TRUE(std::find(sent.begin(), sent.end(), text) != sent.end());
            }
        }
    }
}

/* Key change, without network: the first packet of the new keys is the lost one. */
TEST_F(LossyNetworkTest, KeyChangeSurvivesLossReorderAndRepeat) {
    using namespace netudp;
    crypto::KeyEpoch a;
    crypto::KeyEpoch b;
    std::memset(a.tx_key, 1, 32);
    std::memset(a.rx_key, 2, 32);
    std::memset(b.tx_key, 2, 32);
    std::memset(b.rx_key, 1, 32);

    const uint8_t text[4] = {'t', 'e', 's', 't'};
    uint8_t old_packet[64];
    uint8_t lost[64];
    uint8_t packet[64];
    uint8_t out[64];

    int old_len = seal_packet(a, kProtocol, PACKET_PREFIX_DATA, 3, text, 4, 1.0, old_packet);
    ASSERT_EQ(old_len, 4 + 24);

    a.tx_nonce_counter = crypto::REKEY_NONCE_THRESHOLD + 7;
    ASSERT_GT(seal_packet(a, kProtocol, PACKET_PREFIX_DATA, 3, text, 4, 1.0, lost), 0);
    EXPECT_EQ(a.epoch_number, 1U);
    EXPECT_EQ(a.tx_nonce_counter, 8U); /* the packet sequence (low 16 bits) does not restart */
    int len = seal_packet(a, kProtocol, PACKET_PREFIX_DATA, 3, text, 4, 1.0, packet);

    /* A forged packet of the next epoch must not change the keys. */
    packet[len - 1] ^= 1;
    EXPECT_LT(open_packet(b, kProtocol, packet, len, true, 1.0, out), 0);
    EXPECT_EQ(b.epoch_number, 0U);
    packet[len - 1] ^= 1;

    EXPECT_EQ(open_packet(b, kProtocol, packet, len, true, 1.0, out), 4);
    EXPECT_EQ(b.epoch_number, 1U);
    EXPECT_LT(open_packet(b, kProtocol, packet, len, true, 1.0, out), 0);

    /* The late packet of the old keys is taken once. */
    EXPECT_EQ(open_packet(b, kProtocol, old_packet, old_len, true, 1.0, out), 4);
    EXPECT_LT(open_packet(b, kProtocol, old_packet, old_len, true, 1.0, out), 0);

    /* And the other direction goes on with the new keys. */
    len = seal_packet(b, kProtocol, PACKET_PREFIX_DATA, PACKET_NO_SLOT, text, 4, 1.0, packet);
    EXPECT_EQ(open_packet(a, kProtocol, packet, len, false, 1.0, out), 4);

    for (int cut = 0; cut < 9; ++cut) {
        EXPECT_LT(open_packet(b, kProtocol, old_packet, cut, true, 1.0, out), 0);
    }
}

} // namespace
