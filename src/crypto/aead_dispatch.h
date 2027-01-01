#ifndef NETUDP_AEAD_DISPATCH_H
#define NETUDP_AEAD_DISPATCH_H

/**
 * @file aead_dispatch.h
 * @brief Runtime AEAD algorithm dispatch.
 *
 * Selects between XChaCha20-Poly1305 (default) and AES-256-GCM (opt-in)
 * based on runtime AES-NI detection, and the cipher chosen for each connection.
 *
 * The function pointers are set once at netudp_init() or server_create()
 * and remain constant for the lifetime of the process.
 */

#include <cstdint>

namespace netudp::crypto {

/** Function pointer type for AEAD encrypt. */
using AeadEncryptFn = int (*)(const uint8_t key[32], const uint8_t nonce[24],
                               const uint8_t* aad, int aad_len,
                               const uint8_t* pt, int pt_len,
                               uint8_t* ct);

/** Function pointer type for AEAD decrypt. */
using AeadDecryptFn = int (*)(const uint8_t key[32], const uint8_t nonce[24],
                               const uint8_t* aad, int aad_len,
                               const uint8_t* ct, int ct_len,
                               uint8_t* pt);

/** Global dispatch pointers — set at init, read-only after. */
extern AeadEncryptFn g_aead_encrypt;
extern AeadDecryptFn g_aead_decrypt;

/** Returns true if the CPU supports AES-NI instructions. */
bool cpu_has_aesni();

/**
 * Initialize AEAD dispatch based on requested crypto mode.
 * @param mode  NETUDP_CRYPTO_XCHACHA20, NETUDP_CRYPTO_AES_GCM, or
 *              NETUDP_CRYPTO_AUTO (auto-detect best algorithm).
 *              AES_GCM falls back to XChaCha20 if AES-NI is not available.
 */
void aead_dispatch_init(int mode);

/** True when AES-GCM can be used here: platform, CPU and a successful aesgcm_init(). */
bool aesgcm_available();

/**
 * Cipher of one connection, a netudp_crypto_mode_t other than AUTO.
 * @param mode      crypto_mode of the server
 * @param peer_aes  The client said that it has AES-GCM
 */
uint8_t select_cipher(uint8_t mode, bool peer_aes);

/** False for XOR and NONE, where a decrypted packet proves nothing about its sender. */
bool cipher_has_tag(uint8_t cipher);

/** Encrypt with the cipher of a connection. NETUDP_CRYPTO_AUTO = the process default above. */
AeadEncryptFn cipher_encrypt(uint8_t cipher);
AeadDecryptFn cipher_decrypt(uint8_t cipher);

/** Release cached AES-GCM algorithm handles. Called from netudp_term(). */
void aead_dispatch_term();

/* AES-256-GCM lifecycle (defined in aead_aesgcm.cpp) */
bool aesgcm_init();
void aesgcm_term();

/* AES-256-GCM encrypt/decrypt (defined in aead_aesgcm.cpp) */
int aesgcm_encrypt(const uint8_t key[32], const uint8_t nonce[24],
                    const uint8_t* aad, int aad_len,
                    const uint8_t* pt, int pt_len,
                    uint8_t* ct);

int aesgcm_decrypt(const uint8_t key[32], const uint8_t nonce[24],
                    const uint8_t* aad, int aad_len,
                    const uint8_t* ct, int ct_len,
                    uint8_t* pt);

/* XOR obfuscation (defined in aead_dispatch.cpp) — same signature as AEAD for dispatch.
 * Output size = input size (no MAC tag). */
int xor_encrypt(const uint8_t key[32], const uint8_t nonce[24],
                const uint8_t* aad, int aad_len,
                const uint8_t* pt, int pt_len,
                uint8_t* ct);

int xor_decrypt(const uint8_t key[32], const uint8_t nonce[24],
                const uint8_t* aad, int aad_len,
                const uint8_t* ct, int ct_len,
                uint8_t* pt);

} // namespace netudp::crypto

#endif /* NETUDP_AEAD_DISPATCH_H */
