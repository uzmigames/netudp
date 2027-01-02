#include <netudp/netudp.h>
#include <netudp/netudp_token.h>
#include "connection/connection.h"
#include "connection/connection_io.h"
#include "connection/connect_token.h"
#include "connection/client_state.h"
#include "socket/socket.h"
#include "crypto/packet_crypto.h"
#include "crypto/random.h"
#include "crypto/vendor/monocypher.h"
#include "core/address.h"
#include "core/log.h"
#include "wire/frame.h"
#include "profiling/profiler.h"
#include "reliability/packet_tracker.h"

#include <cstring>
#include <new>
#include <algorithm>

/* ======================================================================
 * Client struct — global scope to match forward decl in netudp_types.h
 * ====================================================================== */

struct netudp_client {
    netudp::ClientState state = netudp::ClientState::DISCONNECTED;
    int disconnect_reason = -1; /* what the server gave when it put us out */

    netudp_client_config_t config = {};
    uint64_t protocol_id = 0;

    netudp::Socket socket;

    uint8_t  connect_token[2048] = {};
    uint32_t timeout_seconds = 10;
    uint32_t num_server_addresses = 0;
    netudp_address_t server_addresses[NETUDP_MAX_SERVERS_PER_TOKEN] = {};
    int current_server_index = 0;

    uint8_t client_to_server_key[32] = {};
    uint8_t server_to_client_key[32] = {};

    /* Full connection state with all subsystems */
    netudp::Connection conn;

    int     client_index = -1;
    int     max_clients = 0;
    uint16_t server_slot_id = 0xFFFF; /* Assigned by server in connection-accepted keepalive (phase 36) */

    double  connect_start_time = 0.0;
    double  last_send_time = 0.0;
    double  current_time = 0.0;

    uint8_t recv_buf[NETUDP_MAX_PACKET_ON_WIRE] = {};
    uint8_t send_buf[NETUDP_MAX_PACKET_ON_WIRE] = {};
};

/* Internal functions */
namespace netudp {
void client_start_request(netudp_client* client);
void client_send_pending(netudp_client* client);
void client_handle_data_packet(netudp_client* client, const uint8_t* packet, int packet_len);
}

/* ======================================================================
 * Extern "C" API
 * ====================================================================== */

extern "C" {

netudp_client_t* netudp_client_create(const char* address,
    const netudp_client_config_t* config, double time) {
    if (config == nullptr) {
        return nullptr;
    }

    auto* client = new (std::nothrow) netudp_client();
    if (client == nullptr) {
        return nullptr;
    }

    client->config = *config;
    client->protocol_id = config->protocol_id;
    client->current_time = time;

    netudp_address_t bind_addr = {};
    if (address != nullptr) {
        netudp_parse_address(address, &bind_addr);
    } else {
        bind_addr.type = NETUDP_ADDRESS_IPV4;
        bind_addr.port = 0;
    }

    if (netudp::socket_create(&client->socket, &bind_addr, 4 * 1024 * 1024, 4 * 1024 * 1024) != NETUDP_OK) {
        delete client;
        return nullptr;
    }

    return client;
}

void netudp_client_connect(netudp_client_t* client, uint8_t connect_token[2048]) {
    if (client == nullptr || connect_token == nullptr) {
        return;
    }

    if (client->state == netudp::ClientState::CONNECTED) {
        netudp_client_disconnect(client);
    }
    client->disconnect_reason = -1;
    std::memcpy(client->connect_token, connect_token, 2048);

    int pos = netudp::TOKEN_AFTER_PRIVATE;

    std::memcpy(&client->timeout_seconds, connect_token + pos, 4);
    pos += 4;

    std::memcpy(&client->num_server_addresses, connect_token + pos, 4);
    pos += 4;

    if (client->num_server_addresses == 0 || client->num_server_addresses > NETUDP_MAX_SERVERS_PER_TOKEN) {
        client->state = netudp::ClientState::INVALID_TOKEN;
        return;
    }

    for (uint32_t i = 0; i < client->num_server_addresses; ++i) {
        uint8_t type = connect_token[pos++];
        client->server_addresses[i] = netudp::address_zero();
        client->server_addresses[i].type = type;

        if (type == NETUDP_ADDRESS_IPV4) {
            std::memcpy(client->server_addresses[i].data.ipv4, connect_token + pos, 4);
            pos += 4;
        } else if (type == NETUDP_ADDRESS_IPV6) {
            std::memcpy(client->server_addresses[i].data.ipv6, connect_token + pos, 16);
            pos += 16;
        }
        client->server_addresses[i].port = static_cast<uint16_t>(
            connect_token[pos] | (connect_token[pos + 1] << 8));
        pos += 2;
    }

    std::memcpy(client->client_to_server_key, connect_token + pos, 32);
    pos += 32;
    std::memcpy(client->server_to_client_key, connect_token + pos, 32);

    client->conn.init_subsystems(client->config.channels, client->config.num_channels, client->current_time);

    client->current_server_index = 0;
    client->state = netudp::ClientState::SENDING_REQUEST;
    netudp::client_start_request(client);
}

void netudp_client_update(netudp_client_t* client, double time) {
    NETUDP_ZONE("cli::update");
    if (client == nullptr) {
        return;
    }
    double dt = time - client->current_time;
    client->current_time = time;

    if (client->state == netudp::ClientState::SENDING_REQUEST) {
        if (time - client->last_send_time > 0.1) {
            /*
             * CONNECTION_REQUEST (1086 bytes):
             *   prefix(1)=0x00, or 0x10 with AES-GCM + version(13) + protocol_id(8) + expire_ts(8)
             *   + nonce(24) + encrypted_private(1024) + client_nonce(8)
             * Note: create_ts (token offset 21, 8 bytes) is NOT sent on wire.
             */
            uint8_t request[netudp::CONNECTION_REQUEST_BYTES];
            int rpos = 0;
            request[rpos++] = netudp::crypto::aesgcm_available() ? netudp::REQUEST_FLAG_AES_GCM : 0x00;
            std::memcpy(request + rpos, client->connect_token + 0, 13);  /* version */
            rpos += 13;
            std::memcpy(request + rpos, client->connect_token + 13, 8);  /* protocol_id */
            rpos += 8;
            /* Skip create_ts at token offset 21 (8 bytes) */
            std::memcpy(request + rpos, client->connect_token + 29, 8);  /* expire_ts */
            rpos += 8;
            std::memcpy(request + rpos, client->connect_token + 37, 24); /* nonce */
            rpos += 24;
            std::memcpy(request + rpos, client->connect_token + 61, netudp::TOKEN_PRIVATE_ENCRYPTED_SIZE);
            rpos += netudp::TOKEN_PRIVATE_ENCRYPTED_SIZE;
            std::memcpy(request + rpos, client->conn.client_nonce, netudp::CLIENT_NONCE_BYTES);

            netudp::socket_send_connected(&client->socket, request, sizeof(request));
            client->last_send_time = time;
        }

        if (time - client->connect_start_time > client->timeout_seconds) {
            client->current_server_index++;
            if (client->current_server_index >= static_cast<int>(client->num_server_addresses)) {
                client->state = netudp::ClientState::REQUEST_TIMED_OUT;
                return;
            }
            netudp::client_start_request(client);
        }
    }

    if (client->state == netudp::ClientState::CONNECTED) {
        /* Bandwidth refill */
        client->conn.bandwidth.refill(time);
        client->conn.budget.refill(dt, client->conn.congestion.send_rate());

        /* Send pending channel data */
        netudp::client_send_pending(client);

        /* Keepalive */
        if (time - client->conn.last_send_time > 1.0 || client->conn.ack_owed) {
            uint8_t payload[8];
            netudp::AckFields ack = client->conn.packet_tracker.build_ack_fields(time);
            netudp::write_ack_fields(ack, payload);

            int total = netudp::seal_tracked(
                client->conn, client->protocol_id, netudp::PACKET_PREFIX_KEEPALIVE,
                client->server_slot_id, payload, 8, time, client->send_buf);
            if (total > 0) {
                netudp::socket_send_connected(&client->socket, client->send_buf, total);
                client->conn.last_send_time = time;
            }
        }

        /* Timeout */
        if (time - client->conn.last_recv_time > client->timeout_seconds) {
            NLOG_WARN("[netudp] client connection timed out (idle=%.1fs)",
                            time - client->conn.last_recv_time);
            client->state = netudp::ClientState::CONNECTION_TIMED_OUT;
            return;
        }

        /* Stats + congestion */
        client->conn.stats.update_throughput(time);
        if (time >= client->conn.next_slow_tick) {
            client->conn.next_slow_tick = time + 0.1;
            client->conn.congestion.evaluate();
        }
        client->conn.cleanup_fragments(time);
    }

    /* Receive packets */
    for (int recv_iter = 0; recv_iter < 64; ++recv_iter) {
        netudp_address_t from = {};
        int received = netudp::socket_recv(&client->socket, &from,
                                            client->recv_buf, sizeof(client->recv_buf));
        if (received <= 0) {
            break;
        }

        uint8_t prefix = client->recv_buf[0];
        uint8_t packet_type = prefix & 0x0F;

        if (prefix == netudp::PACKET_PREFIX_ACCEPTED && client->state == netudp::ClientState::SENDING_REQUEST) {
            /* Connection accepted: prefix + server_salt(24), then as any packet with the payload
             * slot_id(u16) + max_clients(i32) + AckFields(8) + cipher(1) = 15 bytes */
            constexpr int salt_len = netudp::SERVER_SALT_BYTES;
            if (received <= 1 + salt_len) {
                continue;
            }
            netudp::crypto::begin_session(client->conn.key_epoch, client->client_to_server_key,
                                          client->server_to_client_key, client->conn.client_nonce,
                                          client->recv_buf + 1);
            client->recv_buf[salt_len] = prefix;
            uint8_t payload[NETUDP_MAX_PACKET_ON_WIRE];
            uint16_t sequence = 0;
            int pt_len = netudp::open_packet(client->conn.key_epoch, client->protocol_id, client->recv_buf + salt_len,
                                             received - salt_len, false, time, payload, &sequence);

            uint8_t cipher = pt_len >= 15 ? payload[14] : static_cast<uint8_t>(NETUDP_CRYPTO_AUTO);
            if (cipher == NETUDP_CRYPTO_AUTO || cipher > NETUDP_CRYPTO_NONE ||
                (cipher == NETUDP_CRYPTO_AES_GCM && !netudp::crypto::aesgcm_available())) {
                NLOG_WARN("[netudp] client: accepted answer without a cipher that works here");
            } else {
                client->conn.key_epoch.cipher = cipher;
                uint16_t sid = 0;
                std::memcpy(&sid, payload, 2);
                int32_t mc = 0;
                std::memcpy(&mc, payload + 2, 4);
                client->server_slot_id = sid;
                client->client_index = static_cast<int>(sid);
                client->max_clients = static_cast<int>(mc);
                client->conn.slot_id = sid;
                client->state = netudp::ClientState::CONNECTED;
                client->conn.last_recv_time = time;
                client->conn.active = true;
                client->conn.packet_tracker.on_packet_received(sequence, time);
                NLOG_INFO("[netudp] client connected (slot=%d, max_clients=%d)",
                                client->client_index, client->max_clients);
            }
        } else if (packet_type >= 0x04 && client->state == netudp::ClientState::CONNECTED) {
            netudp::client_handle_data_packet(client, client->recv_buf, received);
        }
    }
}

void netudp_client_disconnect(netudp_client_t* client) {
    if (client == nullptr) {
        return;
    }
    NLOG_INFO("[netudp] client disconnect requested (slot=%d)", client->client_index);
    if (client->state == netudp::ClientState::CONNECTED) {
        netudp::send_goodbye(client->conn, client->protocol_id, client->server_slot_id, NETUDP_REASON_LEFT,
                             client->current_time, [&](const uint8_t* packet, int len) {
            netudp::socket_send_connected(&client->socket, packet, len);
        });
    }
    client->state = netudp::ClientState::DISCONNECTED;
    client->client_index = -1;
    client->conn.active = false;
}

void netudp_client_destroy(netudp_client_t* client) {
    if (client == nullptr) {
        return;
    }
    netudp_client_disconnect(client);
    netudp::socket_destroy(&client->socket);
    crypto_wipe(client->client_to_server_key, 32);
    crypto_wipe(client->server_to_client_key, 32);
    client->conn.reset();
    delete client;
}

int netudp_client_state(const netudp_client_t* client) {
    if (client == nullptr) {
        return 0;
    }
    return static_cast<int>(client->state);
}

int netudp_client_disconnect_reason(const netudp_client_t* client) {
    return client != nullptr ? client->disconnect_reason : -1;
}

int netudp_client_index(const netudp_client_t* client) {
    if (client == nullptr) {
        return -1;
    }
    return client->client_index;
}

int netudp_client_send(netudp_client_t* client,
                       int channel, const void* data, int bytes, int flags) {
    NETUDP_ZONE("cli::send");
    if (client == nullptr || client->state != netudp::ClientState::CONNECTED) {
        return NETUDP_ERROR_NOT_CONNECTED;
    }
    if (channel < 0 || channel >= client->conn.num_channels) {
        return NETUDP_ERROR_INVALID_PARAM;
    }

    if (!client->conn.ch(channel).queue_send(
            static_cast<const uint8_t*>(data), bytes, flags)) {
        return NETUDP_ERROR_NO_BUFFERS;
    }
    client->conn.ch(channel).start_nagle(client->current_time);

    if ((flags & NETUDP_SEND_NO_DELAY) != 0) {
        client->conn.ch(channel).flush();
        netudp::client_send_pending(client);
    }

    return NETUDP_OK;
}

int netudp_client_receive(netudp_client_t* client,
                          netudp_message_t** messages, int max_messages) {
    if (client == nullptr || messages == nullptr ||
        client->state != netudp::ClientState::CONNECTED) {
        return 0;
    }

    int count = 0;
    while (count < max_messages && !client->conn.delivered().is_empty()) {
        netudp::DeliveredMessage dmsg;
        if (!client->conn.delivered().pop_front(&dmsg)) {
            break;
        }
        if (!dmsg.valid) {
            continue;
        }

        auto* msg = static_cast<netudp_message_t*>(std::malloc(sizeof(netudp_message_t)));
        if (msg == nullptr) {
            break;
        }
        msg->data = std::malloc(static_cast<size_t>(dmsg.size));
        if (msg->data == nullptr) {
            std::free(msg);
            break;
        }
        std::memcpy(msg->data, dmsg.data.get(), static_cast<size_t>(dmsg.size));
        msg->size = dmsg.size;
        msg->channel = dmsg.channel;
        msg->client_index = client->client_index;
        msg->flags = 0;
        msg->message_number = dmsg.sequence;
        msg->receive_time_us = 0;

        messages[count++] = msg;
    }

    netudp::deliver_ordered_messages(client->conn);
    return count;
}

void netudp_client_flush(netudp_client_t* client) {
    if (client == nullptr || client->state != netudp::ClientState::CONNECTED) {
        return;
    }
    for (int ch = 0; ch < client->conn.num_channels; ++ch) {
        client->conn.ch(ch).flush();
    }
    netudp::client_send_pending(client);
}

} /* extern "C" */

/* ======================================================================
 * Internal: Send pending data from channels
 * ====================================================================== */

namespace netudp {

/** Begin to ask the current server of the token for a connection. */
void client_start_request(netudp_client* client) {
    crypto::random_bytes(client->conn.client_nonce, CLIENT_NONCE_BYTES);
    client->connect_start_time = client->current_time;
    client->last_send_time = 0.0;
    /* Connect UDP socket to server address — caches route, saves 1-3us per send */
    socket_connect(&client->socket, &client->server_addresses[client->current_server_index]);
}

void client_send_pending(netudp_client* client) {
    NETUDP_ZONE("cli::send_pending");
    client->conn.pending_mask = 0xFF; /* the client does not keep the mask: look at every channel */
    send_pending_messages(client->conn, client->protocol_id, client->server_slot_id, client->current_time,
                          client->send_buf, [&](const uint8_t* packet, int len) {
                              socket_send_connected(&client->socket, packet, len);
                          });
}

/* ======================================================================
 * Internal: Handle data packet (same logic as server side)
 * ====================================================================== */

void client_handle_data_packet(netudp_client* client, const uint8_t* packet, int packet_len) {
    NETUDP_ZONE("cli::data_packet");
    Connection& conn = client->conn;
    uint8_t plaintext[NETUDP_MAX_PACKET_ON_WIRE];
    uint16_t sequence = 0;
    int pt_len = open_packet(conn.key_epoch, client->protocol_id, packet, packet_len,
                             false, client->current_time, plaintext, &sequence);

    if (pt_len < 0) {
        conn.stats.decrypt_failures++;
        return;
    }

    conn.last_recv_time = client->current_time;
    conn.stats.on_packet_received(packet_len);

    int reason = receive_payload(conn, sequence, plaintext, pt_len, client->current_time);
    if (reason >= 0) {
        client->disconnect_reason = reason;
        client->state = ClientState::DISCONNECTED;
        conn.active = false;
    }
}

} // namespace netudp
