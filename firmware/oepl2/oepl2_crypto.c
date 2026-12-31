/******************************************************************************
 * OEPL2 cryptography for the EFR32xG22, see oepl2_crypto.h.
 *
 * Spec: OEPL2_Protocol spec/02-security.md.
 * Follows the ZBS243 tag's ccm8.c (oepl2net/tag) step by step: a CBC-MAC
 * over B0 | AAD | data, then counter mode for the data and the MIC. The only
 * difference is where the block cipher runs: here on the CRYPTOACC.
 *****************************************************************************/
#include "oepl2_crypto.h"

#include <string.h>

#include "em_device.h"
#include "sx_aes.h"
#include "sx_errors.h"

// -----------------------------------------------------------------------------
//                                   AES-128
// -----------------------------------------------------------------------------

/**************************************************************************//**
 * One AES-128 block encryption on the CRYPTOACC.
 *
 * The CRYPTOACC needs its bus clock and its AES clock enabled. Silicon Labs'
 * own driver does exactly these two writes before each use
 * (sl_psa_driver/src/cryptoacc_management.c, cryptoacc_management_acquire()).
 * They are cheap, so they are done for every block rather than tracked; the
 * clocks stop anyway when the chip sleeps (EM2).
 *
 * sx_aes_ecb_encrypt() moves data with the CRYPTOACC's own DMA, so the input
 * and the output are kept in separate local buffers (no in-place DMA), and the
 * result is copied back.
 *****************************************************************************/
void oepl2_aes_block(const uint8_t key[16], uint8_t block[16])
{
  uint8_t k[16], in[16], out[16];

  CMU->CLKEN1_SET = CMU_CLKEN1_CRYPTOACC;
  CMU->CRYPTOACCCLKCTRL_SET = CMU_CRYPTOACCCLKCTRL_PKEN | CMU_CRYPTOACCCLKCTRL_AESEN;

  memcpy(k, key, 16);
  memcpy(in, block, 16);
  block_t kb = block_t_convert(k, 16);
  block_t ib = block_t_convert(in, 16);
  block_t ob = block_t_convert(out, 16);
  if(sx_aes_ecb_encrypt(&kb, &ib, &ob) != CRYPTOLIB_SUCCESS) {
    // Can only fail for an unsupported key length, which we never use. Should it
    // ever happen, produce a block that can't match anything instead of
    // leaving the plaintext in place.
    memset(out, 0, sizeof(out));
  }
  memcpy(block, out, 16);

  // Don't leave key material on the stack
  memset(k, 0, sizeof(k));
}

// -----------------------------------------------------------------------------
//                              AES-CCM (RFC 3610)
// -----------------------------------------------------------------------------
// The flags byte of B0 and of the counter blocks, for M = 8 and L = 2:
//   B0:  Adata(0x40 when there is AAD) | ((M - 2) / 2) << 3 | (L - 1)
//   Ai:  (L - 1)
#define CCM_L 2
#define CCM_FLAGS_B0(have_aad) ((have_aad ? 0x40 : 0x00) | (((OEPL2_CCM_MIC_LEN - 2) / 2) << 3) | (CCM_L - 1))
#define CCM_FLAGS_AI           (CCM_L - 1)

// State of one CBC-MAC run: the chaining block and how many bytes of the
// current 16-byte block have been mixed in.
typedef struct {
  const uint8_t* key;
  uint8_t x[16];
  size_t fill;
} cbc_mac_t;

// Mix bytes into the CBC-MAC, encrypting each time 16 bytes are complete.
static void cbc_bytes(cbc_mac_t* m, const uint8_t* p, size_t n)
{
  while(n--) {
    m->x[m->fill++] ^= *p++;
    if(m->fill == 16) {
      oepl2_aes_block(m->key, m->x);
      m->fill = 0;
    }
  }
}

// Close a partly filled block: RFC 3610 pads the AAD and the data each with
// zeros to a multiple of 16, and XOR-ing zeros changes nothing, so only the
// encryption step is left to do.
static void cbc_pad(cbc_mac_t* m)
{
  if(m->fill) {
    oepl2_aes_block(m->key, m->x);
    m->fill = 0;
  }
}

/**************************************************************************//**
 * The CBC-MAC over B0 | len(aad) | aad | data (RFC 3610 section 2.2).
 * Leaves the unmasked tag T in m->x[0..7].
 *****************************************************************************/
static void cbc_mac(cbc_mac_t* m, const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                    const uint8_t* aad, size_t alen, const uint8_t* data, size_t dlen)
{
  // B0 = flags | nonce(13) | message length(2, big endian)
  m->x[0] = CCM_FLAGS_B0(alen != 0);
  memcpy(&m->x[1], nonce, OEPL2_CCM_NONCE_LEN);
  m->x[14] = (uint8_t)(dlen >> 8);
  m->x[15] = (uint8_t)dlen;
  oepl2_aes_block(m->key, m->x);
  m->fill = 0;

  if(alen) {
    // The AAD length goes in front of it, as 2 bytes big endian (every OEPL2
    // AAD is far below the 0xFF00 limit of this short form).
    uint8_t l[2] = {(uint8_t)(alen >> 8), (uint8_t)alen};
    cbc_bytes(m, l, 2);
    cbc_bytes(m, aad, alen);
    cbc_pad(m);
  }
  cbc_bytes(m, data, dlen);
  cbc_pad(m);
}

// Counter block Ai = flags | nonce(13) | i(2, big endian), encrypted: the key
// stream for block i (i >= 1), or S0 (i = 0) that masks the MIC.
static void ctr_block(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                      uint16_t i, uint8_t s[16])
{
  s[0] = CCM_FLAGS_AI;
  memcpy(&s[1], nonce, OEPL2_CCM_NONCE_LEN);
  s[14] = (uint8_t)(i >> 8);
  s[15] = (uint8_t)i;
  oepl2_aes_block(key, s);
}

// Counter mode over the data, starting at counter 1 (counter 0 is for the MIC)
static void ctr_crypt(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                      const uint8_t* in, size_t n, uint8_t* out)
{
  uint8_t s[16];
  uint16_t i = 1;
  while(n) {
    size_t now = n > 16 ? 16 : n;
    ctr_block(key, nonce, i++, s);
    for(size_t j = 0; j < now; j++) {
      *out++ = *in++ ^ s[j];
    }
    n -= now;
  }
}

void oepl2_ccm_encrypt(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                       const uint8_t* aad, size_t alen,
                       const uint8_t* data, size_t dlen, uint8_t* out)
{
  cbc_mac_t m = {.key = key};
  uint8_t s0[16];

  // MAC over the plaintext first: out may be the same buffer as data, and
  // the encryption below overwrites it.
  cbc_mac(&m, nonce, aad, alen, data, dlen);
  ctr_crypt(key, nonce, data, dlen, out);

  // MIC = first 8 bytes of T xor S0
  ctr_block(key, nonce, 0, s0);
  for(size_t j = 0; j < OEPL2_CCM_MIC_LEN; j++) {
    out[dlen + j] = m.x[j] ^ s0[j];
  }
}

bool oepl2_ccm_decrypt(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                       const uint8_t* aad, size_t alen,
                       const uint8_t* in, size_t dlen, uint8_t* out)
{
  cbc_mac_t m = {.key = key};
  uint8_t s0[16], mic[OEPL2_CCM_MIC_LEN], diff = 0;

  // Keep the received MIC: out may be the same buffer as in.
  memcpy(mic, &in[dlen], OEPL2_CCM_MIC_LEN);

  // Decrypt, then MAC over the recovered plaintext
  ctr_crypt(key, nonce, in, dlen, out);
  cbc_mac(&m, nonce, aad, alen, out, dlen);
  ctr_block(key, nonce, 0, s0);

  // Compare all 8 bytes, without stopping at the first difference
  for(size_t j = 0; j < OEPL2_CCM_MIC_LEN; j++) {
    diff |= mic[j] ^ m.x[j] ^ s0[j];
  }
  if(diff) {
    memset(out, 0, dlen);
    return false;
  }
  return true;
}

void oepl2_ccm_s0_tail(const uint8_t key[16], const uint8_t nonce[OEPL2_CCM_NONCE_LEN],
                       uint8_t out[8])
{
  uint8_t s0[16];
  ctr_block(key, nonce, 0, s0);
  memcpy(out, &s0[8], 8);
}

// -----------------------------------------------------------------------------
//                          Key derivations (spec/02)
// -----------------------------------------------------------------------------
// Follows the nRF52811 tag's kdf.c line by line.

void oepl2_derive_kp(const char code[15], const uint8_t mac[8], uint8_t kp[16])
{
  uint8_t b[16];
  // K0 = the 15 random letters (not the check letter) | 00
  memcpy(kp, code, 15);
  kp[15] = 0;
  // 1024 times K = AES(K, B) xor K, with B = mac | "OEPL2KDF". The rounds make
  // every guess at a code cost 1024 AES operations (about 10 bits of work).
  for(int r = 0; r < 1024; r++) {
    memcpy(b, mac, 8);
    memcpy(&b[8], "OEPL2KDF", 8);
    oepl2_aes_block(kp, b);
    for(int i = 0; i < 16; i++) {
      kp[i] ^= b[i];
    }
  }
}

void oepl2_derive_ka(const uint8_t kt[16], const uint8_t ap_mac[8], uint8_t ka[16])
{
  // "OEPL2AP" is 7 characters: with its terminating 0 it fills the first 8 bytes
  memcpy(ka, "OEPL2AP", 8);
  memcpy(&ka[8], ap_mac, 8);
  oepl2_aes_block(kt, ka);
}

void oepl2_derive_kmac(const uint8_t ka[16], uint8_t kmac[16])
{
  // "OEPL2-BLOCK-MAC" is 15 characters: with its 0 it is exactly one block
  memcpy(kmac, "OEPL2-BLOCK-MAC", 16);
  oepl2_aes_block(ka, kmac);
}
