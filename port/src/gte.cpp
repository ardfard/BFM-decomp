#include "gte.h"
#include <string.h>

static const uint8_t s_unr_table[257] = {
    0xFF, 0xFD, 0xFB, 0xF9, 0xF7, 0xF5, 0xF3, 0xF1, 0xEF, 0xEE, 0xEC, 0xEA, 0xE8, 0xE6, 0xE4, 0xE3,
    0xE1, 0xDF, 0xDD, 0xDC, 0xDA, 0xD8, 0xD6, 0xD5, 0xD3, 0xD1, 0xD0, 0xCE, 0xCD, 0xCB, 0xC9, 0xC8,
    0xC6, 0xC5, 0xC3, 0xC1, 0xC0, 0xBE, 0xBD, 0xBB, 0xBA, 0xB8, 0xB7, 0xB5, 0xB4, 0xB2, 0xB1, 0xB0,
    0xAE, 0xAD, 0xAB, 0xAA, 0xA9, 0xA7, 0xA6, 0xA4, 0xA3, 0xA2, 0xA0, 0x9F, 0x9E, 0x9C, 0x9B, 0x9A,
    0x99, 0x97, 0x96, 0x95, 0x94, 0x92, 0x91, 0x90, 0x8F, 0x8D, 0x8C, 0x8B, 0x8A, 0x89, 0x87, 0x86,
    0x85, 0x84, 0x83, 0x82, 0x81, 0x7F, 0x7E, 0x7D, 0x7C, 0x7B, 0x7A, 0x79, 0x78, 0x77, 0x75, 0x74,
    0x73, 0x72, 0x71, 0x70, 0x6F, 0x6E, 0x6D, 0x6C, 0x6B, 0x6A, 0x69, 0x68, 0x67, 0x66, 0x65, 0x64,
    0x63, 0x62, 0x61, 0x60, 0x5F, 0x5E, 0x5D, 0x5D, 0x5C, 0x5B, 0x5A, 0x59, 0x58, 0x57, 0x56, 0x55,
    0x54, 0x53, 0x53, 0x52, 0x51, 0x50, 0x4F, 0x4E, 0x4D, 0x4D, 0x4C, 0x4B, 0x4A, 0x49, 0x48, 0x48,
    0x47, 0x46, 0x45, 0x44, 0x43, 0x43, 0x42, 0x41, 0x40, 0x3F, 0x3F, 0x3E, 0x3D, 0x3C, 0x3C, 0x3B,
    0x3A, 0x39, 0x39, 0x38, 0x37, 0x36, 0x36, 0x35, 0x34, 0x33, 0x33, 0x32, 0x31, 0x31, 0x30, 0x2F,
    0x2E, 0x2E, 0x2D, 0x2C, 0x2C, 0x2B, 0x2A, 0x2A, 0x29, 0x28, 0x28, 0x27, 0x26, 0x26, 0x25, 0x24,
    0x24, 0x23, 0x22, 0x22, 0x21, 0x20, 0x20, 0x1F, 0x1E, 0x1E, 0x1D, 0x1D, 0x1C, 0x1B, 0x1B, 0x1A,
    0x19, 0x19, 0x18, 0x18, 0x17, 0x16, 0x16, 0x15, 0x15, 0x14, 0x14, 0x13, 0x12, 0x12, 0x11, 0x11,
    0x10, 0x0F, 0x0F, 0x0E, 0x0E, 0x0D, 0x0D, 0x0C, 0x0C, 0x0B, 0x0A, 0x0A, 0x09, 0x09, 0x08, 0x08,
    0x07, 0x07, 0x06, 0x06, 0x05, 0x05, 0x04, 0x04, 0x03, 0x03, 0x02, 0x02, 0x01, 0x01, 0x00, 0x00,
    0x00
};

void gte_reset(GteState *g) {
    memset(g, 0, sizeof(*g));
}

static inline int32_t clz_bits(uint32_t v) {
    int32_t n = 0;
    uint32_t msb = v & 0x80000000u;
    for (int i = 0; i < 32; i++) {
        if ((v & 0x80000000u) != msb) break;
        n++;
        v <<= 1;
    }
    return n;
}

static inline int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline int64_t check_mac(GteState *g, int idx, int64_t val) {
    if (idx == 0) {
        if (val > 0x7FFFFFFFLL) g->flag |= (1u << 16);
        if (val < -0x80000000LL) g->flag |= (1u << 15);
    } else {
        if (val > 0x7FFFFFFFFFFLL) g->flag |= (1u << (31 - idx));
        if (val < -0x80000000000LL) g->flag |= (1u << (28 - idx));
    }
    return val;
}

static inline int32_t set_mac(GteState *g, int idx, int64_t val, int sf) {
    check_mac(g, idx, val);
    g->mac[idx] = (int32_t)(val >> (sf ? 12 : 0));
    return g->mac[idx];
}

static inline int16_t set_ir(GteState *g, int idx, int32_t val, int lm) {
    if (idx == 0) {
        if (val < 0) { g->flag |= (1u << 12); val = 0; }
        else if (val > 0x1000) { g->flag |= (1u << 12); val = 0x1000; }
        g->ir[0] = (int16_t)val;
        return g->ir[0];
    }
    int32_t lo = lm ? 0 : -0x8000;
    if (val < lo) { g->flag |= (1u << (25 - idx)); val = lo; }
    else if (val > 0x7FFF) { g->flag |= (1u << (25 - idx)); val = 0x7FFF; }
    g->ir[idx] = (int16_t)val;
    return g->ir[idx];
}

static inline void set_mac_ir(GteState *g, int idx, int64_t val, int sf, int lm) {
    int32_t m = set_mac(g, idx, val, sf);
    set_ir(g, idx, m, lm);
}

static inline uint16_t set_sz3_otz(GteState *g, int64_t val) {
    if (val < 0) { g->flag |= (1u << 18); return 0; }
    if (val > 0xFFFF) { g->flag |= (1u << 18); return 0xFFFF; }
    return (uint16_t)val;
}

static inline uint8_t set_color(GteState *g, int idx, int32_t val) {
    if (val < 0) { g->flag |= (1u << (21 - idx)); return 0; }
    if (val > 0xFF) { g->flag |= (1u << (21 - idx)); return 0xFF; }
    return (uint8_t)val;
}

static inline int16_t set_sxy(GteState *g, int axis, int32_t val) {
    if (val < -0x400) { g->flag |= (1u << (14 - axis)); return -0x400; }
    if (val > 0x3FF) { g->flag |= (1u << (14 - axis)); return 0x3FF; }
    return (int16_t)val;
}

static inline void push_sxy(GteState *g, int16_t sx, int16_t sy) {
    g->sxy[0][0] = g->sxy[1][0]; g->sxy[0][1] = g->sxy[1][1];
    g->sxy[1][0] = g->sxy[2][0]; g->sxy[1][1] = g->sxy[2][1];
    g->sxy[2][0] = sx;           g->sxy[2][1] = sy;
    g->sxy[3][0] = sx;           g->sxy[3][1] = sy;
}

static inline void push_sz(GteState *g, uint16_t sz) {
    g->sz[0] = g->sz[1];
    g->sz[1] = g->sz[2];
    g->sz[2] = g->sz[3];
    g->sz[3] = sz;
}

static inline void push_rgb(GteState *g, uint8_t r, uint8_t gr, uint8_t b, uint8_t c) {
    memcpy(g->rgb[0], g->rgb[1], 4);
    memcpy(g->rgb[1], g->rgb[2], 4);
    g->rgb[2][0] = r; g->rgb[2][1] = gr; g->rgb[2][2] = b; g->rgb[2][3] = c;
}

static uint32_t divide_unr(GteState *g, uint16_t lhs, uint16_t rhs) {
    if (rhs * 2u <= lhs) {
        g->flag |= (1u << 17);
        return 0x1FFFFu;
    }
    int shift = 0;
    uint32_t r = rhs;
    while ((r & 0x8000u) == 0 && shift < 16) {
        r <<= 1;
        shift++;
    }
    uint32_t n = (uint32_t)lhs << shift;
    uint32_t d = (uint32_t)rhs << shift;
    uint32_t u = (uint32_t)s_unr_table[(d - 0x7FC0u) >> 7] + 0x101u;
    d = (0x2000080u - (d * u)) >> 8;
    d = (0x80u + (d * u)) >> 8;
    uint32_t res = (uint32_t)(((uint64_t)n * d + 0x8000u) >> 16);
    if (res > 0x1FFFFu) res = 0x1FFFFu;
    return res;
}

static inline void finalize_flag(GteState *g) {
    if (g->flag & 0x7F87E000u) {
        g->flag |= 0x80000000u;
    }
}

uint32_t gte_mfc2(GteState *g, int reg) {
    switch (reg & 31) {
    case 0:  return (uint16_t)g->v[0][0] | ((uint32_t)(uint16_t)g->v[0][1] << 16);
    case 1:  return (uint32_t)(int32_t)g->v[0][2];
    case 2:  return (uint16_t)g->v[1][0] | ((uint32_t)(uint16_t)g->v[1][1] << 16);
    case 3:  return (uint32_t)(int32_t)g->v[1][2];
    case 4:  return (uint16_t)g->v[2][0] | ((uint32_t)(uint16_t)g->v[2][1] << 16);
    case 5:  return (uint32_t)(int32_t)g->v[2][2];
    case 6:  return g->rgbc[0] | ((uint32_t)g->rgbc[1] << 8) | ((uint32_t)g->rgbc[2] << 16) | ((uint32_t)g->rgbc[3] << 24);
    case 7:  return g->otz;
    case 8:  return (uint32_t)(int32_t)g->ir[0];
    case 9:  return (uint32_t)(int32_t)g->ir[1];
    case 10: return (uint32_t)(int32_t)g->ir[2];
    case 11: return (uint32_t)(int32_t)g->ir[3];
    case 12: return (uint16_t)g->sxy[0][0] | ((uint32_t)(uint16_t)g->sxy[0][1] << 16);
    case 13: return (uint16_t)g->sxy[1][0] | ((uint32_t)(uint16_t)g->sxy[1][1] << 16);
    case 14: return (uint16_t)g->sxy[2][0] | ((uint32_t)(uint16_t)g->sxy[2][1] << 16);
    case 15: return (uint16_t)g->sxy[2][0] | ((uint32_t)(uint16_t)g->sxy[2][1] << 16);
    case 16: return g->sz[0];
    case 17: return g->sz[1];
    case 18: return g->sz[2];
    case 19: return g->sz[3];
    case 20: return g->rgb[0][0] | ((uint32_t)g->rgb[0][1] << 8) | ((uint32_t)g->rgb[0][2] << 16) | ((uint32_t)g->rgb[0][3] << 24);
    case 21: return g->rgb[1][0] | ((uint32_t)g->rgb[1][1] << 8) | ((uint32_t)g->rgb[1][2] << 16) | ((uint32_t)g->rgb[1][3] << 24);
    case 22: return g->rgb[2][0] | ((uint32_t)g->rgb[2][1] << 8) | ((uint32_t)g->rgb[2][2] << 16) | ((uint32_t)g->rgb[2][3] << 24);
    case 23: return g->res1;
    case 24: return (uint32_t)g->mac[0];
    case 25: return (uint32_t)g->mac[1];
    case 26: return (uint32_t)g->mac[2];
    case 27: return (uint32_t)g->mac[3];
    case 28:
    case 29: {
        uint32_t r = (uint32_t)clamp_i32(g->ir[1] >> 7, 0, 31);
        uint32_t gr = (uint32_t)clamp_i32(g->ir[2] >> 7, 0, 31);
        uint32_t b = (uint32_t)clamp_i32(g->ir[3] >> 7, 0, 31);
        return r | (gr << 5) | (b << 10);
    }
    case 30: return (uint32_t)g->lzcs;
    case 31: return (uint32_t)g->lzcr;
    }
    return 0;
}

uint32_t gte_cfc2(GteState *g, int reg) {
    switch (reg & 31) {
    case 0:  return (uint16_t)g->rt[0][0] | ((uint32_t)(uint16_t)g->rt[0][1] << 16);
    case 1:  return (uint16_t)g->rt[0][2] | ((uint32_t)(uint16_t)g->rt[1][0] << 16);
    case 2:  return (uint16_t)g->rt[1][1] | ((uint32_t)(uint16_t)g->rt[1][2] << 16);
    case 3:  return (uint16_t)g->rt[2][0] | ((uint32_t)(uint16_t)g->rt[2][1] << 16);
    case 4:  return (uint32_t)(int32_t)g->rt[2][2];
    case 5:  return (uint32_t)g->tr[0];
    case 6:  return (uint32_t)g->tr[1];
    case 7:  return (uint32_t)g->tr[2];
    case 8:  return (uint16_t)g->llm[0][0] | ((uint32_t)(uint16_t)g->llm[0][1] << 16);
    case 9:  return (uint16_t)g->llm[0][2] | ((uint32_t)(uint16_t)g->llm[1][0] << 16);
    case 10: return (uint16_t)g->llm[1][1] | ((uint32_t)(uint16_t)g->llm[1][2] << 16);
    case 11: return (uint16_t)g->llm[2][0] | ((uint32_t)(uint16_t)g->llm[2][1] << 16);
    case 12: return (uint32_t)(int32_t)g->llm[2][2];
    case 13: return (uint32_t)g->bk[0];
    case 14: return (uint32_t)g->bk[1];
    case 15: return (uint32_t)g->bk[2];
    case 16: return (uint16_t)g->lcm[0][0] | ((uint32_t)(uint16_t)g->lcm[0][1] << 16);
    case 17: return (uint16_t)g->lcm[0][2] | ((uint32_t)(uint16_t)g->lcm[1][0] << 16);
    case 18: return (uint16_t)g->lcm[1][1] | ((uint32_t)(uint16_t)g->lcm[1][2] << 16);
    case 19: return (uint16_t)g->lcm[2][0] | ((uint32_t)(uint16_t)g->lcm[2][1] << 16);
    case 20: return (uint32_t)(int32_t)g->lcm[2][2];
    case 21: return (uint32_t)g->fc[0];
    case 22: return (uint32_t)g->fc[1];
    case 23: return (uint32_t)g->fc[2];
    case 24: return (uint32_t)g->ofx;
    case 25: return (uint32_t)g->ofy;
    case 26: return (uint32_t)(int32_t)(int16_t)g->h;
    case 27: return (uint32_t)(int32_t)g->dqa;
    case 28: return (uint32_t)g->dqb;
    case 29: return (uint32_t)(int32_t)g->zsf3;
    case 30: return (uint32_t)(int32_t)g->zsf4;
    case 31: return g->flag;
    }
    return 0;
}

void gte_mtc2(GteState *g, int reg, uint32_t val) {
    switch (reg & 31) {
    case 0:  g->v[0][0] = (int16_t)val; g->v[0][1] = (int16_t)(val >> 16); break;
    case 1:  g->v[0][2] = (int16_t)val; break;
    case 2:  g->v[1][0] = (int16_t)val; g->v[1][1] = (int16_t)(val >> 16); break;
    case 3:  g->v[1][2] = (int16_t)val; break;
    case 4:  g->v[2][0] = (int16_t)val; g->v[2][1] = (int16_t)(val >> 16); break;
    case 5:  g->v[2][2] = (int16_t)val; break;
    case 6:  g->rgbc[0] = (uint8_t)val; g->rgbc[1] = (uint8_t)(val >> 8); g->rgbc[2] = (uint8_t)(val >> 16); g->rgbc[3] = (uint8_t)(val >> 24); break;
    case 7:  g->otz = (uint16_t)val; break;
    case 8:  g->ir[0] = (int16_t)val; break;
    case 9:  g->ir[1] = (int16_t)val; break;
    case 10: g->ir[2] = (int16_t)val; break;
    case 11: g->ir[3] = (int16_t)val; break;
    case 12: g->sxy[0][0] = (int16_t)val; g->sxy[0][1] = (int16_t)(val >> 16); break;
    case 13: g->sxy[1][0] = (int16_t)val; g->sxy[1][1] = (int16_t)(val >> 16); break;
    case 14: g->sxy[2][0] = (int16_t)val; g->sxy[2][1] = (int16_t)(val >> 16); break;
    case 15: push_sxy(g, (int16_t)val, (int16_t)(val >> 16)); break;
    case 16: g->sz[0] = (uint16_t)val; break;
    case 17: g->sz[1] = (uint16_t)val; break;
    case 18: g->sz[2] = (uint16_t)val; break;
    case 19: g->sz[3] = (uint16_t)val; break;
    case 20: g->rgb[0][0] = (uint8_t)val; g->rgb[0][1] = (uint8_t)(val >> 8); g->rgb[0][2] = (uint8_t)(val >> 16); g->rgb[0][3] = (uint8_t)(val >> 24); break;
    case 21: g->rgb[1][0] = (uint8_t)val; g->rgb[1][1] = (uint8_t)(val >> 8); g->rgb[1][2] = (uint8_t)(val >> 16); g->rgb[1][3] = (uint8_t)(val >> 24); break;
    case 22: g->rgb[2][0] = (uint8_t)val; g->rgb[2][1] = (uint8_t)(val >> 8); g->rgb[2][2] = (uint8_t)(val >> 16); g->rgb[2][3] = (uint8_t)(val >> 24); break;
    case 23: g->res1 = val; break;
    case 24: g->mac[0] = (int32_t)val; break;
    case 25: g->mac[1] = (int32_t)val; break;
    case 26: g->mac[2] = (int32_t)val; break;
    case 27: g->mac[3] = (int32_t)val; break;
    case 28:
        g->irgb = (uint16_t)(val & 0x7FFF);
        g->ir[1] = (int16_t)((val & 0x1F) << 7);
        g->ir[2] = (int16_t)(((val >> 5) & 0x1F) << 7);
        g->ir[3] = (int16_t)(((val >> 10) & 0x1F) << 7);
        break;
    case 29: break; /* ORGB is read-only */
    case 30:
        g->lzcs = (int32_t)val;
        g->lzcr = clz_bits(val);
        break;
    case 31: break;
    }
}

void gte_ctc2(GteState *g, int reg, uint32_t val) {
    switch (reg & 31) {
    case 0:  g->rt[0][0] = (int16_t)val; g->rt[0][1] = (int16_t)(val >> 16); break;
    case 1:  g->rt[0][2] = (int16_t)val; g->rt[1][0] = (int16_t)(val >> 16); break;
    case 2:  g->rt[1][1] = (int16_t)val; g->rt[1][2] = (int16_t)(val >> 16); break;
    case 3:  g->rt[2][0] = (int16_t)val; g->rt[2][1] = (int16_t)(val >> 16); break;
    case 4:  g->rt[2][2] = (int16_t)val; break;
    case 5:  g->tr[0] = (int32_t)val; break;
    case 6:  g->tr[1] = (int32_t)val; break;
    case 7:  g->tr[2] = (int32_t)val; break;
    case 8:  g->llm[0][0] = (int16_t)val; g->llm[0][1] = (int16_t)(val >> 16); break;
    case 9:  g->llm[0][2] = (int16_t)val; g->llm[1][0] = (int16_t)(val >> 16); break;
    case 10: g->llm[1][1] = (int16_t)val; g->llm[1][2] = (int16_t)(val >> 16); break;
    case 11: g->llm[2][0] = (int16_t)val; g->llm[2][1] = (int16_t)(val >> 16); break;
    case 12: g->llm[2][2] = (int16_t)val; break;
    case 13: g->bk[0] = (int32_t)val; break;
    case 14: g->bk[1] = (int32_t)val; break;
    case 15: g->bk[2] = (int32_t)val; break;
    case 16: g->lcm[0][0] = (int16_t)val; g->lcm[0][1] = (int16_t)(val >> 16); break;
    case 17: g->lcm[0][2] = (int16_t)val; g->lcm[1][0] = (int16_t)(val >> 16); break;
    case 18: g->lcm[1][1] = (int16_t)val; g->lcm[1][2] = (int16_t)(val >> 16); break;
    case 19: g->lcm[2][0] = (int16_t)val; g->lcm[2][1] = (int16_t)(val >> 16); break;
    case 20: g->lcm[2][2] = (int16_t)val; break;
    case 21: g->fc[0] = (int32_t)val; break;
    case 22: g->fc[1] = (int32_t)val; break;
    case 23: g->fc[2] = (int32_t)val; break;
    case 24: g->ofx = (int32_t)val; break;
    case 25: g->ofy = (int32_t)val; break;
    case 26: g->h = (uint16_t)val; break;
    case 27: g->dqa = (int16_t)val; break;
    case 28: g->dqb = (int32_t)val; break;
    case 29: g->zsf3 = (int16_t)val; break;
    case 30: g->zsf4 = (int16_t)val; break;
    case 31:
        g->flag = val & 0x7FFFF000u;
        finalize_flag(g);
        break;
    }
}

static void gte_rtp_vertex(GteState *g, int vi, int sf, int lm, int calc_dq) {
    int64_t vx = g->v[vi][0], vy = g->v[vi][1], vz = g->v[vi][2];
    int64_t mx = ((int64_t)g->tr[0] << 12) + g->rt[0][0]*vx + g->rt[0][1]*vy + g->rt[0][2]*vz;
    int64_t my = ((int64_t)g->tr[1] << 12) + g->rt[1][0]*vx + g->rt[1][1]*vy + g->rt[1][2]*vz;
    int64_t mz = ((int64_t)g->tr[2] << 12) + g->rt[2][0]*vx + g->rt[2][1]*vy + g->rt[2][2]*vz;
    set_mac_ir(g, 1, mx, sf, lm);
    set_mac_ir(g, 2, my, sf, lm);
    set_mac(g, 3, mz, sf);
    /* IR3 saturation check uses mz >> 12 even when sf==0, with standard lm */
    int32_t z12 = (int32_t)(mz >> 12);
    if (z12 < -0x8000 || z12 > 0x7FFF) g->flag |= (1u << 22);
    int32_t lo = lm ? 0 : -0x8000;
    int32_t ir3v = g->mac[3];
    if (ir3v < lo) ir3v = lo; else if (ir3v > 0x7FFF) ir3v = 0x7FFF;
    g->ir[3] = (int16_t)ir3v;

    uint16_t sz = set_sz3_otz(g, mz >> 12);
    push_sz(g, sz);
    uint32_t div = divide_unr(g, g->h, sz);
    int64_t sx = (int64_t)g->ofx + (int64_t)(int32_t)div * (int64_t)g->ir[1];
    int64_t sy = (int64_t)g->ofy + (int64_t)(int32_t)div * (int64_t)g->ir[2];
    check_mac(g, 0, sx);
    check_mac(g, 0, sy);
    push_sxy(g, set_sxy(g, 0, (int32_t)(sx >> 16)), set_sxy(g, 1, (int32_t)(sy >> 16)));
    if (calc_dq) {
        int64_t dq = (int64_t)g->dqb + (int64_t)g->dqa * (int64_t)(int32_t)div;
        set_mac(g, 0, dq, 0);
        set_ir(g, 0, (int32_t)(dq >> 12), 1);
    }
}

static void gte_dpcs_core(GteState *g, uint8_t cr, uint8_t cg, uint8_t cb, int sf, int lm) {
    int64_t r = (int64_t)cr << 16, gr = (int64_t)cg << 16, b = (int64_t)cb << 16;
    set_mac_ir(g, 1, ((int64_t)g->fc[0] << 12) - r, sf, 0);
    set_mac_ir(g, 2, ((int64_t)g->fc[1] << 12) - gr, sf, 0);
    set_mac_ir(g, 3, ((int64_t)g->fc[2] << 12) - b, sf, 0);
    set_mac_ir(g, 1, r + (int64_t)g->ir[1] * g->ir[0], sf, lm);
    set_mac_ir(g, 2, gr + (int64_t)g->ir[2] * g->ir[0], sf, lm);
    set_mac_ir(g, 3, b + (int64_t)g->ir[3] * g->ir[0], sf, lm);
    push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
             set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
}

static void gte_nc_core(GteState *g, int vi, int sf, int lm, int use_rgb, int use_dq) {
    int64_t vx = g->v[vi][0], vy = g->v[vi][1], vz = g->v[vi][2];
    set_mac_ir(g, 1, g->llm[0][0]*vx + g->llm[0][1]*vy + g->llm[0][2]*vz, sf, lm);
    set_mac_ir(g, 2, g->llm[1][0]*vx + g->llm[1][1]*vy + g->llm[1][2]*vz, sf, lm);
    set_mac_ir(g, 3, g->llm[2][0]*vx + g->llm[2][1]*vy + g->llm[2][2]*vz, sf, lm);

    int64_t i1 = g->ir[1], i2 = g->ir[2], i3 = g->ir[3];
    set_mac_ir(g, 1, ((int64_t)g->bk[0] << 12) + g->lcm[0][0]*i1 + g->lcm[0][1]*i2 + g->lcm[0][2]*i3, sf, lm);
    set_mac_ir(g, 2, ((int64_t)g->bk[1] << 12) + g->lcm[1][0]*i1 + g->lcm[1][1]*i2 + g->lcm[1][2]*i3, sf, lm);
    set_mac_ir(g, 3, ((int64_t)g->bk[2] << 12) + g->lcm[2][0]*i1 + g->lcm[2][1]*i2 + g->lcm[2][2]*i3, sf, lm);

    if (use_rgb) {
        int64_t r = ((int64_t)g->rgbc[0] * g->ir[1]) << 4;
        int64_t gr = ((int64_t)g->rgbc[1] * g->ir[2]) << 4;
        int64_t b = ((int64_t)g->rgbc[2] * g->ir[3]) << 4;
        if (use_dq) {
            set_mac_ir(g, 1, ((int64_t)g->fc[0] << 12) - r, sf, 0);
            set_mac_ir(g, 2, ((int64_t)g->fc[1] << 12) - gr, sf, 0);
            set_mac_ir(g, 3, ((int64_t)g->fc[2] << 12) - b, sf, 0);
            set_mac_ir(g, 1, r + (int64_t)g->ir[1] * g->ir[0], sf, lm);
            set_mac_ir(g, 2, gr + (int64_t)g->ir[2] * g->ir[0], sf, lm);
            set_mac_ir(g, 3, b + (int64_t)g->ir[3] * g->ir[0], sf, lm);
        } else {
            set_mac_ir(g, 1, r, sf, lm);
            set_mac_ir(g, 2, gr, sf, lm);
            set_mac_ir(g, 3, b, sf, lm);
        }
    }
    push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
             set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
}

void gte_exec(GteState *g, uint32_t insn) {
    int op = insn & 0x3F;
    int sf = (insn >> 19) & 1;
    int lm = (insn >> 10) & 1;
    g->flag = 0;

    switch (op) {
    case 0x01: /* RTPS */
        gte_rtp_vertex(g, 0, sf, lm, 1);
        break;
    case 0x06: { /* NCLIP */
        int64_t v = (int64_t)g->sxy[0][0] * (g->sxy[1][1] - g->sxy[2][1])
                  + (int64_t)g->sxy[1][0] * (g->sxy[2][1] - g->sxy[0][1])
                  + (int64_t)g->sxy[2][0] * (g->sxy[0][1] - g->sxy[1][1]);
        set_mac(g, 0, v, 0);
        break;
    }
    case 0x0C: { /* OP */
        int64_t d1 = g->rt[0][0], d2 = g->rt[1][1], d3 = g->rt[2][2];
        int64_t i1 = g->ir[1], i2 = g->ir[2], i3 = g->ir[3];
        set_mac_ir(g, 1, i3*d2 - i2*d3, sf, lm);
        set_mac_ir(g, 2, i1*d3 - i3*d1, sf, lm);
        set_mac_ir(g, 3, i2*d1 - i1*d2, sf, lm);
        break;
    }
    case 0x10: /* DPCS */
        gte_dpcs_core(g, g->rgbc[0], g->rgbc[1], g->rgbc[2], sf, lm);
        break;
    case 0x11: { /* INTPL */
        int64_t i1 = (int64_t)g->ir[1] << 12, i2 = (int64_t)g->ir[2] << 12, i3 = (int64_t)g->ir[3] << 12;
        set_mac_ir(g, 1, ((int64_t)g->fc[0] << 12) - i1, sf, 0);
        set_mac_ir(g, 2, ((int64_t)g->fc[1] << 12) - i2, sf, 0);
        set_mac_ir(g, 3, ((int64_t)g->fc[2] << 12) - i3, sf, 0);
        set_mac_ir(g, 1, i1 + (int64_t)g->ir[1] * g->ir[0], sf, lm);
        set_mac_ir(g, 2, i2 + (int64_t)g->ir[2] * g->ir[0], sf, lm);
        set_mac_ir(g, 3, i3 + (int64_t)g->ir[3] * g->ir[0], sf, lm);
        push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
                 set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
        break;
    }
    case 0x12: { /* MVMVA */
        int mx = (insn >> 17) & 3;
        int vx = (insn >> 15) & 3;
        int tx = (insn >> 13) & 3;
        int16_t m[3][3];
        if (mx == 0) memcpy(m, g->rt, sizeof(m));
        else if (mx == 1) memcpy(m, g->llm, sizeof(m));
        else if (mx == 2) memcpy(m, g->lcm, sizeof(m));
        else {
            m[0][0] = -(g->rgbc[0] << 4); m[0][1] = g->rgbc[0] << 4; m[0][2] = g->ir[0];
            m[1][0] = g->rt[0][2];        m[1][1] = g->rt[0][2];     m[1][2] = g->rt[0][2];
            m[2][0] = g->rt[1][1];        m[2][1] = g->rt[1][1];     m[2][2] = g->rt[1][1];
        }
        int64_t v0, v1, v2;
        if (vx < 3) { v0 = g->v[vx][0]; v1 = g->v[vx][1]; v2 = g->v[vx][2]; }
        else        { v0 = g->ir[1];    v1 = g->ir[2];    v2 = g->ir[3]; }
        int64_t t0 = 0, t1 = 0, t2 = 0;
        if (tx == 0) { t0 = g->tr[0]; t1 = g->tr[1]; t2 = g->tr[2]; }
        else if (tx == 1) { t0 = g->bk[0]; t1 = g->bk[1]; t2 = g->bk[2]; }
        else if (tx == 2) { t0 = g->fc[0]; t1 = g->fc[1]; t2 = g->fc[2]; }
        set_mac_ir(g, 1, (t0 << 12) + m[0][0]*v0 + m[0][1]*v1 + m[0][2]*v2, sf, lm);
        set_mac_ir(g, 2, (t1 << 12) + m[1][0]*v0 + m[1][1]*v1 + m[1][2]*v2, sf, lm);
        set_mac_ir(g, 3, (t2 << 12) + m[2][0]*v0 + m[2][1]*v1 + m[2][2]*v2, sf, lm);
        break;
    }
    case 0x13: /* NCDS */
        gte_nc_core(g, 0, sf, lm, 1, 1);
        break;
    case 0x14: { /* CDP */
        int64_t i1 = g->ir[1], i2 = g->ir[2], i3 = g->ir[3];
        set_mac_ir(g, 1, ((int64_t)g->bk[0] << 12) + g->lcm[0][0]*i1 + g->lcm[0][1]*i2 + g->lcm[0][2]*i3, sf, lm);
        set_mac_ir(g, 2, ((int64_t)g->bk[1] << 12) + g->lcm[1][0]*i1 + g->lcm[1][1]*i2 + g->lcm[1][2]*i3, sf, lm);
        set_mac_ir(g, 3, ((int64_t)g->bk[2] << 12) + g->lcm[2][0]*i1 + g->lcm[2][1]*i2 + g->lcm[2][2]*i3, sf, lm);
        int64_t r = ((int64_t)g->rgbc[0] * g->ir[1]) << 4;
        int64_t gr = ((int64_t)g->rgbc[1] * g->ir[2]) << 4;
        int64_t b = ((int64_t)g->rgbc[2] * g->ir[3]) << 4;
        set_mac_ir(g, 1, ((int64_t)g->fc[0] << 12) - r, sf, 0);
        set_mac_ir(g, 2, ((int64_t)g->fc[1] << 12) - gr, sf, 0);
        set_mac_ir(g, 3, ((int64_t)g->fc[2] << 12) - b, sf, 0);
        set_mac_ir(g, 1, r + (int64_t)g->ir[1] * g->ir[0], sf, lm);
        set_mac_ir(g, 2, gr + (int64_t)g->ir[2] * g->ir[0], sf, lm);
        set_mac_ir(g, 3, b + (int64_t)g->ir[3] * g->ir[0], sf, lm);
        push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
                 set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
        break;
    }
    case 0x16: /* NCDT */
        gte_nc_core(g, 0, sf, lm, 1, 1);
        gte_nc_core(g, 1, sf, lm, 1, 1);
        gte_nc_core(g, 2, sf, lm, 1, 1);
        break;
    case 0x1B: /* NCCS */
        gte_nc_core(g, 0, sf, lm, 1, 0);
        break;
    case 0x1C: { /* CC */
        int64_t i1 = g->ir[1], i2 = g->ir[2], i3 = g->ir[3];
        set_mac_ir(g, 1, ((int64_t)g->bk[0] << 12) + g->lcm[0][0]*i1 + g->lcm[0][1]*i2 + g->lcm[0][2]*i3, sf, lm);
        set_mac_ir(g, 2, ((int64_t)g->bk[1] << 12) + g->lcm[1][0]*i1 + g->lcm[1][1]*i2 + g->lcm[1][2]*i3, sf, lm);
        set_mac_ir(g, 3, ((int64_t)g->bk[2] << 12) + g->lcm[2][0]*i1 + g->lcm[2][1]*i2 + g->lcm[2][2]*i3, sf, lm);
        set_mac_ir(g, 1, ((int64_t)g->rgbc[0] * g->ir[1]) << 4, sf, lm);
        set_mac_ir(g, 2, ((int64_t)g->rgbc[1] * g->ir[2]) << 4, sf, lm);
        set_mac_ir(g, 3, ((int64_t)g->rgbc[2] * g->ir[3]) << 4, sf, lm);
        push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
                 set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
        break;
    }
    case 0x1E: /* NCS */
        gte_nc_core(g, 0, sf, lm, 0, 0);
        break;
    case 0x20: /* NCT */
        gte_nc_core(g, 0, sf, lm, 0, 0);
        gte_nc_core(g, 1, sf, lm, 0, 0);
        gte_nc_core(g, 2, sf, lm, 0, 0);
        break;
    case 0x28: /* SQR */
        set_mac_ir(g, 1, (int64_t)g->ir[1] * g->ir[1], sf, lm);
        set_mac_ir(g, 2, (int64_t)g->ir[2] * g->ir[2], sf, lm);
        set_mac_ir(g, 3, (int64_t)g->ir[3] * g->ir[3], sf, lm);
        break;
    case 0x29: { /* DCPL */
        int64_t r = ((int64_t)g->rgbc[0] * g->ir[1]) << 4;
        int64_t gr = ((int64_t)g->rgbc[1] * g->ir[2]) << 4;
        int64_t b = ((int64_t)g->rgbc[2] * g->ir[3]) << 4;
        set_mac_ir(g, 1, ((int64_t)g->fc[0] << 12) - r, sf, 0);
        set_mac_ir(g, 2, ((int64_t)g->fc[1] << 12) - gr, sf, 0);
        set_mac_ir(g, 3, ((int64_t)g->fc[2] << 12) - b, sf, 0);
        set_mac_ir(g, 1, r + (int64_t)g->ir[1] * g->ir[0], sf, lm);
        set_mac_ir(g, 2, gr + (int64_t)g->ir[2] * g->ir[0], sf, lm);
        set_mac_ir(g, 3, b + (int64_t)g->ir[3] * g->ir[0], sf, lm);
        push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
                 set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
        break;
    }
    case 0x2A: /* DPCT */
        gte_dpcs_core(g, g->rgb[0][0], g->rgb[0][1], g->rgb[0][2], sf, lm);
        gte_dpcs_core(g, g->rgb[0][0], g->rgb[0][1], g->rgb[0][2], sf, lm);
        gte_dpcs_core(g, g->rgb[0][0], g->rgb[0][1], g->rgb[0][2], sf, lm);
        break;
    case 0x2D: { /* AVSZ3 */
        int64_t v = (int64_t)g->zsf3 * ((int64_t)g->sz[1] + g->sz[2] + g->sz[3]);
        set_mac(g, 0, v, 0);
        g->otz = set_sz3_otz(g, v >> 12);
        break;
    }
    case 0x2E: { /* AVSZ4 */
        int64_t v = (int64_t)g->zsf4 * ((int64_t)g->sz[0] + g->sz[1] + g->sz[2] + g->sz[3]);
        set_mac(g, 0, v, 0);
        g->otz = set_sz3_otz(g, v >> 12);
        break;
    }
    case 0x30: /* RTPT */
        gte_rtp_vertex(g, 0, sf, lm, 0);
        gte_rtp_vertex(g, 1, sf, lm, 0);
        gte_rtp_vertex(g, 2, sf, lm, 1);
        break;
    case 0x3D: /* GPF */
        set_mac_ir(g, 1, (int64_t)g->ir[1] * g->ir[0], sf, lm);
        set_mac_ir(g, 2, (int64_t)g->ir[2] * g->ir[0], sf, lm);
        set_mac_ir(g, 3, (int64_t)g->ir[3] * g->ir[0], sf, lm);
        push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
                 set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
        break;
    case 0x3E: /* GPL */
        set_mac_ir(g, 1, ((int64_t)g->mac[1] << (sf ? 12 : 0)) + (int64_t)g->ir[1] * g->ir[0], sf, lm);
        set_mac_ir(g, 2, ((int64_t)g->mac[2] << (sf ? 12 : 0)) + (int64_t)g->ir[2] * g->ir[0], sf, lm);
        set_mac_ir(g, 3, ((int64_t)g->mac[3] << (sf ? 12 : 0)) + (int64_t)g->ir[3] * g->ir[0], sf, lm);
        push_rgb(g, set_color(g, 0, g->mac[1] >> 4), set_color(g, 1, g->mac[2] >> 4),
                 set_color(g, 2, g->mac[3] >> 4), g->rgbc[3]);
        break;
    case 0x3F: /* NCCT */
        gte_nc_core(g, 0, sf, lm, 1, 0);
        gte_nc_core(g, 1, sf, lm, 1, 0);
        gte_nc_core(g, 2, sf, lm, 1, 0);
        break;
    }
    finalize_flag(g);
}
