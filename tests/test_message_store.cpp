/**
 * What the messages of a connection cost: places that are used again, little memory for a quiet
 * player, and nothing lost when there is no memory for a while.
 */

#include "lossy_network.h"
#include "../src/channel/message_store.h"
#include "../src/connection/connection.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <new>
#include <string>
#include <vector>

using lossy::LossyNetworkTest;

namespace {
/* A block of places is the only thing of this size that the library takes without throwing */
constexpr size_t kBlockBytes = netudp::MessageStore::BLOCK_PLACES * static_cast<size_t>(NETUDP_MTU);
bool g_no_blocks = false;
int g_blocks_refused = 0;
} // namespace

void* operator new(size_t size, const std::nothrow_t&) noexcept {
    if (g_no_blocks && size >= kBlockBytes && size < kBlockBytes + 64) {
        ++g_blocks_refused;
        return nullptr;
    }
    try {
        return ::operator new(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

TEST(MessageStore, PlaceIsUsedAgain) {
    netudp::MessageStore store;
    const uint8_t bytes[3] = {1, 2, 3};
    netudp::MessagePlace first = netudp::copy_message(&store, bytes, 3);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first[2], 3);
    const uint8_t* where = first.get();
    first.reset();
    EXPECT_EQ(store.take().get(), where);
}

TEST(MessageStore, GrowsAndKeepsEveryMessageApart) {
    netudp::MessageStore store;
    std::vector<netudp::MessagePlace> held;
    std::vector<uint8_t> bytes(NETUDP_MTU);
    for (int i = 0; i < 100; ++i) {
        std::fill(bytes.begin(), bytes.end(), static_cast<uint8_t>(i));
        held.push_back(netudp::copy_message(&store, bytes.data(), NETUDP_MTU));
        ASSERT_NE(held.back(), nullptr);
    }
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(held[i][0], i);
        EXPECT_EQ(held[i][NETUDP_MTU - 1], i);
    }
}

TEST(MessageStore, ReleaseWaitsForAMessageStillHeld) {
    netudp::MessageStore store;
    netudp::MessagePlace held = store.take();
    ASSERT_NE(held, nullptr);
    held[0] = 7;
    store.release();
    EXPECT_EQ(held[0], 7);
    held.reset();
    store.release();
    EXPECT_NE(store.take(), nullptr);
}

TEST(MessageStore, MessageOverMtuGoesToTheHeap) {
    netudp::MessageStore store;
    std::vector<uint8_t> bytes(NETUDP_MTU + 1, 9);
    netudp::MessagePlace place = netudp::copy_message(&store, bytes.data(), NETUDP_MTU + 1);
    ASSERT_NE(place, nullptr);
    EXPECT_EQ(place.get_deleter().store, nullptr);
    EXPECT_EQ(place[NETUDP_MTU], 9);
}

TEST(MessageStore, JoinIsCheap) {
    EXPECT_LT(sizeof(netudp::ConnectionData) + kBlockBytes, 128U * 1024U);
}

class MessageMemoryTest : public LossyNetworkTest {
protected:
    void TearDown() override {
        g_no_blocks = false;
        LossyNetworkTest::TearDown();
    }
};

TEST_F(MessageMemoryTest, ReliableMessagesSurviveATimeWithoutMemory) {
    ASSERT_TRUE(connect());
    for (int channel : {ORDERED, UNORDERED}) {
        at_server.clear();
        g_blocks_refused = 0;
        reading = false; /* what waits for the reader takes the places */
        std::vector<std::string> sent;
        for (int i = 0; i < 250; ++i) {
            sent.push_back("message " + std::to_string(i));
            ASSERT_EQ(netudp_client_send(client, channel, sent.back().data(),
                                         static_cast<int>(sent.back().size()), 0), NETUDP_OK);
        }
        g_no_blocks = true;
        step(30);
        EXPECT_GT(g_blocks_refused, 0);
        g_no_blocks = false;
        reading = true;
        step(400);
        if (channel == UNORDERED) {
            std::sort(at_server.begin(), at_server.end());
            std::sort(sent.begin(), sent.end());
        }
        EXPECT_EQ(at_server, sent);
    }
}

static void put_out(void* server, int client_index, const void* data, int size, int /*channel*/) {
    netudp_server_disconnect_client(static_cast<netudp_server_t*>(server), client_index, 1);
    /* The bytes still belong to the handler */
    EXPECT_EQ(std::string(static_cast<const char*>(data), static_cast<size_t>(size)), "\x05 goodbye");
}

TEST_F(MessageMemoryTest, HandlerKeepsItsMessageAfterPuttingTheClientOut) {
    ASSERT_TRUE(connect());
    netudp_server_set_packet_handler(server, 5, put_out, server);
    ASSERT_EQ(netudp_client_send(client, ORDERED, "\x05 goodbye", 9, NETUDP_SEND_NO_DELAY), NETUDP_OK);
    step(5);
    EXPECT_NE(netudp_client_state(client), 3);
}
