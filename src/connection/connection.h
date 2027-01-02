#ifndef NETUDP_CONNECTION_H
#define NETUDP_CONNECTION_H

/**
 * @file connection.h
 * @brief Server-side connection state. One per connected client slot.
 *        Wires ALL subsystems: crypto, packet tracker, RTT, channels,
 *        reliability, fragmentation, bandwidth, stats.
 *
 * Design: heavy per-connection buffers (channels, reliable_state,
 * fragment_reassembler, delivered_messages) are heap-allocated only when a
 * client actually connects (init_subsystems). Idle slots stay < 6 KB each,
 * allowing 1024 slots to fit well within 100 MB.
 */

#include <netudp/netudp_types.h>
#include <netudp/netudp_config.h>
#include "../crypto/packet_crypto.h"
#include "../reliability/packet_tracker.h"
#include "../reliability/rtt.h"
#include "../reliability/reliable_channel.h"
#include "../channel/channel.h"
#include "../fragment/fragment.h"
#include "../bandwidth/bandwidth.h"
#include "../stats/stats.h"
#include "connect_token.h"

#include "../core/log.h"
#include "../profiling/profiler.h"
#include <cstdint>
#include <cstring>
#include <new>

namespace netudp {

static constexpr int MAX_CHANNELS_PER_CONNECTION = 4;

/** Delivered message waiting for app to pick up via netudp_server_receive. */
struct DeliveredMessage : MessageBytes {
    int      channel = 0;
    uint16_t sequence = 0;
    bool     valid = false;
};

/**
 * Per-connection state that idle slots do not need — heap-allocated on connect, freed on disconnect.
 * About 75 KB; the bytes of the messages are in Connection::messages.
 */
struct ConnectionData {
    Channel channels[MAX_CHANNELS_PER_CONNECTION];
    ReliableChannelState reliable_state[MAX_CHANNELS_PER_CONNECTION];
    FragmentReassembler fragment_reassemblers[MAX_CHANNELS_PER_CONNECTION];
    FixedRingBuffer<DeliveredMessage, 256> delivered_messages;
};

struct alignas(64) Connection {
    bool     active = false;
    uint32_t generation = 0;

    netudp_address_t address = {};
    uint64_t         client_id = 0;
    uint8_t          user_data[256] = {};

    /* Crypto */
    crypto::KeyEpoch key_epoch;
    uint8_t client_nonce[CLIENT_NONCE_BYTES] = {};
    uint8_t server_salt[SERVER_SALT_BYTES] = {};

    /* Packet-level ack tracking */
    PacketTracker packet_tracker;

    /* RTT estimation */
    RttEstimator rtt;

    /* Channel count (set in init_subsystems) */
    int num_channels = 0;

    /* Bytes of the messages of cdata. Here because a message that the application
     * still holds may be given back after its handler put the client out. */
    MessageStore messages;

    /* Heavy data — null for idle slots, heap-allocated for active connections */
    ConnectionData* cdata = nullptr;

    /* Bandwidth control */
    BandwidthBucket bandwidth;
    QueuedBitsBudget budget;
    CongestionControl congestion;

    /* Statistics */
    ConnectionStats stats;

    /* Timing */
    double   connect_time = 0.0;
    double   last_recv_time = 0.0;
    double   last_send_time = 0.0;
    double   last_keepalive_time = 0.0;
    double   next_slow_tick = 0.0;  /* Amortized cleanup/stats (phase 34) */
    uint32_t timeout_seconds = 10;
    uint8_t  pending_mask = 0;      /* 1 bit per channel with pending sends (phase 33) */
    bool     ack_owed = false;      /* A reliable message came after our last packet */
    bool     reliable_in_flight = false; /* Reliable messages may need to be sent again */
    uint16_t slot_id = 0xFFFF;     /* Slot index embedded in wire header (phase 36). 0xFFFF = unassigned. */

    /* Heartbeat / Integrity (phase 45) */
    double   last_ping_time = 0.0;
    double   last_pong_time = 0.0;
    double   timeout_left = 30.0;       /* Disconnect if no pong within this time */
    double   integrity_timeout = 120.0; /* Disconnect if no valid integrity response */
    double   last_integrity_time = 0.0;
    uint16_t integrity_check_index = 0; /* Current challenge index into key table */
    bool     integrity_pending = false; /* True when waiting for client response */

    /* Cached sockaddr for zero-copy sends — avoids per-send memset(128) + field copy.
     * Populated once in server_handle_connection_request, reused on every send. (phase 38) */
    alignas(8) uint8_t cached_sa[128] = {};  /* sizeof(sockaddr_storage) on all platforms */
    int cached_sa_len = 0;

    /* --- Convenience accessors (only valid when cdata != nullptr) --- */
    Channel& ch(int i)                   { return cdata->channels[i]; }
    const Channel& ch(int i) const       { return cdata->channels[i]; }
    ReliableChannelState& rs(int i)      { return cdata->reliable_state[i]; }
    FragmentReassembler& frag(int i)     { return cdata->fragment_reassemblers[i]; }

    /** Forget the unreliable messages that wait for fragments for too long. */
    void cleanup_fragments(double now) {
        for (int i = 0; cdata != nullptr && i < num_channels; ++i) {
            stats.fragments_timed_out += static_cast<uint32_t>(frag(i).cleanup_timeout(now));
        }
    }

    FixedRingBuffer<DeliveredMessage, 256>& delivered() { return cdata->delivered_messages; }

    /** Something to send now or to send again later. */
    bool has_work() const { return pending_mask != 0 || ack_owed || reliable_in_flight; }

    void reset_sending() {
        budget = QueuedBitsBudget{};
        pending_mask = 0;
        ack_owed = false;
        reliable_in_flight = false;
    }

    void init_subsystems(const netudp_channel_config_t* channel_configs, int n_channels, double time) {
        NETUDP_ZONE("conn::init");
        /* Allocate heavy data for this active connection; a client that connects again still has the old one */
        delete cdata;
        cdata = new (std::nothrow) ConnectionData();
        if (cdata == nullptr) {
            return; /* Out of memory — connection will be non-functional */
        }

        messages.ready(); /* the first places come with the join, not in a later step */

        num_channels = (n_channels > MAX_CHANNELS_PER_CONNECTION) ? MAX_CHANNELS_PER_CONNECTION : n_channels;
        for (int i = 0; i < num_channels; ++i) {
            cdata->channels[i].init(i, channel_configs[i], &messages);
            cdata->reliable_state[i].reset(&messages);
            cdata->fragment_reassemblers[i].init(channel_message_limit(channel_configs[i]),
                                                 is_reliable_channel(channel_configs[i].type));
        }
        packet_tracker.reset();
        rtt.reset();
        bandwidth.init(time);
        congestion.init();
        reset_sending();
        stats = ConnectionStats{};
        stats.last_throughput_time_ = time;
        cdata->delivered_messages.clear();
        connect_time = time;
        last_recv_time = time;
        last_send_time = time;
        last_keepalive_time = time;
    }

    void reset() {
        NETUDP_ZONE("conn::reset");
        active = false;
        generation++;
        std::memset(&address, 0, sizeof(address));
        client_id = 0;
        std::memset(user_data, 0, sizeof(user_data));
        key_epoch = crypto::KeyEpoch{};
        packet_tracker.reset();
        rtt.reset();

        /* Free heavy data if allocated */
        if (cdata != nullptr) {
            delete cdata;
            cdata = nullptr;
        }
        messages.release();

        congestion.reset();
        reset_sending();
        last_ping_time = 0.0;
        last_pong_time = 0.0;
        timeout_left = 30.0;
        integrity_timeout = 120.0;
        last_integrity_time = 0.0;
        integrity_check_index = 0;
        integrity_pending = false;
        std::memset(cached_sa, 0, sizeof(cached_sa));
        cached_sa_len = 0;
        slot_id = 0xFFFF;
        stats = ConnectionStats{};
        connect_time = 0.0;
        last_recv_time = 0.0;
        last_send_time = 0.0;
        last_keepalive_time = 0.0;
        timeout_seconds = 10;
        num_channels = 0;
    }
};

} // namespace netudp

#endif /* NETUDP_CONNECTION_H */
