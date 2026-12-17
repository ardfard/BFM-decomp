#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GteState {
    /* Data registers (0..31) */
    int16_t v[3][3];       /* V0, V1, V2 (x,y,z) */
    uint8_t rgbc[4];       /* R, G, B, CODE */
    uint16_t otz;
    int16_t ir[4];         /* IR0..IR3 */
    int16_t sxy[4][2];     /* SXY0..SXY2, SXYP */
    uint16_t sz[4];        /* SZ0..SZ3 */
    uint8_t rgb[3][4];     /* RGB0..RGB2 */
    uint32_t res1;
    int32_t mac[4];        /* MAC0..MAC3 */
    uint16_t irgb;
    int32_t lzcs;
    int32_t lzcr;

    /* Control registers (0..31) */
    int16_t rt[3][3];      /* Rotation matrix */
    int32_t tr[3];         /* Translation vector */
    int16_t llm[3][3];     /* Light matrix */
    int32_t bk[3];         /* Background color */
    int16_t lcm[3][3];     /* Light color matrix */
    int32_t fc[3];         /* Far color */
    int32_t ofx, ofy;      /* Screen offset (16.16) */
    uint16_t h;            /* Projection plane distance */
    int16_t dqa;           /* Depth cueing A */
    int32_t dqb;           /* Depth cueing B */
    int16_t zsf3, zsf4;    /* Average Z scale factors */
    uint32_t flag;         /* Error flags */
} GteState;

void     gte_reset(GteState *g);
uint32_t gte_mfc2(GteState *g, int reg);
uint32_t gte_cfc2(GteState *g, int reg);
void     gte_mtc2(GteState *g, int reg, uint32_t val);
void     gte_ctc2(GteState *g, int reg, uint32_t val);
void     gte_exec(GteState *g, uint32_t insn);

#ifdef __cplusplus
}
#endif
