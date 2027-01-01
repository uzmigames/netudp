#ifndef NETUDP_PACKET_CRYPTO_H
#define NETUDP_PACKET_CRYPTO_H

/**
 * @file packet_crypto.h
 * @brief Per-connection key epoch and packet-level encrypt/decrypt.
 *
 * Each connection has a KeyEpoch with separate Tx/Rx keys and a
 * monotonic 64-bit nonce counter. The nonce counter is used for
 * both AEAD nonce construction and replay protection.
 */

#include <netudp/netudp_config.h>
#include "replay.h"
#include "../profiling/profiler.h"
#include <cstdint>
#include <cstring>

namespace netudp {

/** Tells the client which cipher the connection uses, so it is always XChaCha20 itself. */
static constexpr uint8_t PACKET_PREFIX_ACCEPTED = 0x12U;

static constexpr int CLIENT_NONCE_BYTES = 8;  /* at the end of the connection request */
static constexpr int SERVER_SALT_BYTES  = 24; /* after the prefix of the accepted answer */

namespace crypto {

/* -----------------------------------------------------------------------
 * Rekey thresholds and constants (spec 04, REQ-04.7)
 * --------------------------------------------------------------------- */

static constexpr uint64_t REKEY_NONCE_THRESHOLD  = 1ULL << 30; /* 2^30 packets */
static constexpr uint64_t REKEY_BYTES_THRESHOLD  = 1ULL << 30; /* 1 GB         */
static constexpr double   REKEY_EPOCH_SECONDS    = 3600.0;     /* 1 hour       */
static constexpr int      REKEY_GRACE_PACKETS    = 256;
static constexpr uint8_t  PACKET_PREFIX_DATA_REKEY = 0x0CU;    /* 0x04 | 0x08 */

struct KeyEpoch {
    uint8_t  tx_key[32] = {};
    uint8_t  rx_key[32] = {};
    uint8_t  old_rx_key[32] = {};        /* saved rx_key during grace window  */
    uint8_t  cipher = 0;                 /* netudp_crypto_mode_t, 0 = process default */
    uint64_t tx_nonce_counter = 0;
    uint64_t bytes_transmitted = 0;
    double   epoch_start_time = 0.0;
    uint32_t epoch_number = 0;
    int      grace_packets_remaining = 0; /* countdown: accept old-key packets */
    bool     rekey_pending = false;       /* set flag on next outgoing packet   */
    ReplayProtection replay;
    ReplayProtection old_replay;          /* window of old_rx_key during grace  */
};

/**
 * Start the counters of a connection with keys of its own. A token may be used again, by the same client
 * or at another server, so its keys never encrypt a packet: a nonce would come back with the same key.
 */
void begin_session(KeyEpoch& keys, const uint8_t token_tx_key[32], const uint8_t token_rx_key[32],
                   const uint8_t client_nonce[CLIENT_NONCE_BYTES], const uint8_t server_salt[SERVER_SALT_BYTES]);

/** Build a 24-byte nonce from a 64-bit counter (little-endian, zero-padded).
 *  Monocypher uses XChaCha20-Poly1305 with 24-byte nonces. */
inline void build_nonce(uint64_t counter, uint8_t nonce[24]) {
    NETUDP_ZONE("crypto::build_nonce");
    std::memset(nonce, 0, 24);
    std::memcpy(nonce, &counter, 8);
}

/** Build the 22-byte AAD: version_info(13) + protocol_id(8) + prefix_byte(1). */
inline int build_aad(uint64_t protocol_id, uint8_t prefix_byte, uint8_t aad[22]) {
    NETUDP_ZONE("crypto::build_aad");
    std::memcpy(aad, NETUDP_VERSION_INFO, NETUDP_VERSION_INFO_BYTES);
    std::memcpy(aad + NETUDP_VERSION_INFO_BYTES, &protocol_id, 8);
    aad[NETUDP_VERSION_INFO_BYTES + 8] = prefix_byte;
    return 22;
}

/* -----------------------------------------------------------------------
 * Rekey functions (spec 04, REQ-04.7)
 * --------------------------------------------------------------------- */

/** Returns true when rekey thresholds are exceeded. */
bool should_rekey(const KeyEpoch& epoch, double current_time);

/**
 * Prepare rekey: save old_rx_key for the grace window and set rekey_pending.
 * Call this when should_rekey() returns true, then activate_rekey().
 */
void prepare_rekey(KeyEpoch& epoch);

/**
 * Activate rekey: switch to new keys, reset nonce + replay, start grace window.
 * The epoch number in every packet tells the peer (see connection/packet_io.h).
 */
void activate_rekey(KeyEpoch& epoch, double current_time);

/**
 * Receiver-side rekey: derive new keys using the same formula.
 * Call when a packet of the next epoch arrives; keep the result only if that
 * packet decrypts.  Saves old_rx_key for the grace window.
 */
void on_receive_rekey(KeyEpoch& epoch, double current_time);

/**
 * Try to decrypt with old_rx_key (grace window fallback).
 * Returns plaintext length, or -1 on failure.
 * Rejects repeated packets. Decrements grace_packets_remaining on success.
 */
int packet_decrypt_grace(KeyEpoch* epoch, uint64_t protocol_id, uint8_t prefix_byte,
                         uint64_t nonce_counter, const uint8_t* ct, int ct_len,
                         uint8_t* pt);

/**
 * Encrypt a packet payload.
 * @param epoch       Key epoch (tx_key + nonce counter)
 * @param protocol_id Protocol ID for AAD
 * @param prefix_byte Packet prefix byte for AAD
 * @param pt          Plaintext payload
 * @param pt_len      Plaintext length
 * @param ct          Output ciphertext (must have capacity pt_len + 16)
 * @return            Ciphertext length (pt_len + 16), or -1 on error
 */
int packet_encrypt(KeyEpoch* epoch, uint64_t protocol_id, uint8_t prefix_byte,
                   const uint8_t* pt, int pt_len, uint8_t* ct);

/**
 * Decrypt a packet payload with replay protection.
 * @param epoch        Key epoch (rx_key + replay)
 * @param protocol_id  Protocol ID for AAD
 * @param prefix_byte  Packet prefix byte for AAD
 * @param nonce_counter The nonce counter from the packet (read from its header)
 * @param ct           Ciphertext (includes 16-byte tag)
 * @param ct_len       Ciphertext length
 * @param pt           Output plaintext (must have capacity ct_len - 16)
 * @return             Plaintext length, or -1 on auth/replay failure
 */
int packet_decrypt(KeyEpoch* epoch, uint64_t protocol_id, uint8_t prefix_byte,
                   uint64_t nonce_counter, const uint8_t* ct, int ct_len, uint8_t* pt);

} // namespace crypto
} // namespace netudp

#endif /* NETUDP_PACKET_CRYPTO_H */
