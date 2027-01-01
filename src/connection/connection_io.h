#ifndef NETUDP_CONNECTION_IO_H
#define NETUDP_CONNECTION_IO_H

/**
 * @file connection_io.h
 * @brief Sending and receiving of messages over a connection, shared by client and server.
 *
 * The sequence of a packet is the low 16 bits of its nonce counter, so it is not
 * written again in the payload. Payload: AckFields(8) | frame | frame | ...
 */

#include "connection.h"
#include "packet_io.h"
#include "../wire/frame.h"
#include <algorithm>

namespace netudp {

inline bool is_reliable_channel(uint8_t type) {
    return type == NETUDP_CHANNEL_RELIABLE_ORDERED || type == NETUDP_CHANNEL_RELIABLE_UNORDERED;
}

/** seal_packet for every packet of a connection: keeps packet_tracker level with the nonce counter. */
inline int seal_tracked(Connection& conn, uint64_t protocol_id, uint8_t prefix, int slot,
                        const uint8_t* payload, int payload_len, double now, uint8_t* out) {
    int total = seal_packet(conn.key_epoch, protocol_id, prefix, slot, payload, payload_len, now, out);
    if (total > 0) {
        conn.packet_tracker.send_packet(now);
        conn.ack_owed = false;
    }
    return total;
}

/**
 * Send what is due: lost reliable messages first, then the channel queues, many frames per packet.
 * @param send  void(const uint8_t* packet, int len), puts the packet in the socket
 */
template <typename Send>
void send_pending_messages(Connection& conn, uint64_t protocol_id, int slot, double now,
                           uint8_t* out, Send send) {
    if (!conn.budget.can_send()) {
        return;
    }

    uint8_t payload[NETUDP_MTU];
    int pos = 8;
    int frames = 0;

    auto flush = [&]() {
        write_ack_fields(conn.packet_tracker.build_ack_fields(now), payload);
        int total = seal_tracked(conn, protocol_id, PACKET_PREFIX_DATA, slot, payload, pos, now, out);
        if (total > 0) {
            send(out, total);
            conn.last_send_time = now;
            conn.stats.on_packet_sent(total);
            conn.stats.frames_coalesced += static_cast<uint32_t>(frames);
            conn.budget.consume(total);
        } else {
            NLOG_ERROR("[netudp] send_pending: encryption failed");
        }
        pos = 8;
        frames = 0;
    };
    /* Makes room for a frame. False when the bandwidth budget ended: the message stays where it is. */
    auto make_room = [&](int needed) {
        if (pos + needed > static_cast<int>(NETUDP_MTU)) {
            flush();
            return conn.budget.can_send();
        }
        return true;
    };

    conn.reliable_in_flight = false;
    uint8_t blocked = 0; /* reliable channels that must wait for acks */
    for (int ch = 0; ch < conn.num_channels; ++ch) {
        ReliableChannelState& rs = conn.rs(ch);
        if (rs.in_flight() > 0) {
            conn.reliable_in_flight = true;
        }
        if (rs.window_full()) {
            blocked |= static_cast<uint8_t>(1U << ch);
        }
    }

    if (conn.reliable_in_flight) {
        for (int ch = 0; ch < conn.num_channels; ++ch) {
            uint16_t due[RELIABLE_BUFFER_SIZE];
            int count = conn.rs(ch).find_retransmits(now, conn.rtt.rto(), due, RELIABLE_BUFFER_SIZE);
            for (int i = 0; i < count; ++i) {
                SentMessage* msg = conn.rs(ch).get_for_retransmit(due[i]);
                if (!make_room(6 + msg->data_len)) {
                    return;
                }
                pos += wire::write_reliable_frame(payload + pos, NETUDP_MTU - pos, static_cast<uint8_t>(ch),
                                                  msg->sequence, msg->data, msg->data_len);
                frames++;
                msg->packet_sequence = conn.packet_tracker.send_sequence();
                msg->send_time = now;
                msg->retry_count++;
            }
        }
    }

    int ch = 0;
    while ((ch = ChannelScheduler::next_channel_fast(conn.cdata->channels, conn.num_channels, now,
                                                     conn.pending_mask, blocked)) >= 0) {
        NETUDP_ZONE("conn::coalesce");
        const QueuedMessage& msg = conn.ch(ch).peek_send();
        uint8_t type = conn.ch(ch).type();
        int overhead = (type == NETUDP_CHANNEL_UNRELIABLE) ? 4 : 6;
        if (8 + overhead + msg.size > static_cast<int>(NETUDP_MTU)) {
            NLOG_ERROR("[netudp] send_pending: message of %d bytes does not fit a packet (ch=%d)", msg.size, ch);
            conn.ch(ch).dequeue_send(nullptr);
            continue;
        }
        if (!make_room(overhead + msg.size)) {
            return;
        }

        uint8_t* frame = payload + pos;
        int room = NETUDP_MTU - pos;
        if (type == NETUDP_CHANNEL_UNRELIABLE) {
            pos += wire::write_unreliable_frame(frame, room, static_cast<uint8_t>(ch), msg.data, msg.size);
        } else {
            uint16_t seq = msg.sequence;
            if (is_reliable_channel(type)) {
                ReliableChannelState& rs = conn.rs(ch);
                seq = rs.send_seq;
                rs.record_send(msg.data, msg.size, conn.packet_tracker.send_sequence(), now);
                conn.reliable_in_flight = true;
                if (rs.window_full()) {
                    blocked |= static_cast<uint8_t>(1U << ch);
                }
            }
            pos += wire::write_reliable_frame(frame, room, static_cast<uint8_t>(ch), seq, msg.data, msg.size);
        }
        frames++;
        conn.ch(ch).dequeue_send(nullptr);
    }

    if (frames > 0) {
        flush();
    }
}

inline void deliver_message(Connection& conn, int channel, uint16_t sequence, const uint8_t* data, int len) {
    DeliveredMessage msg;
    msg.size = (std::min)(len, static_cast<int>(NETUDP_MTU));
    std::memcpy(msg.data, data, static_cast<size_t>(msg.size));
    msg.channel = channel;
    msg.sequence = sequence;
    msg.valid = true;
    if (conn.delivered().push_back(msg)) {
        conn.stats.messages_received++;
    }
}

/** Hand over the ordered messages that wait for room in the delivered queue. */
inline void deliver_ordered_messages(Connection& conn) {
    for (int ch = 0; ch < conn.num_channels; ++ch) {
        if (conn.ch(ch).type() == NETUDP_CHANNEL_RELIABLE_ORDERED) {
            conn.rs(ch).deliver_ordered(
                [&](const uint8_t* data, int len, uint16_t seq) { deliver_message(conn, ch, seq, data, len); },
                conn.delivered().capacity() - conn.delivered().size());
        }
    }
}

/**
 * Take a message of a reliable or sequenced channel.
 * @return  False when there is no room: the packet must not be acked, so that the peer sends it again
 */
inline bool receive_numbered_message(Connection& conn, int ch, uint16_t seq, const uint8_t* data, int len) {
    uint8_t type = conn.ch(ch).type();
    ReliableChannelState& rs = conn.rs(ch);
    if (type == NETUDP_CHANNEL_UNRELIABLE_SEQUENCED) {
        if (conn.ch(ch).on_recv_unreliable_sequenced(seq)) {
            deliver_message(conn, ch, seq, data, len);
        }
        return true;
    }
    if (!is_reliable_channel(type)) {
        return true;
    }
    conn.ack_owed = true;
    if (type == NETUDP_CHANNEL_RELIABLE_ORDERED) {
        if (rs.is_beyond_window(seq)) {
            return false;
        }
        if (rs.buffer_received_ordered(seq, data, len)) {
            deliver_ordered_messages(conn);
        }
        return true;
    }
    if (rs.is_received_unordered(seq)) {
        return true;
    }
    if (conn.delivered().full()) {
        return false;
    }
    rs.mark_received_unordered(seq);
    deliver_message(conn, ch, seq, data, len);
    return true;
}

/**
 * Process the decrypted payload of a data or keepalive packet.
 * @param sequence  Low 16 bits of the nonce counter of the packet
 * @return          Reason (0 or more) when the peer disconnected, else -1
 */
inline int receive_payload(Connection& conn, uint16_t sequence, const uint8_t* pt, int pt_len, double now) {
    if (pt_len < 8) {
        return -1;
    }

    AckFields acks = read_ack_fields(pt);
    bool had_ack = conn.packet_tracker.is_acked(acks.ack);
    int newly_acked = conn.packet_tracker.process_acks(acks);
    for (int i = 0; i < newly_acked; ++i) {
        conn.congestion.on_packet_acked();
    }
    /* A delay at its limit is unknown: an idle peer acks in its next keepalive, up to a second later. */
    if (!had_ack && conn.packet_tracker.is_acked(acks.ack) && acks.ack_delay_us != 0xFFFFU) {
        conn.rtt.on_sample(conn.packet_tracker.get_send_time(acks.ack), now, acks.ack_delay_us);
        conn.congestion.on_rtt_sample();
    }
    for (int ch = 0; ch < conn.num_channels; ++ch) {
        conn.rs(ch).process_acks(acks);
    }

    bool all_taken = true;
    int pos = 8;
    while (pos < pt_len) {
        uint8_t frame_type = pt[pos++];

        if (frame_type == wire::FRAME_UNRELIABLE_DATA && pos + 3 <= pt_len) {
            uint8_t ch = pt[pos++];
            int msg_len = read_message_len(pt, pt_len, pos);
            if (msg_len < 0 || ch >= conn.num_channels) {
                break;
            }
            deliver_message(conn, ch, 0, pt + pos, msg_len);
            pos += msg_len;

        } else if (frame_type == wire::FRAME_RELIABLE_DATA && pos + 5 <= pt_len) {
            uint8_t ch = pt[pos++];
            uint16_t msg_seq = 0;
            std::memcpy(&msg_seq, pt + pos, 2);
            pos += 2;
            int msg_len = read_message_len(pt, pt_len, pos);
            if (msg_len < 0 || ch >= conn.num_channels) {
                break;
            }
            all_taken = receive_numbered_message(conn, ch, msg_seq, pt + pos, msg_len) && all_taken;
            pos += msg_len;

        } else if (frame_type == wire::FRAME_FRAGMENT_DATA && pos + 5 <= pt_len) {
            uint8_t ch = pt[pos++];
            uint16_t msg_id = 0;
            std::memcpy(&msg_id, pt + pos, 2);
            pos += 2;
            uint8_t frag_idx = pt[pos++];
            uint8_t frag_cnt = pt[pos++];
            int frag_len = pt_len - pos; /* Rest is fragment data */
            if (frag_len <= 0 || ch >= conn.num_channels) {
                break;
            }
            int out_size = 0;
            const uint8_t* complete = conn.frag().on_fragment_received(
                msg_id, frag_idx, frag_cnt, pt + pos, frag_len, NETUDP_MTU - 64, now, &out_size);
            if (complete != nullptr && out_size > 0) {
                deliver_message(conn, ch, 0, complete, out_size);
            }
            conn.stats.fragments_received++;
            break;

        } else if (frame_type == wire::FRAME_DISCONNECT) {
            return (pos < pt_len) ? pt[pos] : 0;
        } else {
            break; /* Unknown frame type */
        }
    }

    if (all_taken) {
        conn.packet_tracker.on_packet_received(sequence, now);
    }
    return -1;
}

} // namespace netudp

#endif /* NETUDP_CONNECTION_IO_H */
