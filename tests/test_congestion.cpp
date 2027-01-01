/**
 * @file test_congestion.cpp
 * @brief The send rate of a connection follows the packets that the acks show as lost.
 */

#include "../src/connection/connection_io.h"

#include <gtest/gtest.h>
#include <memory>

namespace {

/* Two ends of a connection that only send packets and acks. */
struct AckedLine {
    std::unique_ptr<netudp::Connection> sender = std::make_unique<netudp::Connection>();
    netudp::PacketTracker receiver;
    uint64_t sequence = 0;
    double time = 0.0;

    AckedLine() {
        netudp_channel_config_t channel = {};
        channel.type = NETUDP_CHANNEL_UNRELIABLE;
        sender->init_subsystems(&channel, 1, time);
    }

    /* Ticks with some packets each and one ack for all of them; each `lose`-th packet is lost. */
    void run(int ticks, int packets, int lose) {
        for (int i = 0; i < ticks; ++i) {
            time += 0.1;
            for (int j = 0; j < packets; ++j) {
                uint16_t number = sender->packet_tracker.send_packet(time);
                if (lose == 0 || ++sequence % static_cast<uint64_t>(lose) != 0) {
                    receiver.on_packet_received(number, time);
                }
            }
            uint8_t ack[8];
            netudp::write_ack_fields(receiver.build_ack_fields(time), ack);
            EXPECT_EQ(netudp::receive_payload(*sender, static_cast<uint64_t>(i), ack, 8, time), -1);
            sender->congestion.evaluate();
        }
    }
};

TEST(Congestion, SendRateFallsUnderLossAndRisesAgain) {
    AckedLine line;
    const uint32_t full = line.sender->congestion.max_send_rate();

    line.run(50, 60, 0); /* more packets in one burst than the acks can tell of: no loss */
    EXPECT_EQ(line.sender->congestion.send_rate(), full);

    line.run(50, 4, 5);
    EXPECT_NEAR(line.sender->congestion.loss_rate(), 0.2F, 0.05F);
    EXPECT_LT(line.sender->congestion.send_rate(), full / 2);

    line.run(200, 4, 0);
    EXPECT_EQ(line.sender->congestion.send_rate(), full);
}

TEST(Congestion, OneLostPacketIsPunishedOnce) {
    AckedLine line;
    const uint32_t full = line.sender->congestion.max_send_rate();
    line.run(6, 1, 6); /* a quiet player: one packet of few is a large part */
    line.run(8, 1, 0);
    EXPECT_GE(line.sender->congestion.send_rate(), full * 3 / 4);
}

} // namespace
