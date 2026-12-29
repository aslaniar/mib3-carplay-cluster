/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_crypto.h -- dynamic AirPlayReceiverSessionSetup offset prober,
 *                  symbol-based PairingSessionDeriveKey (zero raw offsets),
 *                  stream decryption, avcC SPS/PPS extraction, and single-pass
 *                  AVCC -> Annex-B conversion + IDR detection.
 * ==========================================================================*/
#ifndef MIB3_SHIM_CRYPTO_H
#define MIB3_SHIM_CRYPTO_H

#include "shim_platform.h"

#define CIPHER_NONE        0
#define CIPHER_AES_COUNTER 1
#define CIPHER_CHACHA      2

#define FALLBACK_PAIR_VERIFY_OFFSET 0x478UL
#define FALLBACK_AES_KEY_OFFSET     0x268UL

/* Decode aarch64 instructions of AirPlayReceiverSessionSetup to discover the
 * session struct offsets for pairVerifySession and aesKey dynamically.
 * Returns 1 on match (writing both outputs), 0 if unrecognised. */
int shim_probe_session_offsets(const word32 *instructions,
                               unsigned long instructionCount,
                               unsigned long *pairVerifyOffsetOut,
                               unsigned long *aesKeyOffsetOut);

/* Resolve & cache the running libAirPlay.so session struct offsets once. */
void shim_crypto_resolve_session_offsets(unsigned long *pairVerifyOffsetOut,
                                         unsigned long *aesKeyOffsetOut);

/* Derive the 32-byte ChaCha20-Poly1305 output key using the exported
 * PairingSessionDeriveKey symbol (replaces raw offset 0x163d8). */
int shim_derive_chacha_key(void *pairVerifySession,
                           signedWord connectionIdentifier,
                           unsigned char keyOut[32]);

/* Derive stream key & cipher kind for a type-111 setup. Returns cipherKind. */
int shim_derive_session_stream_key(void *session,
                                   signedWord connectionIdentifier,
                                   unsigned char streamKeyOut[32]);

/* Extract Annex-B SPS/PPS from an avcC configuration record.
 * Returns NAL length-prefix size (1..4) on success, 0 on error. */
unsigned shim_extract_parameter_sets(const unsigned char *configuration,
                                     unsigned configurationLength,
                                     unsigned char *output,
                                     unsigned outputCapacity,
                                     unsigned *outputLength);

/* Single-pass AVCC -> Annex-B conversion + IDR (NAL type 5) detection.
 *
 * Detects IDR BEFORE overwriting any length prefix bytes (fixing the bug where
 * IDR detection read overwritten 00 00 00 01 start codes as length 1).
 *
 * - For lengthSize == 4: converts in-place in `data`; sets *outData = data and
 *   *outLength = length.
 * - For lengthSize == 1, 2, or 3: if expandBuf && expandCap are non-null,
 *   writes valid 4-byte Annex-B start codes into *expandBuf (growing via
 *   malloc/free as needed) and sets *outData = *expandBuf, *outLength = total.
 *   If expandBuf is null, explicitly returns -1 (never silently succeeds
 *   without writing start codes).
 *
 * Returns 0 on success, -1 on malformed/truncated/unsupported input. */
int shim_convert_avcc_to_annexb(unsigned char *data,
                                unsigned long length,
                                unsigned char lengthSize,
                                unsigned char **expandBuf,
                                unsigned long *expandCap,
                                unsigned char **outData,
                                unsigned long *outLength,
                                int *hasIdrOut);

#endif /* MIB3_SHIM_CRYPTO_H */
