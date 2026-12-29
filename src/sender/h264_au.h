/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * h264_au.h -- Annex-B NAL inspection, SPS/PPS parameter-set folding, file-mode
 * AU splitting, and AVCC->Annex-B conversion.
 * ==========================================================================*/
#ifndef MIB3_H264_AU_H
#define MIB3_H264_AU_H

#include "unit_compat.h"

#define PARAMETER_SET_CAP_BYTES (256u * 1024u)
#define FILE_ACCESS_UNIT_LIMIT  (1u << 14)

typedef struct {
    usize_t startCode;
    int     type;
    int     firstPayloadByte;   /* -1 when the NAL is only a header byte */
} NalUnit;

typedef struct {
    int     hasVcl;
    int     hasSps;
    int     hasPps;
    int     hasIdr;
    usize_t lastSpsStart;
} AccessUnitInfo;

typedef struct {
    u8     *bytes;
    usize_t length;
    usize_t capacity;
    int     hasSps;
    int     hasPps;
} ParameterSet;

int  nal_next(const u8 *data, usize_t length, usize_t *cursor, NalUnit *unit);
void access_unit_inspect(const u8 *data, usize_t length, AccessUnitInfo *info);

/* Fold a VCL-free parameter-set record into `set`. Returns 1 if absorbed (do
 * not emit separately), 0 if the record carries VCL and must be emitted. */
int  parameter_set_absorb(ParameterSet *set, const u8 *record, usize_t length,
                          const AccessUnitInfo *info, int *changed);
void parameter_set_reset(ParameterSet *set);
void parameter_set_free(ParameterSet *set);

/* File-mode helpers */
int  is_new_access_unit(int nalType, int haveSlice);
int  split_access_units(const u8 *data, usize_t length, const u8 **units, int *lengths, int maximum);
u8  *avcc_to_annexb(const u8 *data, usize_t length, usize_t *outLength);
int  read_all_fd(int descriptor, u8 **buffer, usize_t *length);

#endif /* MIB3_H264_AU_H */
