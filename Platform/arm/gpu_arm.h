/* gpu_arm.h -- the console's renderer. The game describes a picture (gpu_arm.c, on the game's thread): vertices in screen pixels, z = 1/w, the
 * triangles that use them and what each is drawn with; gpu_draw_arm.c draws it with OpenGL ES 2 (on a thread of its own) and shows it. */
#ifndef GPU_ARM_H
#define GPU_ARM_H
#include <stdint.h>

typedef struct GpuVtx {
    float x, y, z, w;                   /* clip space */
    float u, v;
    uint32_t col, ofs;                  /* ARGB: the colour, and what is added to it after the texture */
} GpuVtx;                               /* 32 bytes, sent as they are */

/* what triangles are drawn with */
typedef struct GpuMat {
    uint8_t list;                       /* 0 opaque, 1 punch-through (alpha tested), 2 translucent */
    uint8_t loose;                      /* the order it is drawn in doesn't matter: nearer wins, depth written, nothing blended */
    uint8_t src, dst;                   /* the PVR's blend codes */
    uint8_t cmp, write;                 /* the PVR's depth compare codes */
    uint8_t cull;                       /* 0 none, 2 / 3: away with the triangles turned that way (the PVR's codes) */
    uint8_t alpha;                      /* the vertices' / texels' alpha counts */
    uint8_t textured, env, ignore, offset;
    uint8_t filter, wu, wv;             /* 1 linear; 0 repeat, 1 mirror, 2 clamp */
    uint8_t rtt;                        /* the texture is the picture drawn into a texture */
    int32_t tex, tex2;                  /* texture numbers (tex2: cross-faded with tex, by lf) */
    float us, vs;                       /* texture coordinates times this */
    float lf, du, dv;                   /* tex2's share, and how far its coordinates are from tex's */
    uint32_t colAnd, ofsOr;             /* of every vertex drawn with it in this picture (not compared) */
} GpuMat;
#define GPU_MAT_KEY offsetof(GpuMat, colAnd)

typedef struct GpuRun { uint32_t first, count; uint16_t mat, seg; float z; } GpuRun;    /* triangles of the opaque lists, in the order they came */
typedef struct GpuTri { float key; uint16_t mat, i[3]; } GpuTri;                         /* a translucent one */
typedef struct GpuUpload { int32_t tex; uint16_t w, h; uint32_t fmt, type; void *data; uint8_t levels, keep; } GpuUpload;
/* no data: away with it. levels: a finer picture (tex_hd.h), with so many smaller copies in the data, itself among them; fmt GPU_ETC1: that. keep: the data
 * stays where it is */
#define GPU_ETC1 0x8D64

#define GPU_MAX_VERTS 48000
#define GPU_MAX_IDX   (3 * 48000)
#define GPU_MAX_TRIS  24000
#define GPU_MAX_RUNS  8192
#define GPU_MAX_MATS  4096
#define GPU_MAX_TEX   16384

typedef struct GpuFrame {
    GpuVtx *v;
    uint16_t *idx;
    GpuRun *run;
    GpuTri *tri;
    GpuMat *mat;
    GpuUpload *up;
    uint32_t nv, ni, nrun, ntri, nmat, nup, upMax;
    float bg[3], clearz, ptref;
    int toTexture, rttW, rttH;          /* drawn into the texture the game asked for, not shown */
    float crop[4];                      /* left, top, right, bottom: how much of the 640x480 picture is only the game's black border */
    uint32_t ticks;                     /* how many of the game's steps it stands for */
} GpuFrame;

/* ---- the game's side of it (gpu_arm.c) */
typedef struct GpuAux { float sx, sy, z; uint32_t seg; } GpuAux;        /* a vertex as it was given: pixels, 1/w, the piece of the depth map */
extern struct GpuBuild {
    GpuFrame *f;
    GpuAux *aux;
    GpuMat *m;                          /* what is drawn with now; NULL: nothing is */
    uint16_t mi;
    float kx, ky, oy;                   /* pixels to clip space */
    uint32_t dropped;
} gGpu;

extern int gGpuGhost;                   /* what is drawn in the translucent list now is see-through itself: its depth isn't written, as on the N64
                                         * (a solid model drawn in that list, a menu's, has to hide its own far side) */
void gpu_material(const uint32_t *hdr);                                 /* a polygon header's four words */
void gpu_crossfade(const uint32_t *hdrB, float lf, float du, float dv); /* the header before it, faded into this one's texture */
void gpu_tri_cut(unsigned a, unsigned b, unsigned c);                   /* across an edge of the depth map */
void gpu_tri_out(unsigned a, unsigned b, unsigned c);

/* z = 1/w (larger is nearer), from 1e-10 for the backdrop to 1e4 for the border, onto the depth buffer: straight in z in each of four pieces */
extern const float gGpuDepthZ[5], gGpuDepthA[4], gGpuDepthB[4];         /* depth * 2 - 1 = A + B z */

/* a vertex, by its number; flat: its triangles' vertices all have this z */
static inline __attribute__((always_inline)) unsigned gpu_vertex(float x, float y, float z, float u, float v, uint32_t col, uint32_t ofs, int flat)
{
    GpuFrame *f = gGpu.f;
    unsigned n = f->nv;
    GpuVtx *o = &f->v[n];
    GpuAux *a = &gGpu.aux[n];
    GpuMat *m = gGpu.m;
    uint32_t seg;
    float w, d;

    if (__builtin_expect(n >= GPU_MAX_VERTS - 16, 0)) { gGpu.dropped++; n = GPU_MAX_VERTS - 16; o = &f->v[n]; a = &gGpu.aux[n]; }
    else f->nv = n + 1;
    if (__builtin_expect(!(z > 1e-12f), 0)) z = 1e-12f;
    if (__builtin_expect(!(x > -1e6f && x < 1e6f), 0)) x = x >= 1e6f ? 1e6f : x <= -1e6f ? -1e6f : 0.0f;
    if (__builtin_expect(!(y > -1e6f && y < 1e6f), 0)) y = y >= 1e6f ? 1e6f : y <= -1e6f ? -1e6f : 0.0f;
    seg = (z > gGpuDepthZ[1]) + (z > gGpuDepthZ[2]) + (z > gGpuDepthZ[3]);
    if (z > gGpuDepthZ[4]) z = gGpuDepthZ[4];
    a->sx = x; a->sy = y; a->z = z; a->seg = seg;
    if (flat) { w = 1.0f; d = gGpuDepthA[seg] + gGpuDepthB[seg] * z; }
    else { w = 1.0f / z; d = gGpuDepthA[seg] * w + gGpuDepthB[seg]; }
    o->x = (x * gGpu.kx - 1.0f) * w;
    o->y = (gGpu.oy - y * gGpu.ky) * w;
    o->z = d;
    o->w = w;
    o->u = u * m->us;
    o->v = v * m->vs;
    o->col = col;
    o->ofs = ofs;
    m->colAnd &= col;
    m->ofsOr |= ofs;
    return n;
}

static inline __attribute__((always_inline)) void gpu_tri(unsigned a, unsigned b, unsigned c)
{
    const GpuAux *p = &gGpu.aux[a], *q = &gGpu.aux[b], *r = &gGpu.aux[c];

    if (__builtin_expect(p->seg != q->seg || p->seg != r->seg, 0)) gpu_tri_cut(a, b, c);
    else gpu_tri_out(a, b, c);
}

/* ---- the drawing side (gpu_draw_arm.c) */
int gpu_draw_start(void);               /* the window is there and the picture's size set */
GpuFrame *gpu_frame_get(void);          /* the next one to fill in, empty; waits for it */
void gpu_frame_put(GpuFrame *f);        /* filled in: drawn and shown when its turn comes */
void gpu_frame_wait(void);              /* until it is time for the game's next step */
uint32_t gpu_frames_shown(void);
#endif
