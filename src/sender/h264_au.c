/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * h264_au.c -- Annex-B NAL inspection, SPS/PPS parameter-set folding, file-mode
 * AU splitting, and AVCC->Annex-B conversion.
 * ==========================================================================*/
#include "h264_au.h"

int nal_next(const u8 *data, usize_t length, usize_t *cursor, NalUnit *unit)
{
    usize_t index = *cursor;
    while (index + 3 <= length) {
        if (data[index] == 0 && data[index + 1] == 0 && data[index + 2] == 1) {
            usize_t start = index;
            usize_t header = index + 3;
            while (start > 0 && data[start - 1] == 0) start--;
            if (header >= length) break;
            unit->startCode = start;
            unit->type = data[header] & 0x1F;
            unit->firstPayloadByte = (header + 1 < length) ? (int)data[header + 1] : -1;
            *cursor = header;
            return 1;
        }
        index++;
    }
    *cursor = length;
    return 0;
}

void access_unit_inspect(const u8 *data, usize_t length, AccessUnitInfo *info)
{
    usize_t cursor = 0;
    NalUnit unit;

    memset(info, 0, sizeof *info);
    info->lastSpsStart = length;
    while (nal_next(data, length, &cursor, &unit)) {
        switch (unit.type) {
        case 1: info->hasVcl = 1; break;
        case 5: info->hasVcl = 1; info->hasIdr = 1; break;
        case 7: info->hasSps = 1; info->lastSpsStart = unit.startCode; break;
        case 8: info->hasPps = 1; break;
        default: break;
        }
    }
}

static int parameter_set_put(ParameterSet *set, const u8 *data, usize_t length)
{
    if (set->length + length > PARAMETER_SET_CAP_BYTES) {
        set->length = 0;
        set->hasSps = set->hasPps = 0;
    }
    if (set->length + length > set->capacity) {
        usize_t newCapacity = (set->length + length) * 2;
        u8 *bytes = (u8 *)realloc(set->bytes, newCapacity);
        if (!bytes) return -1;
        set->bytes = bytes;
        set->capacity = newCapacity;
    }
    memcpy(set->bytes + set->length, data, length);
    set->length += length;
    return 0;
}

int parameter_set_absorb(ParameterSet *set, const u8 *record, usize_t length,
                         const AccessUnitInfo *info, int *changed)
{
    if (info->hasVcl) return 0;
    if (info->hasSps && info->lastSpsStart > 0 && info->lastSpsStart < length) {
        record += info->lastSpsStart;
        length -= info->lastSpsStart;
    }
    /* Compare BEFORE clearing so identical repeated headers stay unchanged. */
    *changed = !(set->length == length && length > 0 && memcmp(set->bytes, record, length) == 0);
    if (info->hasSps || info->hasPps) {
        if (set->length && ((info->hasSps && set->hasSps) || (info->hasPps && set->hasPps))) {
            set->length = 0;
            set->hasSps = set->hasPps = 0;
        }
    }
    if (parameter_set_put(set, record, length) < 0) {
        *changed = 0;
        return 1;
    }
    if (info->hasSps) set->hasSps = 1;
    if (info->hasPps) set->hasPps = 1;
    return 1;
}

void parameter_set_reset(ParameterSet *set)
{
    set->length = 0;
    set->hasSps = 0;
    set->hasPps = 0;
}

void parameter_set_free(ParameterSet *set)
{
    free(set->bytes);
    memset(set, 0, sizeof *set);
}

int is_new_access_unit(int nalType, int haveSlice)
{
    if (nalType == 9) return 1;
    if (!haveSlice) return 0;
    if (nalType == 7 || nalType == 8 || nalType == 6) return 1;
    if (nalType == 1 || nalType == 5) return 1;
    return 0;
}

int split_access_units(const u8 *data, usize_t length, const u8 **units, int *lengths, int maximum)
{
    usize_t cursor = 0;
    usize_t unitStart = 0;
    NalUnit unit;
    int count = 0;
    int haveSlice = 0, started = 0;

    while (nal_next(data, length, &cursor, &unit)) {
        if (!started) {
            unitStart = unit.startCode;
            started = 1;
        } else if (is_new_access_unit(unit.type, haveSlice)) {
            usize_t size = unit.startCode - unitStart;
            if (size && count < maximum) {
                units[count] = data + unitStart;
                lengths[count] = (int)size;
                count++;
            }
            unitStart = unit.startCode;
            haveSlice = 0;
        }
        if ((unit.type == 1 || unit.type == 5) && unit.firstPayloadByte >= 0 &&
            (unit.firstPayloadByte & 0x80)) {
            haveSlice = 1;
        }
    }
    if (started && unitStart < length && count < maximum) {
        units[count] = data + unitStart;
        lengths[count] = (int)(length - unitStart);
        count++;
    }
    return count;
}

u8 *avcc_to_annexb(const u8 *data, usize_t length, usize_t *outLength)
{
    usize_t capacity = length + 1024, used = 0, index = 0;
    u8 *bytes = (u8 *)malloc(capacity);
    if (!bytes) return (u8 *)0;
    while (index + 4 <= length) {
        u32 nalLength = ((u32)data[index] << 24) | ((u32)data[index + 1] << 16) |
                        ((u32)data[index + 2] << 8) | data[index + 3];
        index += 4;
        if (nalLength == 0 || index + nalLength > length) break;
        if (used + 4 + nalLength > capacity) {
            u8 *grown;
            capacity = (used + 4 + nalLength) * 2;
            grown = (u8 *)realloc(bytes, capacity);
            if (!grown) { free(bytes); return (u8 *)0; }
            bytes = grown;
        }
        bytes[used++] = 0; bytes[used++] = 0; bytes[used++] = 0; bytes[used++] = 1;
        memcpy(bytes + used, data + index, nalLength);
        used += nalLength;
        index += nalLength;
    }
    *outLength = used;
    return bytes;
}

int read_all_fd(int descriptor, u8 **buffer, usize_t *length)
{
    usize_t capacity = 1u << 20, used = 0;
    u8 *bytes = (u8 *)malloc(capacity);
    if (!bytes) return -1;
    for (;;) {
        long received;
        if (used + 65536 > capacity) {
            u8 *grown;
            capacity *= 2;
            grown = (u8 *)realloc(bytes, capacity);
            if (!grown) { free(bytes); return -1; }
            bytes = grown;
        }
        received = read(descriptor, bytes + used, 65536);
        if (received < 0) { free(bytes); return -1; }
        if (received == 0) break;
        used += (usize_t)received;
    }
    *buffer = bytes;
    *length = used;
    return 0;
}
