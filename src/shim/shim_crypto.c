/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_crypto.c -- dynamic session offset discovery, PairingSessionDeriveKey,
 *                  avcC extraction, and single-pass AVCC->Annex-B + IDR detect.
 * ==========================================================================*/
#include "shim_crypto.h"
#include "shim_cf.h"
#include "shim_log.h"

static unsigned long decode_add_imm12(word32 insn)
{
    unsigned long imm = (unsigned long)((insn >> 10) & 0xfffu);
    if ((insn >> 22) & 1u) imm <<= 12;
    return imm;
}

static int is_add_x0_from_reg(word32 insn, unsigned reg)
{
    return (insn & 0xff8003ffu) == (0x91000000u | ((reg & 0x1fu) << 5));
}

static int is_bl_insn(word32 insn)
{
    return (insn & 0xfc000000u) == 0x94000000u;
}

static int is_mov_x1_or_w1_imm16(word32 insn, unsigned wantImm)
{
    if ((insn & 0xffe0001fu) == 0xd2800001u || (insn & 0xffe0001fu) == 0x52800001u)
        return ((insn >> 5) & 0xffffu) == wantImm;
    return 0;
}

/* Scan AirPlayReceiverSessionSetup aarch64 instructions for the ChaCha vs AES
 * screen-security setup diamond:
 *
 *   ldr xT, [xS, #P]          ; session->pairVerifySession
 *   cbz xT, else_label        ; if (!pairVerifySession) goto AES branch
 *   ...
 *   add x0, xS, #P            ; &session->pairVerifySession
 *   bl  <derive_chacha>
 *   ...
 * else_label:
 *   ...
 *   mov x1, #0x10             ; AES key length = 16
 *   add x0, xS, #A            ; session->aesKey
 *   bl  <AirPlay_DeriveAESKeySHA512ForScreen@plt>
 */
int shim_probe_session_offsets(const word32 *instructions,
                               unsigned long instructionCount,
                               unsigned long *pairVerifyOffsetOut,
                               unsigned long *aesKeyOffsetOut)
{
    int sessionReg = -1;
    unsigned long idx;
    unsigned long limit;

    if (!instructions || instructionCount < 16 || !pairVerifyOffsetOut || !aesKeyOffsetOut)
        return 0;

    /* Detect which callee-saved register (x19..x28) receives `session` (x0). */
    limit = instructionCount < 32 ? instructionCount : 32;
    for (idx = 0; idx < limit; idx++) {
        word32 insn = instructions[idx];
        if ((insn & 0xffffffe0u) == 0xaa0003e0u) {          /* mov xN, x0 */
            int rd = (int)(insn & 0x1fu);
            if (rd >= 19 && rd <= 28) { sessionReg = rd; break; }
        }
        if ((insn & 0xfffffc00u) == 0x91000000u) {          /* add xN, x0, #0 */
            int rd = (int)(insn & 0x1fu);
            if (rd >= 19 && rd <= 28) { sessionReg = rd; break; }
        }
    }

    for (idx = 0; idx < instructionCount; idx++) {
        word32 insn = instructions[idx];
        unsigned rn;
        unsigned rt;
        unsigned long pairOffset;
        unsigned long k;
        long cbzIdx = -1;
        unsigned long elseIdx = 0;
        int sawAddPair = 0;
        int sawBlAfterPair = 0;
        int sawKeyLen16 = 0;
        unsigned long aesOffset = 0;
        int sawBlAfterAes = 0;

        /* 64-bit unsigned-offset LDR Xt, [Xn, #imm*8] */
        if ((insn & 0xffc00000u) != 0xf9400000u) continue;
        rn = (insn >> 5) & 0x1fu;
        if (sessionReg >= 0) {
            if ((int)rn != sessionReg) continue;
        } else {
            if (rn < 19u || rn > 28u) continue;
        }
        rt = insn & 0x1fu;
        pairOffset = (unsigned long)((insn >> 10) & 0xfffu) * 8UL;
        if (pairOffset == 0) continue;

        /* Look for cbz xT, else_label within the next 1..3 instructions. */
        for (k = idx + 1; k < idx + 4 && k < instructionCount; k++) {
            word32 ci = instructions[k];
            if ((ci & 0xff00001fu) == (0xb4000000u | rt)) {
                long imm19 = (long)((ci >> 5) & 0x7ffffu);
                if (imm19 & 0x40000L) imm19 -= 0x80000L;
                if (imm19 >= 4 && imm19 <= 128 && (unsigned long)((long)k + imm19) < instructionCount) {
                    cbzIdx = (long)k;
                    elseIdx = (unsigned long)((long)k + imm19);
                    break;
                }
            }
        }
        if (cbzIdx < 0) continue;

        /* Then-branch: add x0, xS, #pairOffset followed closely by bl. */
        for (k = (unsigned long)cbzIdx + 1; k < elseIdx; k++) {
            word32 ti = instructions[k];
            if (is_add_x0_from_reg(ti, rn) && decode_add_imm12(ti) == pairOffset) {
                unsigned long m;
                sawAddPair = 1;
                for (m = k + 1; m < k + 8 && m < elseIdx; m++) {
                    if (is_bl_insn(instructions[m])) { sawBlAfterPair = 1; break; }
                }
                if (sawBlAfterPair) break;
            }
        }
        if (!sawAddPair || !sawBlAfterPair) continue;

        /* Else-branch: mov x1, #0x10 and add x0, xS, #aesOffset followed by bl. */
        limit = elseIdx + 24;
        if (limit > instructionCount) limit = instructionCount;
        for (k = elseIdx; k < limit; k++) {
            word32 ei = instructions[k];
            if (is_mov_x1_or_w1_imm16(ei, 0x10u)) sawKeyLen16 = 1;
            if (is_add_x0_from_reg(ei, rn)) {
                unsigned long cand = decode_add_imm12(ei);
                if (cand > 0 && cand != pairOffset) aesOffset = cand;
            }
            if (aesOffset && is_bl_insn(ei)) {
                sawBlAfterAes = 1;
                break;
            }
        }
        if (sawKeyLen16 && aesOffset && sawBlAfterAes) {
            *pairVerifyOffsetOut = pairOffset;
            *aesKeyOffsetOut = aesOffset;
            return 1;
        }
    }
    return 0;
}

static volatile int offsets_probed = 0;
static unsigned long cached_pair_verify_offset = FALLBACK_PAIR_VERIFY_OFFSET;
static unsigned long cached_aes_key_offset = FALLBACK_AES_KEY_OFFSET;

void shim_crypto_resolve_session_offsets(unsigned long *pairVerifyOffsetOut,
                                         unsigned long *aesKeyOffsetOut)
{
    if (!__atomic_load_n(&offsets_probed, __ATOMIC_ACQUIRE)) {
        unsigned long pv = FALLBACK_PAIR_VERIFY_OFFSET;
        unsigned long aes = FALLBACK_AES_KEY_OFFSET;
        int probed = 0;

        if (the_real_session_setup) {
            unsigned long maxInsns = 4096UL;
            unsigned long mapEnd = shim_mapping_end_for_address(the_real_session_setup);
            if (mapEnd > (unsigned long)the_real_session_setup) {
                unsigned long avail = (mapEnd - (unsigned long)the_real_session_setup) / 4UL;
                if (avail < maxInsns) maxInsns = avail;
            }
            probed = shim_probe_session_offsets((const word32 *)the_real_session_setup,
                                                maxInsns, &pv, &aes);
        }

        cached_pair_verify_offset = pv;
        cached_aes_key_offset = aes;
        __atomic_store_n(&offsets_probed, 1, __ATOMIC_RELEASE);

        log_message("crypto", probed ? "session offsets discovered dynamically"
                                     : "session offsets unrecognised - using R8830L fallback");
        log_number("crypto", "pairVerifySession offset", (word64)pv, 1);
        log_number("crypto", "aesKey offset", (word64)aes, 1);
    }
    if (pairVerifyOffsetOut) *pairVerifyOffsetOut = cached_pair_verify_offset;
    if (aesKeyOffsetOut)     *aesKeyOffsetOut = cached_aes_key_offset;
}

int shim_derive_chacha_key(void *pairVerifySession,
                           signedWord connectionIdentifier,
                           unsigned char keyOut[32])
{
    static const char info[] = "DataStream-Output-Encryption-Key";
    char saltStorage[64];
    textBuffer salt = { saltStorage, sizeof(saltStorage) - 1, 0 };

    if (!pairVerifySession || !pairing_session_derive_key || !keyOut) return -1;

    saltStorage[0] = '\0';
    text_buffer_append_string(&salt, "DataStream-Salt");
    text_buffer_append_number(&salt, (word64)connectionIdentifier, 10, 0);
    saltStorage[salt.length] = '\0';

    return pairing_session_derive_key(pairVerifySession,
                                      saltStorage, salt.length,
                                      info, (unsigned long)(sizeof(info) - 1),
                                      32UL, keyOut);
}

int shim_derive_session_stream_key(void *session,
                                   signedWord connectionIdentifier,
                                   unsigned char streamKeyOut[32])
{
    unsigned long pairVerifyOffset = FALLBACK_PAIR_VERIFY_OFFSET;
    unsigned long aesKeyOffset = FALLBACK_AES_KEY_OFFSET;
    void *pairVerifySession;

    if (!session || !streamKeyOut) return CIPHER_NONE;
    memset(streamKeyOut, 0, 32);

    shim_crypto_resolve_session_offsets(&pairVerifyOffset, &aesKeyOffset);
    pairVerifySession = *(void **)((char *)session + pairVerifyOffset);

    if (pairVerifySession == 0) {
        if (derive_stream_key_for_screen) {
            derive_stream_key_for_screen((char *)session + aesKeyOffset, 0x10,
                                         connectionIdentifier, streamKeyOut, streamKeyOut + 16);
            return CIPHER_AES_COUNTER;
        }
        return CIPHER_NONE;
    }

    if (shim_derive_chacha_key(pairVerifySession, connectionIdentifier, streamKeyOut) == 0)
        return CIPHER_CHACHA;

    log_message("crypto", "PairingSessionDeriveKey failed");
    return CIPHER_NONE;
}

unsigned shim_extract_parameter_sets(const unsigned char *configuration,
                                     unsigned configurationLength,
                                     unsigned char *output,
                                     unsigned outputCapacity,
                                     unsigned *outputLength)
{
    unsigned cursor = 6;
    unsigned written = 0;
    unsigned groupIndex;
    unsigned setCount;
    unsigned char lengthSize;

    if (outputLength) *outputLength = 0;
    if (!configuration || !output || !outputLength || configurationLength < 7) return 0;
    if (configuration[0] != 1) return 0;

    lengthSize = (unsigned char)((configuration[4] & 3) + 1);
    setCount = configuration[5] & 31;

    for (groupIndex = 0; groupIndex < 2; groupIndex++) {
        unsigned setIndex;
        if (!setCount) return 0;
        for (setIndex = 0; setIndex < setCount; setIndex++) {
            unsigned setSize;
            if (configurationLength - cursor < 2) return 0;
            setSize = ((unsigned)configuration[cursor] << 8) | configuration[cursor + 1];
            cursor += 2;
            if (!setSize || setSize > configurationLength - cursor) return 0;
            if (outputCapacity - written < 4 || setSize > outputCapacity - written - 4) return 0;
            output[written]     = 0;
            output[written + 1] = 0;
            output[written + 2] = 0;
            output[written + 3] = 1;
            memcpy(output + written + 4, configuration + cursor, setSize);
            written += 4 + setSize;
            cursor += setSize;
        }
        if (groupIndex == 0) {
            if (cursor == configurationLength) return 0;
            setCount = configuration[cursor++];
        }
    }
    *outputLength = written;
    return lengthSize;
}

int shim_convert_avcc_to_annexb(unsigned char *data,
                                unsigned long length,
                                unsigned char lengthSize,
                                unsigned char **expandBuf,
                                unsigned long *expandCap,
                                unsigned char **outData,
                                unsigned long *outLength,
                                int *hasIdrOut)
{
    unsigned long cursor = 0;
    unsigned long neededLength = 0;
    int hasIdr = 0;

    if (hasIdrOut) *hasIdrOut = 0;
    if (outData)   *outData = 0;
    if (outLength) *outLength = 0;

    if (!data || !length || length > MIB3_HELP_MAXLEN) return -1;
    if (lengthSize < 1 || lengthSize > 4) return -1;

    if (lengthSize == 4) {
        /* Single pass in place: inspect NAL type BEFORE overwriting the 4-byte
         * AVCC length prefix with 00 00 00 01. */
        while (length - cursor >= 4) {
            unsigned long nalLength = ((unsigned long)data[cursor] << 24)
                                    | ((unsigned long)data[cursor + 1] << 16)
                                    | ((unsigned long)data[cursor + 2] << 8)
                                    | (unsigned long)data[cursor + 3];
            unsigned long prefix = cursor;

            cursor += 4;
            if (!nalLength || nalLength > length - cursor) return -1;
            if ((data[cursor] & 31) == 5) hasIdr = 1;

            data[prefix]     = 0;
            data[prefix + 1] = 0;
            data[prefix + 2] = 0;
            data[prefix + 3] = 1;
            cursor += nalLength;
        }
        if (cursor != length) return -1;

        if (hasIdrOut) *hasIdrOut = hasIdr;
        if (outData)   *outData = data;
        if (outLength) *outLength = length;
        return 0;
    }

    /* Non-4-byte length sizes (1, 2, or 3): Annex-B 4-byte start codes are
     * wider than the prefix, so an expansion buffer is mandatory. Reject
     * explicitly rather than silently succeeding without writing start codes. */
    if (!expandBuf || !expandCap) return -1;

    /* Validate all NALs, detect IDR, and compute exact Annex-B byte length. */
    while (length - cursor >= lengthSize) {
        unsigned long nalLength = 0;
        int i;
        for (i = 0; i < (int)lengthSize; i++)
            nalLength = (nalLength << 8) | data[cursor + (unsigned long)i];
        cursor += lengthSize;
        if (!nalLength || nalLength > length - cursor) return -1;
        if ((data[cursor] & 31) == 5) hasIdr = 1;
        if (neededLength > MIB3_HELP_MAXLEN - 4 || nalLength > MIB3_HELP_MAXLEN - 4 - neededLength)
            return -1;
        neededLength += 4 + nalLength;
        cursor += nalLength;
    }
    if (cursor != length || neededLength == 0) return -1;

    if (neededLength > *expandCap) {
        unsigned long newCap = *expandCap ? *expandCap : 65536UL;
        unsigned char *replacement;
        while (newCap < neededLength) newCap <<= 1;
        replacement = (unsigned char *)malloc(newCap);
        if (!replacement) return -1;
        if (*expandBuf) free(*expandBuf);
        *expandBuf = replacement;
        *expandCap = newCap;
    }

    {
        unsigned char *dst = *expandBuf;
        unsigned long outCursor = 0;
        cursor = 0;
        while (cursor < length) {
            unsigned long nalLength = 0;
            int i;
            for (i = 0; i < (int)lengthSize; i++)
                nalLength = (nalLength << 8) | data[cursor + (unsigned long)i];
            cursor += lengthSize;
            dst[outCursor]     = 0;
            dst[outCursor + 1] = 0;
            dst[outCursor + 2] = 0;
            dst[outCursor + 3] = 1;
            memcpy(dst + outCursor + 4, data + cursor, nalLength);
            outCursor += 4 + nalLength;
            cursor += nalLength;
        }
        if (hasIdrOut) *hasIdrOut = hasIdr;
        if (outData)   *outData = dst;
        if (outLength) *outLength = outCursor;
    }
    return 0;
}
