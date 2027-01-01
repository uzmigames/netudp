#ifndef NETUDP_CHANNEL_H
#define NETUDP_CHANNEL_H

/**
 * @file channel.h
 * @brief Channel types, config, message queue, Nagle timer, priority scheduling.
 *
 * 4 channel types: unreliable, unreliable_sequenced, reliable_ordered, reliable_unordered.
 * Each channel has independent send/recv sequencing, Nagle timer, priority+weight.
 */

#include <netudp/netudp_types.h>
#include "../core/ring_buffer.h"
#include "../core/log.h"
#include "../profiling/profiler.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace netudp {

/** Bytes of a message: in place up to NETUDP_MTU, on the heap above it. */
struct MessageBytes {
    uint8_t data[NETUDP_MTU];
    int     size = 0;
    std::shared_ptr<uint8_t> large;

    const uint8_t* bytes() const { return large ? large.get() : data; }

    /** Copy the bytes of a message. False when there is no memory. */
    bool store(const uint8_t* source, int len) {
        uint8_t* target = data;
        large.reset();
        if (len > NETUDP_MTU) {
            target = new (std::nothrow) uint8_t[static_cast<size_t>(len)];
            if (target == nullptr) {
                return false;
            }
            large.reset(target, std::default_delete<uint8_t[]>());
        }
        std::memcpy(target, source, static_cast<size_t>(len));
        size = len;
        return true;
    }
};

inline bool is_reliable_channel(uint8_t type) {
    return type == NETUDP_CHANNEL_RELIABLE_ORDERED || type == NETUDP_CHANNEL_RELIABLE_UNORDERED;
}

/** Largest message of a channel. 0 in the config: NETUDP_MTU. */
inline int channel_message_limit(const netudp_channel_config_t& config) {
    return (std::min)((std::max)(config.max_message_size, static_cast<int>(NETUDP_MTU)),
                      static_cast<int>(NETUDP_MAX_MESSAGE_SIZE));
}

struct QueuedMessage : MessageBytes {
    int      next_fragment = 0; /* Fragments already sent, when it does not fit one packet */
    uint16_t sequence = 0;
    uint16_t entity_id = 0;  /* State overwrite key (phase 41). 0 = no overwrite. */
    int      flags = 0;
    bool     valid = false;
};

struct ChannelStats {
    uint32_t messages_sent = 0;
    uint32_t messages_received = 0;
    uint32_t messages_dropped = 0;
    uint32_t bytes_sent = 0;
    uint32_t bytes_received = 0;
};

class alignas(64) Channel {
public:
    void init(int index, const netudp_channel_config_t& config) {
        index_ = index;
        config_ = config;
        send_seq_ = 0;
        recv_seq_ = 0;
        last_delivered_seq_ = 0;
        delivered_any_ = false;
        nagle_accumulate_time_ = 0.0;
        nagle_threshold_sec_ = static_cast<double>(config.nagle_ms) / 1000.0;
        stats_ = {};
        send_queue_.clear();
    }

    /** Queue a message for sending. Returns true if queued successfully. */
    bool queue_send(const uint8_t* data, int size, int flags) {
        return queue_send_impl(data, size, flags, 0);
    }

    /** Queue a state update with entity_id. If a pending update for the same
     *  entity_id exists, overwrites it in-place (latest-wins). Phase 41.
     *  Only valid on unreliable channels. */
    bool queue_send_state(const uint8_t* data, int size, int flags, uint16_t eid) {
        return queue_send_impl(data, size, flags | NETUDP_SEND_STATE, eid);
    }

private:
    bool queue_send_impl(const uint8_t* data, int size, int flags, uint16_t eid) {
        NETUDP_ZONE("chan::queue_send");
        if (size <= 0 || size > channel_message_limit(config_)) {
            NLOG_WARN("[netudp] chan::queue_send: message size %d out of range (max=%d)", size,
                      channel_message_limit(config_));
            return false;
        }

        /* State overwrite: scan queue for existing entry with same entity_id */
        if ((flags & NETUDP_SEND_STATE) != 0 && eid != 0) {
            for (int i = send_queue_.size() - 1; i >= 0; --i) {
                QueuedMessage& existing = send_queue_[i];
                if (existing.entity_id == eid && (existing.flags & NETUDP_SEND_STATE) != 0 &&
                    existing.next_fragment == 0) {
                    /* Overwrite in-place — latest wins */
                    if (!existing.store(data, size)) {
                        return false;
                    }
                    existing.flags = flags;
                    /* Keep original sequence — position in queue unchanged */
                    if ((flags & NETUDP_SEND_NO_NAGLE) != 0 || (flags & NETUDP_SEND_NO_DELAY) != 0) {
                        nagle_ready_ = true;
                    }
                    return true;
                }
            }
        }

        if (send_queue_.full()) {
            NLOG_WARN("[netudp] chan::queue_send: queue full (channel=%d)", index_);
            return false;
        }

        QueuedMessage msg;
        if (!msg.store(data, size)) {
            NLOG_ERROR("[netudp] chan::queue_send: no memory for %d bytes", size);
            return false;
        }
        msg.sequence = send_seq_++;
        msg.entity_id = eid;
        msg.flags = flags;
        msg.valid = true;

        /* Check NoNagle flag */
        if ((flags & NETUDP_SEND_NO_NAGLE) != 0 || (flags & NETUDP_SEND_NO_DELAY) != 0) {
            nagle_ready_ = true;
        }

        send_queue_.push_back(msg);
        stats_.messages_sent++;
        stats_.bytes_sent += static_cast<uint32_t>(size);
        return true;
    }

public:

    /** Check if there are messages ready to send (Nagle timer expired or bypassed). */
    bool has_pending(double now) const {
        NETUDP_ZONE("chan::has_pending");
        if (send_queue_.is_empty()) {
            return false;
        }
        if (nagle_ready_) {
            return true;
        }
        if (nagle_threshold_sec_ <= 0.0) {
            return true; /* Nagle disabled */
        }
        return (now - nagle_accumulate_time_) >= nagle_threshold_sec_;
    }

    /** The next message to send. Only valid when has_pending. */
    QueuedMessage& peek_send() { return send_queue_.front(); }

    /** Dequeue the next message to send (out may be null). Returns false if no messages ready. */
    bool dequeue_send(QueuedMessage* out) {
        NETUDP_ZONE("chan::dequeue_send");
        if (send_queue_.is_empty()) {
            return false;
        }
        send_queue_.pop_front(out);
        nagle_ready_ = false;
        nagle_accumulate_time_ = 0.0;
        return true;
    }

    /** Start Nagle accumulation timer. */
    void start_nagle(double now) {
        if (nagle_accumulate_time_ == 0.0) {
            nagle_accumulate_time_ = now;
        }
    }

    /** Flush: mark all queued messages as ready regardless of Nagle. */
    void flush() {
        nagle_ready_ = true;
    }

    /* --- Receive side --- */

    /** Process a received unreliable message. Returns true if should deliver. */
    bool on_recv_unreliable(uint16_t /*sequence*/) {
        NETUDP_ZONE("chan::on_recv_unreliable");
        stats_.messages_received++;
        return true; /* Always deliver unreliable */
    }

    /** Process a received unreliable_sequenced message. Returns true if should deliver. */
    bool on_recv_unreliable_sequenced(uint16_t sequence) {
        NETUDP_ZONE("chan::on_recv_seq");
        stats_.messages_received++;
        int16_t diff = static_cast<int16_t>(sequence - last_delivered_seq_);
        if (diff <= 0 && delivered_any_) {
            return false; /* Stale, drop */
        }
        last_delivered_seq_ = sequence;
        delivered_any_ = true;
        return true;
    }

    /* Accessors */
    int index() const { return index_; }
    const netudp_channel_config_t& config() const { return config_; }
    uint8_t type() const { return config_.type; }
    uint8_t priority() const { return config_.priority; }
    uint8_t weight() const { return config_.weight; }
    uint16_t send_seq() const { return send_seq_; }
    uint16_t recv_seq() const { return recv_seq_; }
    const ChannelStats& stats() const { return stats_; }
    ChannelStats& stats_mut() { return stats_; }
    int send_queue_size() const { return send_queue_.size(); }

    void set_recv_seq(uint16_t seq) { recv_seq_ = seq; }
    void increment_recv_seq() { recv_seq_++; }

private:
    int index_ = 0;
    netudp_channel_config_t config_ = {};
    uint16_t send_seq_ = 0;
    uint16_t recv_seq_ = 0;
    uint16_t last_delivered_seq_ = 0;
    bool     delivered_any_ = false;
    double   nagle_accumulate_time_ = 0.0;
    double   nagle_threshold_sec_ = 0.0;
    bool     nagle_ready_ = false;
    ChannelStats stats_ = {};
    FixedRingBuffer<QueuedMessage, 256> send_queue_;
};

/**
 * Priority+weight channel scheduler.
 * Iterates channels in priority order (higher first), dequeues messages.
 * Within same priority, distributes by weight ratio.
 */
class ChannelScheduler {
public:
    /**
     * Get the next channel index that has pending messages, in priority order.
     * Returns -1 if no channels have pending data.
     */
    static int next_channel(Channel* channels, int num_channels, double now) {
        int best = -1;
        uint8_t best_priority = 0;

        for (int i = 0; i < num_channels; ++i) {
            if (channels[i].has_pending(now)) {
                if (best < 0 || channels[i].priority() > best_priority) {
                    best = i;
                    best_priority = channels[i].priority();
                }
            }
        }
        return best;
    }

    /** Fast path: check pending_mask first, only call has_pending if bit is set.
     *  Also updates the mask (clears bits of empty channels, not of those that wait for Nagle).
     *  Channels with a bit in blocked are skipped and stay pending. */
    static int next_channel_fast(Channel* channels, int num_channels,
                                  double now, uint8_t& pending_mask, uint8_t blocked = 0) {
        if (pending_mask == 0) { return -1; }

        int best = -1;
        uint8_t best_priority = 0;
        uint8_t new_mask = 0;

        for (int i = 0; i < num_channels && i < 8; ++i) {
            if ((pending_mask & (1U << i)) == 0) { continue; }
            if (channels[i].send_queue_size() > 0) {
                new_mask |= static_cast<uint8_t>(1U << i);
            }
            if ((blocked & (1U << i)) == 0 && channels[i].has_pending(now)) {
                if (best < 0 || channels[i].priority() > best_priority) {
                    best = i;
                    best_priority = channels[i].priority();
                }
            }
            /* else: bit was set but queue drained — new_mask doesn't set it */
        }

        pending_mask = new_mask;
        return best;
    }
};

} // namespace netudp

#endif /* NETUDP_CHANNEL_H */
