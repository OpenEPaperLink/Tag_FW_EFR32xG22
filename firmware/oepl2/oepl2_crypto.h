/******************************************************************************
 * OEPL2 cryptography for the EFR32xG22: AES-128, AES-CCM with an 8-byte MIC,
 * and the OEPL2 key derivations.
 *
 * Spec: OEPL2_Protocol spec/02-security.md ("Keys", "Pairing code and KDF",
 * "Sealed frames", "The authenticated ACK").
 *
 * Only one AES primitive is needed: encrypting one 16-byte block. Everything
 * else (CCM's CBC-MAC and counter mode, the KDFs) is built from that, the same
 * way the two reference tags do it:
 *   - ZBS243 tag:  oepl2net/tag/ccm8.c (hardware AES, CCM in C)
 *   - nRF52811 M3: tag_fw/oepl2/crypto + kdf.c (ECB peripheral, CCM in C)
 * On the EFR32xG22 the block encryption runs on the CRYPTOACC peripheral
 * (Silicon Labs' cryptoacc_library, sx_aes_ecb_encrypt()), so no AES tables
 * take up RAM or flash.
 *****************************************************************************/
#ifndef OEPL2_CRYPTO_H
#define OEPL2_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// AES-CCM parameters used everywhere in OEPL2 (spec/02 "Sealed frames"):
// M = 8 (an 8-byte MIC) and L = 2 (two length bytes), so the nonce is
// 15 - L = 13 bytes: sender MAC(8) | counter(4, little endian) | key id(1).
#define OEPL2_CCM_MIC_LEN   8
#define OEPL2_CCM_NONCE_LEN 13

/**************************************************************************//**
 * Encrypt one 16-byte block with AES-128 under key, in place.
 *****************************************************************************/
void oepl2_aes_block(const uint8_t key[16], uint8_t block[16]);

/**************************************************************************//**
 * AES-CCM encryption (RFC 3610) with M = 8, L = 2.
 *
 * aad/alen: the additional authenticated data (for an OEPL2 frame: the MAC
 *           header, the message type and the counter; spec/02).
 * data/dlen: the plaintext body.
 * out:      receives ciphertext(dlen) followed by the MIC(8); it may be the
 *           same buffer as data (the CBC-MAC runs over the plaintext first).
 *****************************************************************************/
void oepl2_ccm_encrypt(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                       const uint8_t* aad, size_t alen,
                       const uint8_t* data, size_t dlen, uint8_t* out);

/**************************************************************************//**
 * AES-CCM decryption and verification, the counterpart of the above.
 *
 * in:  ciphertext(dlen) followed by the MIC(8).
 * out: receives the plaintext(dlen); it may be the same buffer as in.
 * Returns true when the MIC matches. On a mismatch out is zeroed, so a caller
 * can never act on unauthenticated plaintext by mistake.
 *****************************************************************************/
bool oepl2_ccm_decrypt(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                       const uint8_t* aad, size_t alen,
                       const uint8_t* in, size_t dlen, uint8_t* out);

/**************************************************************************//**
 * The token of the AP's short "nothing new" ACK (spec/02 "The authenticated
 * ACK"): bytes 8..15 of CCM's S0 block, S0 = AES(key, 01 | nonce | 0000).
 * Bytes 0..7 of S0 mask the CHECKIN's MIC; the other half is what an AP that
 * holds Ka sends back to prove it heard that very check-in.
 *****************************************************************************/
void oepl2_ccm_s0_tail(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                       uint8_t out[8]);

/**************************************************************************//**
 * Key derivations (spec/02 "Keys" and "Pairing code and KDF").
 *
 * oepl2_derive_kp:   pairing key from the 15 random letters of the pairing code
 *                    and the tag's MAC (air order): K0 = letters | 00,
 *                    B = mac | "OEPL2KDF", then K = AES(K, B) xor K, 1024 times.
 * oepl2_derive_ka:   the key for one AP: Ka = AES(Kt, "OEPL2AP" 00 | apMac).
 * oepl2_derive_kmac: block MAC key for authenticated-only image data:
 *                    Kmac = AES(Ka, "OEPL2-BLOCK-MAC" 00).
 *****************************************************************************/
void oepl2_derive_kp(const char code[15], const uint8_t mac[8], uint8_t kp[16]);
void oepl2_derive_ka(const uint8_t kt[16], const uint8_t ap_mac[8], uint8_t ka[16]);
void oepl2_derive_kmac(const uint8_t ka[16], uint8_t kmac[16]);

/**************************************************************************//**
 * Test builds only (OEPL2_CRYPTO_SELFTEST defined): checks all of the above
 * against the reference vectors the nRF52811 tag tests with, prints the result
 * and how long the KDF takes. Returns true when everything matches.
 *****************************************************************************/
bool oepl2_crypto_selftest(void);

#ifdef __cplusplus
}
#endif

#endif // OEPL2_CRYPTO_H
