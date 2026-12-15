// SPDX-License-Identifier: GPL-3.0-or-later
// HLB1 codec shared with hid-lab/flipper/fixture.h. No host commands or USB identities.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

enum { HlbMaxReports = 30000, HlbMaxPacket = 64, HlbHeader = 12 };
typedef struct {
    uint8_t id[16], length[16], count;
} HlbLayout;
static inline uint32_t hlb_crc(uint32_t crc, const uint8_t* data, size_t n) {
    while (n--) {
        crc ^= *data++;
        for (unsigned j = 0; j < 8; j++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return crc;
}
static inline uint16_t hlb16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline bool hlb_packet(const HlbLayout* l, const uint8_t* p, unsigned size) {
    if (!size || size > HlbMaxPacket)
        return false;
    for (unsigned i = 0; i < l->count; i++)
        if (l->length[i] == size && (!l->id[i] || l->id[i] == p[0]))
            return true;
    return false;
}
// Accept only one joystick/gamepad application, with bounded axes, hats and buttons.
// A synthetic vendor envelope is the sole alternative. Never expose a keyboard.
static inline bool hlb_descriptor(const uint8_t* p, unsigned n, HlbLayout* l) {
    uint16_t bits[16] = {0};
    unsigned page = 0, usage = 0, depth = 0, width = 0, count = 0, id = 0;
    bool closed = false;
    l->count = 0;
    if (n == 21 && p[0] == 6 && p[1] == 0 && p[2] == 255 && p[3] == 9 && p[4] == 1 && p[5] == 161 &&
        p[6] == 1 && p[7] == 117 && p[8] == 8 && p[9] == 149 && p[10] && p[10] <= HlbMaxPacket &&
        p[11] == 9 && p[12] == 2 && p[13] == 21 && p[14] == 0 && p[15] == 38 && p[16] == 255 &&
        p[17] == 0 && p[18] == 129 && p[19] == 2 && p[20] == 192) {
        l->id[0] = 0;
        l->length[0] = p[10];
        l->count = 1;
        return true;
    }
    if (!n || n > 255)
        return false;
    for (unsigned i = 0; i < n;) {
        unsigned tag = p[i++], len = tag & 3;
        if (len == 3)
            len = 4;
        if (len > n - i || closed)
            return false;
        uint32_t v = 0;
        for (unsigned j = 0; j < len; j++)
            v |= (uint32_t)p[i++] << (8 * j);
        if ((!len) != (tag == 0xc0))
            return false;
        switch (tag & 0xfc) {
        case 0x04:
            if (v != 1 && v != 9)
                return false;
            page = v;
            break;
        case 0x08:
        case 0x18:
        case 0x28:
            if (len == 4)
                return false;
            if (!depth) {
                if ((tag & 0xfc) != 8 || page != 1 || (v != 4 && v != 5))
                    return false;
            } else if (!((page == 9 && v > 0 && v <= 256) || (page == 1 && v >= 0x30 && v <= 0x39)))
                return false;
            usage = v;
            break;
        case 0xa0:
            if (!depth ? (v != 1 || page != 1 || (usage != 4 && usage != 5)) : (v != 0 && v != 2))
                return false;
            if (++depth > 6)
                return false;
            usage = 0;
            break;
        case 0xc0:
            if (!depth)
                return false;
            if (!--depth)
                closed = true;
            break;
        case 0x74:
            width = v;
            break;
        case 0x94:
            count = v;
            break;
        case 0x84:
            if (!v || v > 255 || len != 1)
                return false;
            id = v;
            break;
        case 0x14:
        case 0x24:
        case 0x34:
        case 0x44:
        case 0x54:
        case 0x64:
            break;
        case 0x80: {
            if (!depth || !width || width > 32 || !count || count > 256 || v > 255 ||
                (!(v & 1) && !usage))
                return false;
            if (l->count && (!id != !l->id[0]))
                return false;
            unsigned k = 0;
            while (k < l->count && l->id[k] != id)
                k++;
            if (k == 16)
                return false;
            if (k == l->count) {
                l->id[k] = id;
                l->count++;
            }
            bits[k] += width * count;
            if (bits[k] > (id ? 504 : 512))
                return false;
            l->length[k] = (bits[k] + 7) / 8 + (id != 0);
            usage = 0;
            break;
        }
        default:
            return false;
        }
    }
    return closed && l->count;
}
