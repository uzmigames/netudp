#ifndef NETUDP_PACKET_IO_H
#define NETUDP_PACKET_IO_H

/**
 * @file packet_io.h
 * @brief Encrypted packet header, shared by client and server.
 *
 * prefix(1) | slot_id(2, client to server only) | epoch(1) | nonce counter(4) | ciphertext
 *
 * The receiver reads key epoch and nonce from the packet, so a lost, repeated
 * or reordered packet never affects the packets after it.
 */

#include "../crypto/aead_dispatch.h"
#include "../crypto/packet_crypto.h"
#include <netudp/netudp_config.h>
#include <cstdint>
#include <cstring>

namespace netudp {

/** Set in the prefix of a connection request by a client that has AES-GCM. */
static constexpr uint8_t REQUEST_FLAG_AES_GCM    = 0x10U;
static constexpr uint8_t PACKET_PREFIX_DATA      = 0x14U;
static constexpr uint8_t PACKET_PREFIX_KEEPALIVE = 0x15U;

/** Prefix(1), version(13), protocol_id(8), expire_ts(8), nonce(24), private token(1024), client nonce(8). */
static constexpr int CONNECTION_REQUEST_BYTES = 1078 + CLIENT_NONCE_BYTES;

static constexpr int PACKET_NO_SLOT = -1;
static constexpr int PACKET_NONCE_HEADER_BYTES = 5; /* epoch + counter */

/**
 * Encrypt a payload into a complete packet, changing to new keys first when due.
 * @param slot  Slot id to embed, or PACKET_NO_SLOT (server to client)
 * @param out   Needs room for pt_len + 24 bytes
 * @return      Packet length, or -1 on error
 */
inline int seal_packet(crypto::KeyEpoch& keys, uint64_t protocol_id, uint8_t prefix, int slot,
                       const uint8_t* pt, int pt_len, double now, uint8_t* out) {
    /* Without a tag the peer cannot tell a real key change from a forged one, so there is none. */
    if (crypto::cipher_has_tag(keys.cipher) && crypto::should_rekey(keys, now)) {
        crypto::prepare_rekey(keys);
        crypto::activate_rekey(keys, now);
    }
    int pos = 0;
    out[pos++] = prefix;
    if (slot != PACKET_NO_SLOT) {
        uint16_t wire_slot = static_cast<uint16_t>(slot);
        std::memcpy(out + pos, &wire_slot, 2);
        pos += 2;
    }
    out[pos++] = static_cast<uint8_t>(keys.epoch_number);
    /* 32 bits are enough: REKEY_NONCE_THRESHOLD restarts the counter at 2^30. */
    uint32_t counter = static_cast<uint32_t>(keys.tx_nonce_counter);
    std::memcpy(out + pos, &counter, 4);
    pos += 4;
    int ct_len = crypto::packet_encrypt(&keys, protocol_id, prefix, pt, pt_len, out + pos);
    return ct_len < 0 ? -1 : pos + ct_len;
}

/**
 * Decrypt a packet made by seal_packet, following the peer to its next key epoch.
 * @param pt       Needs room for len bytes
 * @param sequence Gets the packet sequence (low 16 bits of the nonce counter), may be null
 * @return    Payload length, or -1 when forged, repeated or too old
 */
inline int open_packet(crypto::KeyEpoch& keys, uint64_t protocol_id, const uint8_t* packet, int len,
                       bool has_slot, double now, uint8_t* pt, uint16_t* sequence = nullptr) {
    int pos = has_slot ? 3 : 1;
    if (len <= pos + PACKET_NONCE_HEADER_BYTES) {
        return -1;
    }
    uint8_t epoch = packet[pos++];
    uint32_t counter = 0;
    std::memcpy(&counter, packet + pos, 4);
    pos += 4;
    if (sequence != nullptr) {
        *sequence = static_cast<uint16_t>(counter);
    }
    const uint8_t* ct = packet + pos;
    int ct_len = len - pos;

    uint8_t ahead = static_cast<uint8_t>(epoch - static_cast<uint8_t>(keys.epoch_number));
    if (ahead == 0) {
        return crypto::packet_decrypt(&keys, protocol_id, packet[0], counter, ct, ct_len, pt);
    }
    if (ahead == 0xFFU) {
        return crypto::packet_decrypt_grace(&keys, protocol_id, packet[0], counter, ct, ct_len, pt);
    }
    if (ahead != 1 || !crypto::cipher_has_tag(keys.cipher)) {
        return -1;
    }
    /* The new keys are adopted only if the packet proves that the peer has them. */
    crypto::KeyEpoch next = keys;
    crypto::on_receive_rekey(next, now);
    int pt_len = crypto::packet_decrypt(&next, protocol_id, packet[0], counter, ct, ct_len, pt);
    if (pt_len >= 0) {
        keys = next;
    }
    return pt_len;
}

/**
 * Read the 2-byte length of a message frame and advance pos past it.
 * @return  Message length, or -1 when it passes the end of the payload or NETUDP_MTU
 */
inline int read_message_len(const uint8_t* pt, int pt_len, int& pos) {
    uint16_t msg_len = 0;
    std::memcpy(&msg_len, pt + pos, 2);
    pos += 2;
    return (msg_len > NETUDP_MTU || pos + msg_len > pt_len) ? -1 : msg_len;
}

} // namespace netudp

#endif /* NETUDP_PACKET_IO_H */
