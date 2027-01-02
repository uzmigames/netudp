#ifndef NETUDP_RELIABLE_CHANNEL_H
#define NETUDP_RELIABLE_CHANNEL_H

/**
 * @file reliable_channel.h
 * @brief Per-channel reliable message sequencing, retransmission, ordered delivery.
 *
 * Layer 2 reliability: independent from packet-level acks (Layer 1).
 * Each reliable channel tracks its own send_seq/recv_seq and retransmit state.
 */

#include "packet_tracker.h"
#include "../channel/message_store.h"
#include "../core/log.h"
#include "../profiling/profiler.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <utility>

namespace netudp {

struct SentMessage {
    uint16_t sequence = 0;
    uint16_t packet_sequence = 0;  /* Which packet carried this message */
    double   send_time = 0.0;
    int      retry_count = 0;
    MessagePlace data;             /* Given back when the peer confirms it */
    int      data_len = 0;
    uint8_t  frag_index = 0;
    uint8_t  frag_count = 0;       /* 0 = whole message, else this is one fragment of it */
    bool     acked = false;
    bool     valid = false;
};

struct ReceivedMessage {
    uint16_t sequence = 0;
    MessagePlace data;
    int      data_len = 0;
    uint8_t  frag_index = 0;
    uint8_t  frag_count = 0;
    bool     valid = false;
};

static constexpr int RELIABLE_BUFFER_SIZE = 64;

class ReliableChannelState {
public:
    uint16_t send_seq = 0;
    uint16_t recv_seq = 0;       /* Next expected from remote */
    uint16_t oldest_unacked = 0;

    /** Messages from the oldest one that the peer did not confirm up to the last one sent. */
    int in_flight() const { return static_cast<uint16_t>(send_seq - oldest_unacked); }

    /** No room for another message until the oldest one is confirmed. */
    bool window_full() const { return in_flight() >= RELIABLE_BUFFER_SIZE; }

    /** Record a sent reliable message. False when the window is full or there is no memory. */
    bool record_send(const uint8_t* data, int len, uint16_t packet_seq, double time,
                     uint8_t frag_index = 0, uint8_t frag_count = 0) {
        NETUDP_ZONE("rel::record_send");
        if (len <= 0 || len > NETUDP_MTU || window_full()) {
            return false;
        }
        MessagePlace copy = copy_message(places_, data, len);
        if (copy == nullptr) {
            return false;
        }

        int idx = send_seq % RELIABLE_BUFFER_SIZE;
        SentMessage& msg = sent_buffer_[idx];
        msg.sequence = send_seq;
        msg.packet_sequence = packet_seq;
        msg.send_time = time;
        msg.retry_count = 0;
        msg.data = std::move(copy);
        msg.data_len = len;
        msg.frag_index = frag_index;
        msg.frag_count = frag_count;
        msg.acked = false;
        msg.valid = true;

        send_seq++;
        return true;
    }

    /** Mark a message as acked. */
    void mark_acked(uint16_t msg_seq) {
        NETUDP_ZONE("rel::mark_acked");
        int idx = msg_seq % RELIABLE_BUFFER_SIZE;
        if (sent_buffer_[idx].valid && sent_buffer_[idx].sequence == msg_seq) {
            sent_buffer_[idx].acked = true;
            sent_buffer_[idx].data.reset();
        }

        /* Advance oldest_unacked */
        while (oldest_unacked != send_seq) {
            int oidx = oldest_unacked % RELIABLE_BUFFER_SIZE;
            if (!sent_buffer_[oidx].acked || sent_buffer_[oidx].sequence != oldest_unacked) {
                break;
            }
            sent_buffer_[oidx].valid = false;
            oldest_unacked++;
        }
    }

    /** Mark every message whose last packet is confirmed by these ack fields. */
    void process_acks(const AckFields& fields) {
        uint16_t end = send_seq;
        for (uint16_t seq = oldest_unacked; seq != end; ++seq) {
            const SentMessage* msg = get_for_retransmit(seq);
            if (msg == nullptr) {
                continue;
            }
            uint16_t back = static_cast<uint16_t>(fields.ack - msg->packet_sequence);
            if (back == 0 || (back <= 32 && ((fields.ack_bits >> (back - 1)) & 1U) != 0)) {
                mark_acked(seq);
            }
        }
    }

    /** Get a sent message for retransmission. Returns nullptr if acked or invalid. */
    SentMessage* get_for_retransmit(uint16_t msg_seq) {
        int idx = msg_seq % RELIABLE_BUFFER_SIZE;
        SentMessage& msg = sent_buffer_[idx];
        if (msg.valid && msg.sequence == msg_seq && !msg.acked) {
            return &msg;
        }
        return nullptr;
    }

    /** Find messages that need retransmission (timed out based on RTO).
     *  They are never given up: an ordered channel would stop for good. The connection timeout decides. */
    int find_retransmits(double now, double rto, uint16_t* out_seqs, int max_count) {
        NETUDP_ZONE("rel::find_retransmits");
        int count = 0;
        for (uint16_t seq = oldest_unacked; seq != send_seq && count < max_count; seq++) {
            int idx = seq % RELIABLE_BUFFER_SIZE;
            SentMessage& msg = sent_buffer_[idx];
            if (!msg.valid || msg.sequence != seq || msg.acked) {
                continue;
            }

            double effective_rto = rto * (1 << (std::min)(msg.retry_count, 5));
            if (now - msg.send_time >= effective_rto) {
                out_seqs[count++] = seq;
            }
        }
        return count;
    }

    /* --- Receive: Reliable Ordered --- */

    /** More than a window ahead of the next message to deliver: there is no room for it yet. */
    bool is_beyond_window(uint16_t msg_seq) const {
        return static_cast<int16_t>(msg_seq - recv_seq) >= RELIABLE_BUFFER_SIZE;
    }

    /** Buffer a received reliable ordered message. Returns true if new (not duplicate) and there is memory. */
    bool buffer_received_ordered(uint16_t msg_seq, const uint8_t* data, int len,
                                 uint8_t frag_index = 0, uint8_t frag_count = 0) {
        NETUDP_ZONE("rel::buffer_recv");
        int16_t diff = static_cast<int16_t>(msg_seq - recv_seq);
        if (diff < 0) {
            return false; /* Already delivered */
        }
        if (diff >= RELIABLE_BUFFER_SIZE) {
            return false; /* Too far ahead */
        }

        int idx = msg_seq % RELIABLE_BUFFER_SIZE;
        if (recv_buffer_[idx].valid && recv_buffer_[idx].sequence == msg_seq) {
            return false; /* Duplicate */
        }
        len = (std::min)(len, static_cast<int>(NETUDP_MTU));
        MessagePlace copy = copy_message(places_, data, len);
        if (copy == nullptr) {
            return false;
        }

        ReceivedMessage& rmsg = recv_buffer_[idx];
        rmsg.sequence = msg_seq;
        rmsg.data = std::move(copy);
        rmsg.data_len = len;
        rmsg.frag_index = frag_index;
        rmsg.frag_count = frag_count;
        rmsg.valid = true;

        return true;
    }

    /** The buffered message of a sequence, for the callback of deliver_ordered. */
    const ReceivedMessage& received(uint16_t msg_seq) const { return recv_buffer_[msg_seq % RELIABLE_BUFFER_SIZE]; }

    /**
     * Deliver contiguous ordered messages starting from recv_seq.
     * Calls callback for each delivered message. Returns count delivered.
     */
    template <typename Fn>
    int deliver_ordered(Fn callback, int max_count = INT_MAX) {
        NETUDP_ZONE("rel::deliver_ordered");
        int delivered = 0;
        while (delivered < max_count) {
            int idx = recv_seq % RELIABLE_BUFFER_SIZE;
            if (!recv_buffer_[idx].valid || recv_buffer_[idx].sequence != recv_seq) {
                break;
            }
            callback(recv_buffer_[idx].data.get(), recv_buffer_[idx].data_len, recv_seq);
            recv_buffer_[idx].valid = false;
            recv_buffer_[idx].data.reset();
            recv_seq++;
            delivered++;
        }
        return delivered;
    }

    /* --- Receive: Reliable Unordered --- */

    /** Check if a sequence was already received. recv_seq is the one after the highest received;
     *  the window of the sender guarantees that what is over 64 behind it was received. */
    bool is_received_unordered(uint16_t msg_seq) const {
        int16_t back = static_cast<int16_t>(recv_seq - 1 - msg_seq);
        return back >= 0 && (back >= RELIABLE_BUFFER_SIZE || ((recv_bits_ >> back) & 1U) != 0);
    }

    /** Mark a sequence as received for unordered duplicate detection. */
    void mark_received_unordered(uint16_t msg_seq) {
        int16_t back = static_cast<int16_t>(recv_seq - 1 - msg_seq);
        if (back < 0) {
            recv_bits_ = (-back < RELIABLE_BUFFER_SIZE) ? (recv_bits_ << -back) : 0;
            recv_seq = static_cast<uint16_t>(msg_seq + 1);
            back = 0;
        }
        if (back < RELIABLE_BUFFER_SIZE) {
            recv_bits_ |= uint64_t{1} << back;
        }
    }

    /** @param places  Where the bytes of the messages go, the heap when null. It must outlive this. */
    void reset(MessageStore* places = nullptr) {
        places_ = places;
        send_seq = 0;
        recv_seq = 0;
        oldest_unacked = 0;
        recv_bits_ = 0;
        for (auto& s : sent_buffer_) { s = SentMessage{}; }
        for (auto& r : recv_buffer_) { r = ReceivedMessage{}; }
    }

private:
    MessageStore* places_ = nullptr;
    SentMessage sent_buffer_[RELIABLE_BUFFER_SIZE] = {};
    ReceivedMessage recv_buffer_[RELIABLE_BUFFER_SIZE] = {};
    uint64_t recv_bits_ = 0; /* unordered: bit N = received (recv_seq - 1 - N) */
};

} // namespace netudp

#endif /* NETUDP_RELIABLE_CHANNEL_H */
