/* pvr_arm.c -- KallistiOS's PowerVR API on the console's Mali-400 (OpenGL ES 2).
 *
 * The Dreamcast port draws everything through KOS's PVR API: it compiles polygon headers with pvr_poly_compile, submits
 * headers and vertices with pvr_prim -- screen x/y, z = 1/w, u/v, base and offset colour -- into the opaque,
 * punch-through and translucent lists, and keeps its textures and palettes in PVR memory. This file is that API, so
 * src/dc draws unchanged. It is the Xbox backend's (Platform/xbox/pvr_xbox.c, Direct3D 8) with the GPU half replaced.
 *
 * Texture memory. An 8 MB host buffer, aligned to 8 MB so KOS's header encoding of an address -- (addr & (8 MB - 1)) >> 3
 * -- names its offset. pvr_txr_load / pvr_txr_load_ex write it exactly as KOS writes VRAM, and bump a write generation
 * for every 4 KB page they touch. A GL texture is made from that memory the first time a header names it, and made again
 * when any page under it has been written since: untwiddled (16-bit, 4/8-bit paletted, VQ) into linear texels. A
 * paletted texture is expanded through the palette AS IT IS WHEN THE HEADER IS SUBMITTED (the port rewrites banks during
 * its draw walk, and every batch is drawn later, at the end of the scene), into a 16-bit texture in the palette's own
 * format; the cache keys on the palette's contents, so a bank rewritten to what it held reuses the texture.
 *
 * Depth. The port's z is 1/w, banded by draw kind (src/dc/lbcommon.h): from 1e-10 (the stage wallpaper) up to 1e4 (the
 * viewport border quads), compared GREATER / GEQUAL, larger = nearer. The Mali has a fixed-point depth buffer, which
 * cannot hold that range linearly, so each vertex's z goes through a monotonic PIECEWISE-LINEAR map (depth_of): one
 * linear piece for the backdrop bands, one for the 3D scene (z = 1/w, so the depth a triangle interpolates is exact),
 * one for the sprite layers and one for the border quads. A triangle's three vertices lie in one piece, so
 * the rasteriser's depth is still the PVR's inside it. gl_Position carries 1/z as w (scaled per triangle to keep it
 * near 1), which is what perspective-corrects the texture.
 *
 * Lists. Opaque, then punch-through (alpha-tested at the PT reference the port writes, 0x80), then translucent, as the PVR
 * renders a tile; translucent triangles sorted far to near by their nearest vertex, ties in submission order.
 *
 * The secondary accumulation buffer (mode2 bits 24, 25: the boss stage's fog cross-fade) is not modelled: its polygons
 * are dropped (its opaque first pass drew a square across the screen).
 *
 * The picture is the game's 640x480, drawn into an off-screen target and stretched over the whole display (ssbx.ini:
 * renderwidth/renderheight, depth16, rgb565, direct). */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <sys/mman.h>
#include <GLES2/gl2.h>

#include <kos/dbglog.h>
#include <dc/pvr.h>
#include <dc/video.h>
#include <dc/sq.h>

#include "pvr_texdecode.h"
#include "arm_glue.h"
#include "arm_window.h"

void xbox_maple_rumble_pump(void);
void xbox_maple_poll(void);

/* ======================================================== configuration */

/* The game's screen: the PVR's 640x480, which every vertex the game submits is in. */
#define SCR_W 640
#define SCR_H 480

#define VRAM_SIZE   (8u * 1024u * 1024u)
#define VRAM_PAGE   4096u
#define VRAM_PAGES  (VRAM_SIZE / VRAM_PAGE)

#define MAX_VERTS   (64 * 1024)     /* triangle-list vertices per list: the DC's TA buffer holds 48K */
#define MAX_STATES  16384
#define MAX_BATCHES 32768
#define TEX_SLOTS   4096            /* texture cache (open addressing) */
#define TEX_BYTES_MAX (72u * 1024u * 1024u)
#define FREE_DELAY  3               /* frames before a released GL object goes */

typedef struct XbVert
{
    float cx, cy, cz, cw;           /* clip space */
    float u, v;
    uint8_t col[4];                 /* the PVR's packed ARGB, little endian: B G R A */
    uint8_t spec[4];
} XbVert;                           /* 32 bytes */

/* Everything a batch needs, captured when its header is submitted. Kept POD and memset before filling, so two states
 * compare with memcmp. */
typedef struct XbState
{
    uint8_t list;
    uint8_t blend_src, blend_dst;
    uint8_t depth_cmp, depth_write;
    uint8_t cull;
    uint8_t use_alpha;
    uint8_t textured;
    uint8_t env;
    uint8_t ignore_tex_alpha;
    uint8_t filter;
    uint8_t addr_u, addr_v;
    uint8_t offset;
    uint8_t gouraud;
    uint8_t skip;                   /* drawn nowhere (the secondary buffer) */
    uint8_t rtt;                    /* the texture is the render-to-texture picture */
    uint8_t pad[3];
    float uscale, vscale;           /* the header's texel size over the picture's, for the RTT texture */
    int32_t tex;                    /* index into sTex, or -1 */
} XbState;

typedef struct XbBatch
{
    uint32_t state;
    uint32_t first;                 /* first vertex */
    uint32_t count;                 /* vertices, a multiple of 3 */
} XbBatch;

typedef struct XbTri               /* a translucent triangle awaiting the sort */
{
    float key;                      /* its nearest vertex's z */
    uint32_t order;
    uint32_t state;
    uint32_t first;                 /* its three vertices, in sTrVerts */
} XbTri;

/* ============================================================ globals */

static int sInited;
static int sGlOk;                   /* 0 with `headless` in ssbx.ini: no window, every scene is dropped (qemu runs) */
static uint32_t sFrame;

/* the display: its size; the game's picture is drawn at sPicW x sPicH and stretched to it */
static int sDispW = SCR_W, sDispH = SCR_H;
static int sPicW = SCR_W, sPicH = SCR_H;
static int sDirect;                 /* the picture is drawn into the window itself */
static int sDepth16, sRgb565;
static float sXfScale = 1.0f;       /* game pixels -> picture pixels */
static int sTargetW, sTargetH;      /* the target being drawn: the picture's or the RTT's */
static float sYSign = 1.0f;         /* -1 for a texture target: row 0 of the texture is the picture's top */

/* texture memory */
static uint8_t *sVram;              /* 8 MB, 8 MB-aligned */
static uint32_t sPageGen[VRAM_PAGES];
static uint32_t sGenCounter = 1;
static pthread_mutex_t sVramLock = PTHREAD_MUTEX_INITIALIZER;

/* the PVR's registers and palette RAM that the backend models */
static uint32_t sPal[1024];
static uint32_t sPalBankGen[64];    /* per 16-entry bank */
static int sPalFmt = PVR_PAL_ARGB1555;
static uint32_t sPtAlphaRef = 0xFF; /* KOS's reset value; dcpvr.h writes 0x80 */
static uint32_t sTxrStride;         /* PVR_TEXTURE_MODULO, in pixels */
static float sBg[3];
static float sZClip = 0.0001f;      /* KOS's default */

/* the scene being collected */
static XbVert *sVerts;              /* opaque and punch-through triangles */
static uint32_t sVertCount;
static XbVert *sTrVerts;            /* translucent ones */
static uint32_t sTrVertCount;
static XbState *sStates;
static uint32_t sStateCount;
static XbBatch *sBatches[3];        /* OP, PT and (unused) TR batches */
static uint32_t sBatchCount[3];
static XbTri *sTris;
static uint32_t sTriCount;
static int sCurList = -1;
static uint32_t sCurState = 0xFFFFFFFF;
static int sHaveHeader;
static pvr_vertex_t sStrip[2];      /* the two vertices before the next */
static int sStripLen;
static int sSceneOpen;
static uint32_t sDropped;
static uint32_t sPtRefApplied;

/* render to texture */
static void *sRttAddr;              /* the texture-RAM address the picture is "at" */
static GLuint sRttTex, sRttFbo, sRttDepth;
static int sRttW, sRttH;
static int sSceneToTexture;

/* ====================================================== deferred release
 * The GPU may still be reading a texture for a frame or two after its last draw is queued; released ones wait. */

typedef struct Deferred
{
    GLuint tex;
    uint32_t frame;
} Deferred;
static Deferred *sDeferred;
static uint32_t sDeferredCount, sDeferredMax;

static void defer_release_tex(GLuint t)
{
    if (t == 0)
        return;
    if (sDeferredCount == sDeferredMax)
    {
        uint32_t n = sDeferredMax ? sDeferredMax * 2 : 1024;
        Deferred *d = (Deferred *)realloc(sDeferred, n * sizeof(*d));

        if (d == NULL)
            return;             /* leaked rather than freed under the GPU */
        sDeferred = d;
        sDeferredMax = n;
    }
    sDeferred[sDeferredCount].tex = t;
    sDeferred[sDeferredCount].frame = sFrame;
    sDeferredCount++;
}

static void run_deferred(void)
{
    uint32_t i, kept = 0;

    for (i = 0; i < sDeferredCount; i++)
    {
        if (sFrame - sDeferred[i].frame >= FREE_DELAY)
            glDeleteTextures(1, &sDeferred[i].tex);
        else
            sDeferred[kept++] = sDeferred[i];
    }
    sDeferredCount = kept;
}

/* ===================================================== texture memory */

/* A first-fit allocator over the 8 MB, 32-byte aligned as KOS's is. Its
 * bookkeeping lives outside the memory it manages: the game may write any
 * byte of what it is given. */
typedef struct VBlock
{
    uint32_t off, size;
    int used;
} VBlock;
static VBlock *sBlocks;
static uint32_t sBlockCount, sBlockMax;

static void vram_init_alloc(void)
{
    sBlockMax = 1024;
    sBlocks = (VBlock *)malloc(sBlockMax * sizeof(VBlock));
    sBlocks[0].off = 0;
    sBlocks[0].size = VRAM_SIZE;
    sBlocks[0].used = 0;
    sBlockCount = 1;
}

static int vram_grow(void)
{
    uint32_t n = sBlockMax * 2;
    VBlock *b = (VBlock *)realloc(sBlocks, n * sizeof(VBlock));

    if (b == NULL)
        return -1;
    sBlocks = b;
    sBlockMax = n;
    return 0;
}

static void vram_dirty(uint32_t off, uint32_t n)
{
    uint32_t p, last;

    if (n == 0 || off >= VRAM_SIZE)
        return;
    if (off + n > VRAM_SIZE)
        n = VRAM_SIZE - off;
    last = (off + n - 1) / VRAM_PAGE;
    sGenCounter++;
    for (p = off / VRAM_PAGE; p <= last; p++)
        sPageGen[p] = sGenCounter;
}

static uint32_t vram_gen(uint32_t off, uint32_t n)
{
    uint32_t p, last, g = 0;

    if (n == 0 || off >= VRAM_SIZE)
        return 0;
    if (off + n > VRAM_SIZE)
        n = VRAM_SIZE - off;
    last = (off + n - 1) / VRAM_PAGE;
    for (p = off / VRAM_PAGE; p <= last; p++)
        if (sPageGen[p] > g)
            g = sPageGen[p];
    return g;
}

static int vram_owns(const void *p)
{
    return sVram != NULL && (const uint8_t *)p >= sVram && (const uint8_t *)p < sVram + VRAM_SIZE;
}

pvr_ptr_t pvr_mem_malloc(size_t size)
{
    uint32_t i, want;
    pvr_ptr_t rv = NULL;

    if (!sInited || size == 0)
        return NULL;
    want = (uint32_t)((size + 31) & ~(size_t)31);
    pthread_mutex_lock(&sVramLock);
    for (i = 0; i < sBlockCount; i++)
    {
        VBlock *b = &sBlocks[i];

        if (b->used || b->size < want)
            continue;
        if (b->size > want)
        {
            if (sBlockCount == sBlockMax && vram_grow() < 0)
                break;
            b = &sBlocks[i];
            memmove(&sBlocks[i + 2], &sBlocks[i + 1], (sBlockCount - i - 1) * sizeof(VBlock));
            sBlocks[i + 1].off = b->off + want;
            sBlocks[i + 1].size = b->size - want;
            sBlocks[i + 1].used = 0;
            sBlockCount++;
            b->size = want;
        }
        b->used = 1;
        rv = sVram + b->off;
        break;
    }
    pthread_mutex_unlock(&sVramLock);
    return rv;
}

static void rtt_forget(const void *p);

void pvr_mem_free(pvr_ptr_t chunk)
{
    uint32_t off, i;

    if (!vram_owns(chunk))
        return;
    off = (uint32_t)((uint8_t *)chunk - sVram);
    pthread_mutex_lock(&sVramLock);
    for (i = 0; i < sBlockCount; i++)
    {
        if (sBlocks[i].off == off && sBlocks[i].used)
        {
            sBlocks[i].used = 0;
            /* the memory no longer holds what it held */
            vram_dirty(off, sBlocks[i].size);
            if (i + 1 < sBlockCount && !sBlocks[i + 1].used)
            {
                sBlocks[i].size += sBlocks[i + 1].size;
                memmove(&sBlocks[i + 1], &sBlocks[i + 2], (sBlockCount - i - 2) * sizeof(VBlock));
                sBlockCount--;
            }
            if (i > 0 && !sBlocks[i - 1].used)
            {
                sBlocks[i - 1].size += sBlocks[i].size;
                memmove(&sBlocks[i], &sBlocks[i + 1], (sBlockCount - i - 1) * sizeof(VBlock));
                sBlockCount--;
            }
            break;
        }
    }
    pthread_mutex_unlock(&sVramLock);
    rtt_forget(chunk);
}

size_t pvr_mem_available(void)
{
    size_t total = 0;
    uint32_t i;

    if (!sInited)
        return 0;
    pthread_mutex_lock(&sVramLock);
    for (i = 0; i < sBlockCount; i++)
        if (!sBlocks[i].used)
            total += sBlocks[i].size;
    pthread_mutex_unlock(&sVramLock);
    return total;
}

void pvr_mem_reset(void)
{
    pthread_mutex_lock(&sVramLock);
    sBlocks[0].off = 0;
    sBlocks[0].size = VRAM_SIZE;
    sBlocks[0].used = 0;
    sBlockCount = 1;
    vram_dirty(0, VRAM_SIZE);
    pthread_mutex_unlock(&sVramLock);
}

/* sq_set32 on texture memory (Platform/xbox/kos_sys_xbox.c tells us) */
void pvr_xbox_vram_written(const void *p, size_t n)
{
    if (vram_owns(p))
    {
        pthread_mutex_lock(&sVramLock);
        vram_dirty((uint32_t)((const uint8_t *)p - sVram), (uint32_t)n);
        pthread_mutex_unlock(&sVramLock);
    }
}

void pvr_txr_load(const void *src, pvr_ptr_t dst, size_t count)
{
    if (!vram_owns(dst))
        return;
    if ((uint8_t *)dst + count > sVram + VRAM_SIZE)
        count = (size_t)(sVram + VRAM_SIZE - (uint8_t *)dst);
    memcpy(dst, src, count);
    pthread_mutex_lock(&sVramLock);
    vram_dirty((uint32_t)((uint8_t *)dst - sVram), (uint32_t)count);
    pthread_mutex_unlock(&sVramLock);
}

/* KOS's twiddle (kernel/arch/dreamcast/hardware/pvr/pvr_texture.c) */
#define TWIDTAB(x) ( ((x)&1)|(((x)&2)<<1)|(((x)&4)<<2)|(((x)&8)<<3)|(((x)&16)<<4)| \
                     (((x)&32)<<5)|(((x)&64)<<6)|(((x)&128)<<7)|(((x)&256)<<8)|(((x)&512)<<9) )
#define TWIDOUT(x, y) ( TWIDTAB((y)) | (TWIDTAB((x)) << 1) )

/* pvr_txr_load_ex as KOS does it: it always twiddles, whatever the flags
 * say; the port only uses it for 16-bit textures. */
void pvr_txr_load_ex(const void *src, pvr_ptr_t dst,
                                uint32_t w, uint32_t h, uint32_t flags)
{
    uint32_t x, y, yout, min, mask, bytes = 0;
    int invert = (flags & PVR_TXRLOAD_INVERT_Y) ? 1 : 0;

    if (!vram_owns(dst) || w == 0 || h == 0)
        return;
    min = w < h ? w : h;
    mask = min - 1;
    switch (flags & PVR_TXRLOAD_FMT_MASK)
    {
        case PVR_TXRLOAD_4BPP:
        {
            const uint8_t *pixels = (const uint8_t *)src;
            uint16_t *vtex = (uint16_t *)dst;

            for (y = 0; y < h; y += 2)
            {
                yout = invert ? (h - 1) - y : y;
                for (x = 0; x < w; x += 2)
                    vtex[TWIDOUT((x & mask) / 2, (yout & mask) / 2) +
                         (x / min + yout / min) * min * min / 4] =
                        (pixels[(x + y * w) >> 1] & 15) | ((pixels[(x + (y + 1) * w) >> 1] & 15) << 4) |
                        ((pixels[(x + y * w) >> 1] >> 4) << 8) | ((pixels[(x + (y + 1) * w) >> 1] >> 4) << 12);
            }
            bytes = w * h / 2;
            break;
        }
        case PVR_TXRLOAD_8BPP:
        {
            const uint8_t *pixels = (const uint8_t *)src;
            uint16_t *vtex = (uint16_t *)dst;

            for (y = 0; y < h; y += 2)
            {
                yout = invert ? (h - 1) - y : y;
                for (x = 0; x < w; x++)
                    vtex[TWIDOUT((yout & mask) / 2, x & mask) +
                         (x / min + yout / min) * min * min / 2] =
                        pixels[y * w + x] | (pixels[(y + 1) * w + x] << 8);
            }
            bytes = w * h;
            break;
        }
        case PVR_TXRLOAD_16BPP:
        default:
        {
            const uint16_t *pixels = (const uint16_t *)src;
            uint16_t *vtex = (uint16_t *)dst;

            for (y = 0; y < h; y++)
            {
                yout = invert ? (h - 1) - y : y;
                for (x = 0; x < w; x++)
                    vtex[TWIDOUT(x & mask, yout & mask) + (x / min + yout / min) * min * min] =
                        pixels[y * w + x];
            }
            bytes = w * h * 2;
            break;
        }
    }
    pthread_mutex_lock(&sVramLock);
    vram_dirty((uint32_t)((uint8_t *)dst - sVram), bytes);
    pthread_mutex_unlock(&sVramLock);
}

void pvr_txr_set_stride(size_t texture_width)
{
    sTxrStride = (uint32_t)texture_width;
}

size_t pvr_txr_get_stride(void)
{
    return sTxrStride;
}

/* =============================================================== palettes */

void pvr_set_pal_format(pvr_palfmt_t fmt)
{
    int b;

    if (sPalFmt != (int)fmt)
        for (b = 0; b < 64; b++)
            sPalBankGen[b]++;
    sPalFmt = (int)fmt;
}

void pvr_set_pal_entry(uint32_t idx, uint32_t value)
{
    idx &= 1023;
    if (sPal[idx] != value)
    {
        sPal[idx] = value;
        sPalBankGen[idx >> 4]++;
    }
}

/* ================================================================ textures */

typedef struct TexEntry
{
    uint32_t key_off;               /* texture-RAM offset */
    uint32_t key_fmt;               /* mode3's format bits | size bits << 16 */
    uint32_t key_pal;               /* hash of the palette the texels went through, 0 for a 16-bit texture */
    GLuint tex;
    uint32_t gen;                   /* page generation it was made from */
    uint32_t bytes;
    uint32_t last_used;
    uint8_t used;
    uint8_t paletted;               /* 4 or 8, else 0 */
} TexEntry;
static TexEntry sTex[TEX_SLOTS];
static uint32_t sTexBytes;
static uint32_t sBadTexFmt;

/* sampler state last set on a GL texture, by its name: nearest/linear and the two wrap modes */
#define PARAM_IDS 16384
typedef struct TexParam { uint8_t filt, wu, wv, pad; } TexParam;
static TexParam sParam[PARAM_IDS];

static uint8_t *sScratch, *sScratch2;
static size_t sScratchSize;

static int scratch(size_t n)
{
    if (n > sScratchSize)
    {
        void *p = realloc(sScratch, n), *q;

        if (p == NULL)
            return 0;
        sScratch = (uint8_t *)p;
        q = realloc(sScratch2, n * 2);     /* a paletted texel may widen to four bytes */
        if (q == NULL)
            return 0;
        sScratch2 = (uint8_t *)q;
        sScratchSize = n;
    }
    return 1;
}

static void new_gl_tex(GLuint *t)
{
    glGenTextures(1, t);
    if (*t < PARAM_IDS)
        memset(&sParam[*t], 0xFF, sizeof(TexParam));
}

/* The palette entry v (in the palette format now set) as the texel of the matching GL format. */
static inline uint16_t pal16(uint32_t v)
{
    switch (sPalFmt)
    {
        case PVR_PAL_RGB565:   return (uint16_t)v;
        case PVR_PAL_ARGB4444: return (uint16_t)((v << 4) | ((v >> 12) & 15));
        default:               return (uint16_t)((v << 1) | ((v >> 15) & 1));   /* ARGB1555 -> RGBA5551 */
    }
}

/* Make the GL texture for a header's texture: texture memory to linear texels (pvr_texdecode.h), then into the GL
 * format that holds them. 0 if the format is one the port does not use (YUV, bump, VQ paletted or mipmapped). */
static GLuint tex_build(uint32_t off, uint32_t w, uint32_t h, uint32_t m3, uint8_t *paletted, uint32_t *bytes)
{
    int pixfmt = (int)((m3 >> 27) & 7);
    uint8_t *lin;
    int bpp, pal = 0;
    uint32_t i, n = w * h, first = 0;
    GLenum fmt, type;
    GLuint t = 0;
    const void *data;

    *paletted = 0;
    *bytes = 0;
    if (!scratch((size_t)n * 2))
        return 0;
    lin = sScratch;
    bpp = pvr_td_decode(sVram + off, w, h, m3, sTxrStride, VRAM_SIZE - off, lin);
    if (bpp == 0)
    {
        if (sBadTexFmt++ < 4)
            arm_log("pvr: texture at %06lx (mode3 %08lx, %lux%lu) is not drawn\n",
                    (unsigned long)off, (unsigned long)m3, (unsigned long)w, (unsigned long)h);
        return 0;
    }
    if (pixfmt == PVR_PIXEL_MODE_PAL_4BPP)
    {
        pal = 4;
        first = ((m3 >> 21) & 63) * 16;
    }
    else if (pixfmt == PVR_PIXEL_MODE_PAL_8BPP)
    {
        pal = 8;
        first = ((m3 >> 25) & 3) * 256;
    }
    *paletted = (uint8_t)pal;

    if (pal)
    {
        if (sPalFmt == PVR_PAL_ARGB8888)
        {
            uint32_t *o = (uint32_t *)sScratch2;
            uint32_t lut[256];

            for (i = 0; i < (pal == 4 ? 16u : 256u); i++)
            {
                uint32_t v = sPal[(first + i) & 1023];

                /* 0xAARRGGBB -> bytes R G B A */
                lut[i] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16);
            }
            for (i = 0; i < n; i++)
                o[i] = lut[lin[i] & 255];
            fmt = GL_RGBA;
            type = GL_UNSIGNED_BYTE;
            *bytes = n * 4;
        }
        else
        {
            uint16_t *o = (uint16_t *)sScratch2;
            uint16_t lut[256];

            for (i = 0; i < (pal == 4 ? 16u : 256u); i++)
                lut[i] = pal16(sPal[(first + i) & 1023]);
            for (i = 0; i < n; i++)
                o[i] = lut[lin[i] & 255];
            fmt = (sPalFmt == PVR_PAL_RGB565) ? GL_RGB : GL_RGBA;
            type = (sPalFmt == PVR_PAL_RGB565) ? GL_UNSIGNED_SHORT_5_6_5
                 : (sPalFmt == PVR_PAL_ARGB4444) ? GL_UNSIGNED_SHORT_4_4_4_4 : GL_UNSIGNED_SHORT_5_5_5_1;
            *bytes = n * 2;
        }
        data = sScratch2;
    }
    else
    {
        const uint16_t *s = (const uint16_t *)lin;
        uint16_t *o = (uint16_t *)sScratch2;

        switch (pixfmt)
        {
            case PVR_PIXEL_MODE_ARGB1555:
                for (i = 0; i < n; i++)
                    o[i] = (uint16_t)((s[i] << 1) | (s[i] >> 15));
                fmt = GL_RGBA;
                type = GL_UNSIGNED_SHORT_5_5_5_1;
                break;
            case PVR_PIXEL_MODE_ARGB4444:
                for (i = 0; i < n; i++)
                    o[i] = (uint16_t)((s[i] << 4) | (s[i] >> 12));
                fmt = GL_RGBA;
                type = GL_UNSIGNED_SHORT_4_4_4_4;
                break;
            default:                /* RGB565 */
                memcpy(o, s, (size_t)n * 2);
                fmt = GL_RGB;
                type = GL_UNSIGNED_SHORT_5_6_5;
                break;
        }
        data = sScratch2;
        *bytes = n * 2;
    }
    if (!sGlOk)
        return 0;
    new_gl_tex(&t);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)fmt, (GLsizei)w, (GLsizei)h, 0, fmt, type, data);
    return t;
}

static uint32_t tex_hash(uint32_t off, uint32_t f, uint32_t p)
{
    uint32_t h = off * 2654435761u ^ f * 2246822519u ^ p * 3266489917u;

    return (h ^ (h >> 15)) & (TEX_SLOTS - 1);
}

/* The palette a paletted header names, as a hash of its entries (and the palette format). */
static uint32_t pal_hash(uint32_t m3, int pixfmt)
{
    uint32_t first, n, i, h = 2166136261u ^ (uint32_t)sPalFmt;

    if (pixfmt == PVR_PIXEL_MODE_PAL_4BPP)
    {
        first = ((m3 >> 21) & 63) * 16;
        n = 16;
    }
    else if (pixfmt == PVR_PIXEL_MODE_PAL_8BPP)
    {
        first = ((m3 >> 25) & 3) * 256;
        n = 256;
    }
    else
        return 0;
    for (i = 0; i < n; i++)
        h = (h ^ sPal[(first + i) & 1023]) * 16777619u;
    return h | 1;
}

/* The texture a header names, current. */
static GLuint tex_lookup(uint32_t m2, uint32_t m3, uint8_t *paletted)
{
    uint32_t off = (m3 & 0x1FFFFF) << 3;
    uint32_t w = 8u << ((m2 >> 3) & 7), h = 8u << (m2 & 7);
    uint32_t fbits = ((m3 >> 25) & 0x7F) | ((m2 & 0x3F) << 16);
    int pixfmt = (int)((m3 >> 27) & 7);
    uint32_t bytes = pvr_td_bytes(w, h, m3);
    uint32_t pal = pal_hash(m3, pixfmt);
    uint32_t slot, i, gen;
    TexEntry *e = NULL, *dead = NULL;

    /* a strided texture's rows depend on the stride register */
    if (((m3 >> 26) & 1) && ((m3 >> 25) & 1) && !pal)
        fbits ^= sTxrStride << 23;
    slot = tex_hash(off, fbits, pal);
    pthread_mutex_lock(&sVramLock);
    gen = vram_gen(off, bytes);
    pthread_mutex_unlock(&sVramLock);

    for (i = 0; i < TEX_SLOTS; i++)
    {
        TexEntry *c = &sTex[(slot + i) & (TEX_SLOTS - 1)];

        if (!c->used)
        {
            if (dead == NULL)
                dead = c;
            break;
        }
        if (c->key_off == off && c->key_fmt == fbits && c->key_pal == pal)
        {
            e = c;
            break;
        }
        if (c->tex == 0 && dead == NULL)
            dead = c;               /* a tombstone: its slot is free to take, once the chain is read to its end */
    }
    if (e == NULL)
        e = dead;
    if (e == NULL)
        return 0;                   /* table full; the next sweep frees room */
    if (e->used && e->tex != 0 && e->key_off == off && e->key_fmt == fbits && e->key_pal == pal &&
        e->gen == gen)
    {
        e->last_used = sFrame;
        *paletted = e->paletted;
        return e->tex;
    }
    if (e->used && e->tex != 0)
    {
        defer_release_tex(e->tex);
        sTexBytes -= e->bytes;
        e->tex = 0;
    }
    e->used = 1;
    e->key_off = off;
    e->key_fmt = fbits;
    e->key_pal = pal;
    e->gen = gen;
    e->last_used = sFrame;
    e->tex = tex_build(off, w, h, m3, &e->paletted, &e->bytes);
    sTexBytes += e->bytes;
    *paletted = e->paletted;
    return e->tex;
}

/* Let go of textures no header has named for `age` frames. */
static void tex_sweep(uint32_t age)
{
    uint32_t i;

    for (i = 0; i < TEX_SLOTS; i++)
    {
        TexEntry *e = &sTex[i];

        if (e->used && e->tex != 0 && sFrame - e->last_used > age)
        {
            defer_release_tex(e->tex);
            sTexBytes -= e->bytes;
            e->tex = 0;
            e->bytes = 0;
            /* the slot stays claimed (a tombstone keeps the probe chains that run through it intact); a lookup
             * that finds no match takes it over */
            e->gen = 0xFFFFFFFF;
        }
    }
}

static void tex_housekeeping(void)
{
    if ((sFrame & 127) == 0)
        tex_sweep(600);
    if (sTexBytes > TEX_BYTES_MAX)
    {
        tex_sweep(30);
        if (sTexBytes > TEX_BYTES_MAX)
            tex_sweep(2);
    }
}

/* ======================================================== GL: targets and programs */

static GLuint sPicFbo, sPicTex, sPicDepth;
static int sPicIsRgb565;
static GLuint sProg[68];
static const char *sUvPrec = "highp";
static GLuint sBlitProg, sBlitVbo;
static GLuint sVbo[6];
static int sVboIdx;

static const char kVS[] =
    "attribute vec4 aPos;\n"
    "attribute highp vec2 aUV;\n"
    "attribute lowp vec4 aCol;\n"
    "attribute lowp vec4 aSpec;\n"
    "varying UVP vec2 vUV;\n"
    "varying lowp vec4 vCol;\n"
    "varying lowp vec4 vSpec;\n"
    "void main(){ gl_Position = aPos; vUV = aUV; vCol = aCol.bgra; vSpec = aSpec.bgra; }\n";

static const char kFS[] =
    "precision mediump float;\n"
    "varying UVP vec2 vUV;\n"
    "varying lowp vec4 vCol;\n"
    "varying lowp vec4 vSpec;\n"
    "uniform sampler2D uTex;\n"
    "uniform float uRef;\n"
    "void main(){\n"
    "  vec4 f = vCol; vec3 c; float a;\n"
    "#if TEXTURED\n"
    "  vec4 t = texture2D(uTex, vUV);\n"
    "#if IGNORE\n"
    "  float ta = 1.0;\n"
    "#else\n"
    "  float ta = t.a;\n"
    "#endif\n"
    "#if ENV == 0\n"
    "  c = t.rgb; a = ta;\n"
    "#elif ENV == 1\n"
    "  c = f.rgb * t.rgb; a = ta;\n"
    "#elif ENV == 2\n"
    "#if IGNORE\n"
    "  c = t.rgb; a = f.a;\n"
    "#else\n"
    "  c = mix(f.rgb, t.rgb, t.a); a = f.a;\n"
    "#endif\n"
    "#else\n"
    "  c = f.rgb * t.rgb; a = f.a * ta;\n"
    "#endif\n"
    "#if ATEST\n"
    "  if (a < uRef) discard;\n"
    "#elif USEALPHA\n"
    "  if (a < 0.004) discard;   /* a clear texel must not write depth and hide what is drawn behind it */\n"
    "#endif\n"
    "#else\n"
    "  c = f.rgb; a = f.a;\n"
    "#endif\n"
    "#if OFFSET\n"
    "  c += vSpec.rgb;\n"
    "#endif\n"
    "#if !USEALPHA\n"
    "  a = 1.0;\n"
    "#endif\n"
    "  gl_FragColor = vec4(c, a);\n"
    "}\n";

static GLuint compile(GLenum type, const char *defs, const char *body, int quiet)
{
    GLuint s = glCreateShader(type);
    const char *src[3] = { defs, "\n", body };
    GLint ok = 0;

    glShaderSource(s, 3, src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[512];

        log[0] = 0;
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        if (!quiet)
            arm_log("pvr: shader compile failed: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_prog(GLuint vs, GLuint fs)
{
    GLuint p = glCreateProgram();
    GLint ok = 0;

    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "aPos");
    glBindAttribLocation(p, 1, "aUV");
    glBindAttribLocation(p, 2, "aCol");
    glBindAttribLocation(p, 3, "aSpec");
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[512];

        log[0] = 0;
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        arm_log("pvr: link failed: %s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static int build_program(int idx)
{
    char defs[256], vdefs[64];
    int textured = idx < 64;
    GLuint vs, fs, p;
    GLint loc;

    snprintf(vdefs, sizeof(vdefs), "#define UVP %s", sUvPrec);
    if (textured)
        snprintf(defs, sizeof(defs),
                 "#define UVP %s\n#define TEXTURED 1\n#define ENV %d\n#define IGNORE %d\n#define OFFSET %d\n"
                 "#define USEALPHA %d\n#define ATEST %d\n",
                 sUvPrec, idx & 3, (idx >> 2) & 1, (idx >> 3) & 1, (idx >> 4) & 1, (idx >> 5) & 1);
    else
        snprintf(defs, sizeof(defs),
                 "#define UVP %s\n#define TEXTURED 0\n#define ENV 0\n#define IGNORE 0\n#define OFFSET %d\n"
                 "#define USEALPHA %d\n#define ATEST 0\n", sUvPrec, (idx - 64) & 1, ((idx - 64) >> 1) & 1);
    vs = compile(GL_VERTEX_SHADER, vdefs, kVS, idx != 0);
    fs = compile(GL_FRAGMENT_SHADER, defs, kFS, idx != 0);
    if (vs == 0 || fs == 0)
    {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        return -1;
    }
    p = link_prog(vs, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (p == 0)
        return -1;
    glUseProgram(p);
    loc = glGetUniformLocation(p, "uTex");
    if (loc >= 0)
        glUniform1i(loc, 0);
    loc = glGetUniformLocation(p, "uRef");
    if (loc >= 0)
        glUniform1f(loc, 0.5f / 255.0f);    /* replaced per scene by the PT reference */
    sProg[idx] = p;
    return 0;
}

static int build_programs(void)
{
    int i;

    if (build_program(0) < 0)
    {
        /* the highp texture coordinates of the Mali's fragment stage are the doubtful part */
        sUvPrec = "mediump";
        arm_log("pvr: highp texture coordinates did not compile; using mediump\n");
        if (build_program(0) < 0)
            return -1;
    }
    for (i = 1; i < 68; i++)
        if (build_program(i) < 0)
            return -1;
    return 0;
}

static void set_pt_ref(void)
{
    /* the punch-through reference as the PVR compares it: alpha >= ref */
    float r = ((float)sPtAlphaRef - 0.5f) / 255.0f;
    int i;

    for (i = 0; i < 64; i++)
        if (sProg[i] && (i >> 5))
        {
            glUseProgram(sProg[i]);
            glUniform1f(glGetUniformLocation(sProg[i], "uRef"), r);
        }
}

static int build_blit(void)
{
    static const char vs[] =
        "attribute vec2 aPos; varying mediump vec2 vUV;\n"
        "void main(){ gl_Position = vec4(aPos, 0.0, 1.0); vUV = aPos * 0.5 + 0.5; }\n";
    static const char fs[] =
        "precision mediump float; varying mediump vec2 vUV; uniform sampler2D uTex;\n"
        "void main(){ gl_FragColor = vec4(texture2D(uTex, vUV).rgb, 1.0); }\n";
    static const float quad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    GLuint v = compile(GL_VERTEX_SHADER, "", vs, 0), f = compile(GL_FRAGMENT_SHADER, "", fs, 0), p;

    if (!v || !f)
        return -1;
    p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "uTex"), 0);
    sBlitProg = p;
    glGenBuffers(1, &sBlitVbo);
    glBindBuffer(GL_ARRAY_BUFFER, sBlitVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    return 0;
}

#ifndef GL_DEPTH_COMPONENT24_OES
#define GL_DEPTH_COMPONENT24_OES 0x81A6
#endif

/* A colour texture and a depth renderbuffer of w x h on a new FBO. */
static int make_target(GLuint *fbo, GLuint *tex, GLuint *depth, int w, int h, int depth16, int rgb565)
{
    GLenum st;
    int tries;

    glGenFramebuffers(1, fbo);
    glGenRenderbuffers(1, depth);
    new_gl_tex(tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    for (tries = 0; tries < 3; tries++)
    {
        if (rgb565)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
        else
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glBindRenderbuffer(GL_RENDERBUFFER, *depth);
        glRenderbufferStorage(GL_RENDERBUFFER, depth16 ? GL_DEPTH_COMPONENT16 : GL_DEPTH_COMPONENT24_OES, w, h);
        glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, *depth);
        st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st == GL_FRAMEBUFFER_COMPLETE)
            return 0;
        arm_log("pvr: %dx%d target incomplete (%04x) with %s/%d-bit depth\n", w, h, (unsigned)st,
                rgb565 ? "565" : "8888", depth16 ? 16 : 24);
        if (!depth16)
            depth16 = 1;
        else if (rgb565)
            rgb565 = 0;
        else
            break;
    }
    return -1;
}

/* ======================================================= render to texture */

static void rtt_forget(const void *p)
{
    if (p != NULL && p == sRttAddr)
        sRttAddr = NULL;
}

static int rtt_target(uint32_t w, uint32_t h)
{
    if (sRttTex != 0 && (sRttW != (int)w || sRttH != (int)h))
    {
        defer_release_tex(sRttTex);
        glDeleteFramebuffers(1, &sRttFbo);
        glDeleteRenderbuffers(1, &sRttDepth);
        sRttTex = 0;
    }
    if (sRttTex == 0)
    {
        if (make_target(&sRttFbo, &sRttTex, &sRttDepth, (int)w, (int)h, 1, sRgb565) < 0)
            return -1;
        sRttW = (int)w;
        sRttH = (int)h;
    }
    return 0;
}

int pvr_scene_begin_rtt(pvr_ptr_t txr, uint32_t render_w, uint32_t render_h, uint32_t stride_px)
{
    if (!txr || render_w == 0 || render_h == 0 || stride_px < render_w || (stride_px & 3))
        return -1;
    if (!sInited || !sGlOk || rtt_target(render_w, render_h) < 0)
        return -1;
    pvr_scene_begin();
    sSceneToTexture = 1;
    sRttAddr = txr;
    /* the texture is in game pixels, whatever the display's mode */
    sTargetW = (int)render_w;
    sTargetH = (int)render_h;
    sYSign = -1.0f;
    return 0;
}

/* ========================================================= header decode */

static const GLenum kCmp[8] = {
    GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS,
};
/* PVR blend codes 2 and 3 name "the other colour": the destination's for the source factor, the source's for the
 * destination factor. */
static const GLenum kSrcBlend[8] = {
    GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR,
    GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA,
};
static const GLenum kDstBlend[8] = {
    GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
    GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA,
};

static uint32_t sBadColorFmt;
static uint32_t sSkippedPolys;

static void decode_header(const uint32_t *w)
{
    uint32_t cmd = w[0], m1 = w[1], m2 = w[2], m3 = w[3];
    XbState s;

    memset(&s, 0, sizeof(s));
    s.tex = -1;
    s.list = (uint8_t)sCurList;
    s.depth_cmp = (uint8_t)((m1 >> 29) & 7);
    s.cull = (uint8_t)((m1 >> 27) & 3);
    s.depth_write = (uint8_t)!((m1 >> 26) & 1);
    s.blend_src = (uint8_t)((m2 >> 29) & 7);
    s.blend_dst = (uint8_t)((m2 >> 26) & 7);
    s.use_alpha = (uint8_t)((m2 >> 20) & 1);
    s.gouraud = (uint8_t)((cmd >> 1) & 1);
    if (((cmd >> 4) & 3) != PVR_CLRFMT_ARGBPACKED && sBadColorFmt++ < 4)
        arm_log("pvr: colour format %u is drawn as packed ARGB\n", (unsigned)((cmd >> 4) & 3));

    if (((m2 >> 25) & 1) || ((m2 >> 24) & 1))
    {
        /* the secondary accumulation buffer (the boss stage's fog cross-fade) is not modelled */
        s.skip = 1;
        sSkippedPolys++;
    }
    else if ((cmd & 8) && (m1 & (1u << 25)))
    {
        uint32_t off = (m3 & 0x1FFFFF) << 3;
        uint8_t paletted = 0;
        GLuint t;

        s.textured = 1;
        s.env = (uint8_t)((m2 >> 6) & 3);
        s.ignore_tex_alpha = (uint8_t)((m2 >> 19) & 1);
        s.filter = (uint8_t)((m2 >> 13) & 3);
        s.offset = (uint8_t)((cmd >> 2) & 1);
        s.uscale = (float)(8u << ((m2 >> 3) & 7));
        s.vscale = (float)(8u << (m2 & 7));
        if (sRttAddr != NULL && off == (uint32_t)((uint8_t *)sRttAddr - sVram) && ((m3 >> 26) & 1) && sRttTex != 0)
        {
            /* the render-to-texture picture: texel UVs over its size */
            s.rtt = 1;
            s.tex = (int32_t)sRttTex;
            s.uscale /= (float)sRttW;
            s.vscale /= (float)sRttH;
            s.addr_u = s.addr_v = 0;
        }
        else
        {
            uint32_t clamp = (m2 >> 15) & 3, flip = (m2 >> 17) & 3;

            t = tex_lookup(m2, m3, &paletted);
            s.tex = t ? (int32_t)t : -1;
            s.uscale = s.vscale = 1.0f;     /* the PVR's U and V are in 0..1 of the texture already */
            /* 0 repeat, 1 mirror, 2 clamp */
            s.addr_u = (clamp & 2) ? 2 : (flip & 2) ? 1 : 0;
            s.addr_v = (clamp & 1) ? 2 : (flip & 1) ? 1 : 0;
        }
        if (s.tex < 0)
            s.textured = 0;         /* drawn in its vertex colours, as a fallback */
    }

    if (sCurState == 0xFFFFFFFF || memcmp(&sStates[sCurState], &s, sizeof(s)) != 0)
    {
        if (sStateCount == MAX_STATES)
        {
            sDropped++;
            sHaveHeader = 0;
            return;
        }
        sStates[sStateCount] = s;
        sCurState = sStateCount++;
    }
    sHaveHeader = 1;
    sStripLen = 0;
}

/* ====================================================== depth and clipping */

/* z = 1/w (larger is nearer) to the window's depth, piecewise linear and monotonic. See the file's header. */
static const float kZ[5] = { 0.0f, 3.3e-5f, 0.05f, 8.0f, 1.0e4f };
static const float kD[5] = { 0.0f, 0.10f, 0.60f, 0.95f, 1.00f };

static inline float depth_of(float z)
{
    int i;

    if (!(z > 0.0f))
        return 0.0f;
    if (z >= kZ[4])
        return 1.0f;
    for (i = 1; i < 4 && z > kZ[i]; i++)
        ;
    return kD[i - 1] + (z - kZ[i - 1]) * ((kD[i] - kD[i - 1]) / (kZ[i] - kZ[i - 1]));
}

/* a vertex in flight, for the clipper */
typedef struct CV
{
    float p[4];                     /* clip x y z w */
    float zz;                       /* the PVR's z = 1/w, kept for the depth map and its segment cuts */
    float u, v;
    float c[8];                     /* colour b g r a, specular b g r a, in 0..255 */
} CV;

static inline float clampf(float x, float lo, float hi)
{
    return x < lo ? lo : x > hi ? hi : x;
}

static void cv_to_vert(XbVert *o, const CV *c)
{
    int i;

    o->cx = c->p[0];
    o->cy = c->p[1];
    o->cz = c->p[2];
    o->cw = c->p[3];
    o->u = c->u;
    o->v = c->v;
    for (i = 0; i < 4; i++)
    {
        o->col[i] = (uint8_t)(clampf(c->c[i], 0.0f, 255.0f) + 0.5f);
        o->spec[i] = (uint8_t)(clampf(c->c[4 + i], 0.0f, 255.0f) + 0.5f);
    }
}

static inline void cv_lerp(CV *o, const CV *a, const CV *b, float t)
{
    int i;

    for (i = 0; i < 4; i++)
        o->p[i] = a->p[i] + (b->p[i] - a->p[i]) * t;
    o->u = a->u + (b->u - a->u) * t;
    o->v = a->v + (b->v - a->v) * t;
    for (i = 0; i < 8; i++)
        o->c[i] = a->c[i] + (b->c[i] - a->c[i]) * t;
}

/* Sutherland-Hodgman against |x| <= K w, |y| <= K w. Returns the polygon's vertex count (at most 7). */
#define GUARD 3.0f
static int clip_poly(CV *in, int n, CV *out)
{
    CV tmp[2][9];
    int plane, i, cur = 0, cnt = n;

    memcpy(tmp[0], in, (size_t)n * sizeof(CV));
    for (plane = 0; plane < 4; plane++)
    {
        int axis = plane >> 1;
        float sign = (plane & 1) ? -1.0f : 1.0f;
        CV *src = tmp[cur], *dst = tmp[cur ^ 1];
        int m = 0;

        for (i = 0; i < cnt; i++)
        {
            const CV *a = &src[i], *b = &src[(i + 1) % cnt];
            float da = GUARD * a->p[3] - sign * a->p[axis];     /* >= 0 inside */
            float db = GUARD * b->p[3] - sign * b->p[axis];

            if (da >= 0.0f)
                dst[m++] = *a;
            if ((da >= 0.0f) != (db >= 0.0f))
            {
                cv_lerp(&dst[m++], a, b, da / (da - db));
            }
        }
        cur ^= 1;
        cnt = m;
        if (cnt < 3)
            return 0;
    }
    memcpy(out, tmp[cur], (size_t)cnt * sizeof(CV));
    return cnt;
}

/* fill statistics, logged every ten seconds: the standing check for draws far larger than they need to be */
static struct
{
    double area;                    /* summed triangle area, in pictures */
    uint32_t tris, big, huge;
    float largest;                  /* in pictures */
    uint32_t clipped;
} sFill;

/* where the fill goes: area per (list, blend, depth write, texture), the top few logged with the fill line */
#define NBUCK 256
static struct { uint32_t key, tex, tris; double area; uint8_t used; } sBuck[NBUCK];

static void buck_add(const XbState *s, double a)
{
    uint32_t key = (uint32_t)s->list | (uint32_t)s->blend_src << 4 | (uint32_t)s->blend_dst << 7 |
                   (uint32_t)s->depth_write << 10 | (uint32_t)s->textured << 11 | (uint32_t)s->use_alpha << 12 |
                   (uint32_t)s->rtt << 13;
    uint32_t h = (key * 2654435761u ^ (uint32_t)s->tex * 40503u) % NBUCK, n;

    for (n = 0; n < NBUCK; n++, h = (h + 1) % NBUCK)
    {
        if (!sBuck[h].used)
        {
            sBuck[h].used = 1;
            sBuck[h].key = key;
            sBuck[h].tex = (uint32_t)s->tex;
        }
        if (sBuck[h].key == key && sBuck[h].tex == (uint32_t)s->tex)
        {
            sBuck[h].area += a;
            sBuck[h].tris++;
            return;
        }
    }
}

static void buck_report(void)
{
    int top, k;

    for (top = 0; top < 6; top++)
    {
        int best = -1;

        for (k = 0; k < NBUCK; k++)
            if (sBuck[k].used && (best < 0 || sBuck[k].area > sBuck[best].area))
                best = k;
        if (best < 0 || sBuck[best].area < 20.0)
            break;
        {
            uint32_t key = sBuck[best].key, t = sBuck[best].tex, bytes = 0, j;

            for (j = 0; j < TEX_SLOTS; j++)
                if (sTex[j].used && sTex[j].tex == t)
                    bytes = sTex[j].bytes;
            arm_log("fill top%d: %.2f screens/frame, %u tris, list %u blend %u>%u zwrite %u %s tex %u (%u KB)%s%s\n", top + 1,
                    sBuck[best].area / 600.0, sBuck[best].tris, key & 15, (key >> 4) & 7, (key >> 7) & 7, (key >> 10) & 1,
                    ((key >> 11) & 1) ? "textured" : "flat", t, bytes >> 10, ((key >> 12) & 1) ? " alpha" : "",
                    ((key >> 13) & 1) ? " rtt" : "");
        }
        sBuck[best].area = -1.0;
        sBuck[best].used = 1;
    }
    memset(sBuck, 0, sizeof(sBuck));
}

static void fill_note(const CV *c, const XbState *st)
{
    float x0 = c[0].p[0] / c[0].p[3], y0 = c[0].p[1] / c[0].p[3];
    float x1 = c[1].p[0] / c[1].p[3], y1 = c[1].p[1] / c[1].p[3];
    float x2 = c[2].p[0] / c[2].p[3], y2 = c[2].p[1] / c[2].p[3];
    float a = fabsf((x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)) * 0.5f * 0.25f;     /* ndc area 4 = one picture */

    if (!(a == a) || a > 1e6f)
        a = 1e6f;
    buck_add(st, a);
    sFill.tris++;
    sFill.area += a;
    if (a >= 0.25f)
        sFill.big++;
    if (a >= 1.0f)
        sFill.huge++;
    if (a > sFill.largest)
        sFill.largest = a;
}

static uint32_t sFrameTris;

/* ========================================================== the vertices */

static void make_cv(CV *o, const pvr_vertex_t *v, const XbState *s, int uv16, float z, float w)
{
    float x = v->x, y = v->y;
    float ndx = x * (2.0f / (float)sTargetW) - 1.0f;
    float ndy = sYSign * (1.0f - y * (2.0f / (float)sTargetH));
    union { float f; uint32_t i; } a, b;
    uint32_t c = v->argb, sp = v->oargb;

    if (!(ndx == ndx))
        ndx = 0.0f;
    if (!(ndy == ndy))
        ndy = 0.0f;
    ndx = clampf(ndx, -1e6f, 1e6f);
    ndy = clampf(ndy, -1e6f, 1e6f);
    o->p[0] = ndx * w;
    o->p[1] = ndy * w;
    o->p[2] = 0.0f;                         /* the depth is set once the polygon is cut into depth segments */
    o->p[3] = w;
    o->zz = z;
    if (uv16)
    {
        a.i = v->argb0 & 0xFFFF0000u;       /* PVR_PACK_16BIT_UV: u high, v low */
        b.i = v->argb0 << 16;
        o->u = a.f;
        o->v = b.f;
    }
    else
    {
        o->u = v->u;
        o->v = v->v;
    }
    o->u *= s->uscale;
    o->v *= s->vscale;
    o->c[0] = (float)(c & 255);
    o->c[1] = (float)((c >> 8) & 255);
    o->c[2] = (float)((c >> 16) & 255);
    o->c[3] = (float)(c >> 24);
    o->c[4] = (float)(sp & 255);
    o->c[5] = (float)((sp >> 8) & 255);
    o->c[6] = (float)((sp >> 16) & 255);
    o->c[7] = (float)(sp >> 24);
}

static int sUv16;
static uint32_t sBadVerts;

/* The depth map's segment edges. A polygon is cut at each one it straddles, so inside every piece z (affine across the
 * screen) maps linearly to depth and the rasteriser's depth is exact; a triangle left to straddle a break would
 * interpolate between the mapped ends and its depth would cross its neighbours' along the wrong line. */
static const float kBreak[4] = { 3.3e-5f, 0.05f, 8.0f, 1.0e4f };

static void emit_poly(const XbState *s, CV *poly, int n, float key);

static void split_z(const CV *in, int n, float zb, float zmax, CV *lo, int *nlo, CV *hi, int *nhi)
{
    int i, l = 0, h = 0;

    for (i = 0; i < n; i++)
    {
        const CV *a = &in[i], *b = &in[(i + 1) % n];

        if (a->zz <= zb)
            lo[l++] = *a;
        if (a->zz >= zb)
            hi[h++] = *a;
        if ((a->zz < zb && b->zz > zb) || (a->zz > zb && b->zz < zb))
        {
            CV c;
            float w0 = zmax / zb, t = (w0 - a->p[3]) / (b->p[3] - a->p[3]);

            cv_lerp(&c, a, b, t);
            c.zz = zb;
            c.p[3] = w0;
            lo[l++] = c;
            hi[h++] = c;
        }
    }
    *nlo = l;
    *nhi = h;
}

static void emit_split(const XbState *s, const CV *tri, float zmax)
{
    CV piece[8][8];
    int cnt[8], np = 1, k, b;

    memcpy(piece[0], tri, 3 * sizeof(CV));
    cnt[0] = 3;
    for (b = 0; b < 4 && zmax > 0.0f; b++)
    {
        int cur = np;

        for (k = 0; k < cur; k++)
        {
            float lo = 1e30f, hi = -1e30f;
            int v;

            for (v = 0; v < cnt[k]; v++)
            {
                if (piece[k][v].zz < lo)
                    lo = piece[k][v].zz;
                if (piece[k][v].zz > hi)
                    hi = piece[k][v].zz;
            }
            if (lo < kBreak[b] && hi > kBreak[b] && np < 8)
            {
                CV a[9], c[9];
                int na, nc;

                split_z(piece[k], cnt[k], kBreak[b], zmax, a, &na, c, &nc);
                if (na >= 3 && nc >= 3 && na <= 8 && nc <= 8)
                {
                    memcpy(piece[k], a, (size_t)na * sizeof(CV));
                    cnt[k] = na;
                    memcpy(piece[np], c, (size_t)nc * sizeof(CV));
                    cnt[np] = nc;
                    np++;
                }
            }
        }
    }
    for (k = 0; k < np; k++)
        emit_poly(s, piece[k], cnt[k], zmax);
}

/* A polygon (3 to 7 vertices, all in one depth segment) into the lists: its depth set, cut to the guard band, fanned. */
static void emit_poly(const XbState *s, CV *poly, int n, float key)
{
    int i, translucent, li, tris;

    for (i = 0; i < n; i++)
        poly[i].p[2] = (depth_of(poly[i].zz) * 2.0f - 1.0f) * poly[i].p[3];
    {
        int out = 0;

        for (i = 0; i < n; i++)
            if (fabsf(poly[i].p[0]) > GUARD * poly[i].p[3] || fabsf(poly[i].p[1]) > GUARD * poly[i].p[3])
                out = 1;
        if (out)
        {
            CV clipped[9];

            sFill.clipped++;
            n = clip_poly(poly, n, clipped);
            if (n < 3)
                return;
            memcpy(poly, clipped, (size_t)n * sizeof(CV));
        }
    }
    tris = n - 2;
    translucent = (s->list == PVR_LIST_TR_POLY || s->list == PVR_LIST_TR_MOD);

    if (translucent)
    {
        if (sTrVertCount + (uint32_t)tris * 3 > MAX_VERTS || sTriCount + (uint32_t)tris > MAX_VERTS / 3)
        {
            sDropped++;
            return;
        }
    }
    else if (sVertCount + (uint32_t)tris * 3 > MAX_VERTS)
    {
        sDropped++;
        return;
    }
    li = (s->list == PVR_LIST_PT_POLY) ? 1 : 0;
    for (i = 0; i < tris; i++)
    {
        CV t3[3];
        XbVert *o;

        t3[0] = poly[0];
        t3[1] = poly[i + 1];
        t3[2] = poly[i + 2];
        fill_note(t3, s);
        sFrameTris++;
        if (translucent)
        {
            XbTri *t = &sTris[sTriCount];

            o = &sTrVerts[sTrVertCount];
            cv_to_vert(&o[0], &t3[0]);
            cv_to_vert(&o[1], &t3[1]);
            cv_to_vert(&o[2], &t3[2]);
            t->key = key;
            t->order = sTriCount;
            t->state = sCurState;
            t->first = sTrVertCount;
            sTriCount++;
            sTrVertCount += 3;
            continue;
        }
        o = &sVerts[sVertCount];
        cv_to_vert(&o[0], &t3[0]);
        cv_to_vert(&o[1], &t3[1]);
        cv_to_vert(&o[2], &t3[2]);
        if (sBatchCount[li] > 0)
        {
            XbBatch *last = &sBatches[li][sBatchCount[li] - 1];

            if (last->state == sCurState && last->first + last->count == sVertCount)
            {
                last->count += 3;
                sVertCount += 3;
                continue;
            }
        }
        if (sBatchCount[li] == MAX_BATCHES)
        {
            sDropped++;
            continue;
        }
        sBatches[li][sBatchCount[li]].state = sCurState;
        sBatches[li][sBatchCount[li]].first = sVertCount;
        sBatches[li][sBatchCount[li]].count = 3;
        sBatchCount[li]++;
        sVertCount += 3;
    }
    (void)sBadVerts;
}

static void emit_tri(const pvr_vertex_t *a, const pvr_vertex_t *b, const pvr_vertex_t *c)
{
    const XbState *s = &sStates[sCurState];
    const pvr_vertex_t *in[3];
    CV cv[3];
    float zmax, w[3], zf[3];
    int i;

    if (s->skip)
        return;
    in[0] = a;
    in[1] = b;
    in[2] = c;
    zmax = a->z;
    if (b->z > zmax)
        zmax = b->z;
    if (c->z > zmax)
        zmax = c->z;
    if (!(zmax == zmax) || zmax <= 0.0f)
    {
        zmax = 0.0f;
        w[0] = w[1] = w[2] = 1.0f;
        zf[0] = zf[1] = zf[2] = 0.0f;
    }
    else
    {
        for (i = 0; i < 3; i++)
        {
            float z = in[i]->z;

            if (!(z > zmax * 1e-4f))
                z = zmax * 1e-4f;
            zf[i] = z;
            w[i] = zmax / z;                /* 1 for the nearest vertex; equal z gives w = 1 throughout */
        }
    }
    for (i = 0; i < 3; i++)
        make_cv(&cv[i], in[i], s, sUv16, zf[i], w[i]);
    if (!s->gouraud)
    {
        /* flat: the strip's last vertex colours the triangle */
        for (i = 0; i < 2; i++)
            memcpy(cv[i].c, cv[2].c, sizeof(cv[2].c));
    }
    emit_split(s, cv, zmax);
}

static void vertex_in(const pvr_vertex_t *v)
{
    if (!sHaveHeader || sCurState == 0xFFFFFFFF)
        return;
    if (sStripLen < 2)
    {
        sStrip[sStripLen++] = *v;
    }
    else
    {
        /* a strip of n vertices is n - 2 triangles; every second one is wound the other way round, so its first
         * two swap */
        if (sStripLen & 1)
            emit_tri(&sStrip[1], &sStrip[0], v);
        else
            emit_tri(&sStrip[0], &sStrip[1], v);
        sStrip[0] = sStrip[1];
        sStrip[1] = *v;
        sStripLen++;
    }
    if (v->flags & 0x10000000u)     /* end of strip */
        sStripLen = 0;
}

int pvr_prim(const void *data, size_t size)
{
    const uint32_t *w = (const uint32_t *)data;
    size_t n;

    if (!sSceneOpen || sCurList < 0)
        return -1;
    for (n = 0; n + 32 <= size; n += 32, w += 8)
    {
        switch (w[0] >> 29)
        {
            case 4:                 /* polygon header */
            case 5:                 /* sprite header: not used by the port */
                sUv16 = (int)(w[0] & 1);
                decode_header(w);
                break;
            case 7:                 /* vertex */
                vertex_in((const pvr_vertex_t *)w);
                break;
            default:                /* end of list, user clip: nothing to draw */
                sStripLen = 0;
                break;
        }
    }
    return 0;
}

/* ============================================================= the scene */

void pvr_scene_begin(void)
{
    if (!sInited)
        return;
    sSceneOpen = 1;
    sSceneToTexture = 0;
    sTargetW = SCR_W;
    sTargetH = SCR_H;
    sYSign = 1.0f;
    sVertCount = 0;
    sTrVertCount = 0;
    sStateCount = 0;
    sBatchCount[0] = sBatchCount[1] = sBatchCount[2] = 0;
    sTriCount = 0;
    sCurState = 0xFFFFFFFF;
    sHaveHeader = 0;
    sStripLen = 0;
    sCurList = -1;
}

int pvr_list_begin(pvr_list_t list)
{
    if (!sSceneOpen)
        return -1;
    sCurList = (int)list;
    sCurState = 0xFFFFFFFF;     /* a header in the new list is needed first */
    sHaveHeader = 0;
    sStripLen = 0;
    return 0;
}

int pvr_list_finish(void)
{
    sCurList = -1;
    sStripLen = 0;
    return 0;
}

/* --- drawing: the GL state is cached, and forgotten at the start of every frame and every target switch --- */

static struct
{
    int valid;
    GLuint prog, tex;
    int depth_cmp, depth_write, cull, blend, bsrc, bdst;
} sGl;

static int sCullFlip;

static void gl_forget(void)
{
    memset(&sGl, 0, sizeof(sGl));
    glDisable(GL_DITHER);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_DEPTH_TEST);
    glFrontFace(GL_CCW);
    sGl.prog = 0xFFFFFFFF;
    sGl.tex = 0xFFFFFFFF;
    sGl.depth_cmp = sGl.depth_write = sGl.cull = sGl.blend = sGl.bsrc = sGl.bdst = -2;
    sGl.valid = 1;
}

static int sApplyIdx = -1;
static const XbState *sApplied;

static void apply_state(const XbState *s)
{
    int blend, idx, cull;
    GLuint prog;

    if (sApplied == s)
        return;
    sApplied = s;

    if ((int)s->depth_cmp != sGl.depth_cmp)
    {
        glDepthFunc(kCmp[s->depth_cmp & 7]);
        sGl.depth_cmp = s->depth_cmp;
    }
    if ((int)s->depth_write != sGl.depth_write)
    {
        glDepthMask(s->depth_write ? GL_TRUE : GL_FALSE);
        sGl.depth_write = s->depth_write;
    }
    /* culling: the PVR's CCW culls the triangles that look counterclockwise on its y-down screen; ours is the same
     * picture, y flipped into clip space and flipped back by the display, so they still look counterclockwise
     * and are GL's front faces (a texture target is drawn upside down, which swaps them) */
    cull = 0;
    if (s->cull == PVR_CULLING_CCW)
        cull = 1;
    else if (s->cull == PVR_CULLING_CW)
        cull = 2;
    if (sYSign < 0.0f && cull)
        cull = 3 - cull;
    if (sCullFlip && cull)
        cull = 3 - cull;
    if (cull != sGl.cull)
    {
        if (cull == 0)
            glDisable(GL_CULL_FACE);
        else
        {
            if (sGl.cull <= 0)
                glEnable(GL_CULL_FACE);
            glCullFace(cull == 1 ? GL_FRONT : GL_BACK);
        }
        sGl.cull = cull;
    }
    blend = !(s->blend_src == PVR_BLEND_ONE && s->blend_dst == PVR_BLEND_ZERO);
    if (blend != sGl.blend)
    {
        if (blend)
            glEnable(GL_BLEND);
        else
            glDisable(GL_BLEND);
        sGl.blend = blend;
    }
    if (blend && ((int)s->blend_src != sGl.bsrc || (int)s->blend_dst != sGl.bdst))
    {
        glBlendFunc(kSrcBlend[s->blend_src & 7], kDstBlend[s->blend_dst & 7]);
        sGl.bsrc = s->blend_src;
        sGl.bdst = s->blend_dst;
    }

    if (s->textured)
    {
        idx = (s->env & 3) | (s->ignore_tex_alpha ? 4 : 0) | (s->offset ? 8 : 0) | (s->use_alpha ? 16 : 0) |
              (s->list == PVR_LIST_PT_POLY ? 32 : 0);
    }
    else
        idx = 64 + (s->offset ? 1 : 0) + (s->use_alpha ? 2 : 0);
    prog = sProg[idx];
    if (prog != sGl.prog)
    {
        glUseProgram(prog);
        sGl.prog = prog;
    }
    if (s->textured)
    {
        GLuint t = (GLuint)s->tex;

        if (t != sGl.tex)
        {
            glBindTexture(GL_TEXTURE_2D, t);
            sGl.tex = t;
        }
        {
            uint8_t filt = (s->filter == PVR_FILTER_NEAREST) ? 0 : 1;
            uint8_t wu = s->rtt ? 2 : s->addr_u, wv = s->rtt ? 2 : s->addr_v;
            TexParam *tp = (t < PARAM_IDS) ? &sParam[t] : NULL;
            static const GLint wrap[3] = { GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE };

            if (tp == NULL || tp->filt != filt)
            {
                GLint f = filt ? GL_LINEAR : GL_NEAREST;

                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
                if (tp)
                    tp->filt = filt;
            }
            if (tp == NULL || tp->wu != wu)
            {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap[wu]);
                if (tp)
                    tp->wu = wu;
            }
            if (tp == NULL || tp->wv != wv)
            {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap[wv]);
                if (tp)
                    tp->wv = wv;
            }
        }
    }
    (void)sApplyIdx;
}

static int sFrontToBack;            /* `ftb` in ssbx.ini: opaque batches drawn last-first, so the early depth test rejects
                                     * the layers hidden behind nearer ones (the Mali has no deferred hidden-surface removal) */

static void draw_batches(int li)
{
    uint32_t i, n = sBatchCount[li];

    for (i = 0; i < n; i++)
    {
        const XbBatch *b = &sBatches[li][(li == 0 && sFrontToBack) ? n - 1 - i : i];

        apply_state(&sStates[b->state]);
        glDrawArrays(GL_TRIANGLES, (GLint)b->first, (GLsizei)b->count);
    }
}

static int tri_cmp(const void *pa, const void *pb)
{
    const XbTri *a = (const XbTri *)pa, *b = (const XbTri *)pb;

    if (a->key < b->key)
        return -1;
    if (a->key > b->key)
        return 1;
    return a->order < b->order ? -1 : a->order > b->order ? 1 : 0;
}

static XbVert *sSorted;

/* sorted translucent triangles, far to near by each one's nearest point, ties in the order they came: the PVR's
 * per-pixel autosort, per triangle. Their vertices follow the opaque ones in the buffer. */
static void draw_translucent(uint32_t base)
{
    uint32_t start = 0, n;

    while (start < sTriCount)
    {
        const XbState *s = &sStates[sTris[start].state];

        n = 1;
        while (start + n < sTriCount && sTris[start + n].state == sTris[start].state)
            n++;
        apply_state(s);
        glDrawArrays(GL_TRIANGLES, (GLint)(base + start * 3), (GLsizei)(n * 3));
        start += n;
    }
}

static void bind_target(GLuint fbo, int w, int h)
{
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, w, h);
    gl_forget();
    sApplied = NULL;
}

static void blit_to_window(void)
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, sDispW, sDispH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glUseProgram(sBlitProg);
    glBindTexture(GL_TEXTURE_2D, sPicTex);
    glBindBuffer(GL_ARRAY_BUFFER, sBlitVbo);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (const void *)0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void fill_report(void)
{
    static uint64_t last;
    uint64_t now = arm_now_ms();

    if (last == 0)
        last = now;
    if (now - last < 10000)
        return;
    arm_log("fill: %u tris/10s, overdraw %.2f screens/10s (%.2f per frame), >=1/4 screen %u, >=1 screen %u, largest "
            "%.2f screens, clipped %u, skipped polys %u, tex %u MB\n",
            sFill.tris, sFill.area, sFill.area / 600.0,
            sFill.big, sFill.huge, (double)sFill.largest, sFill.clipped, sSkippedPolys, sTexBytes >> 20);
    buck_report();
    memset(&sFill, 0, sizeof(sFill));
    sSkippedPolys = 0;
    last = now;
}

int pvr_scene_finish(void)
{
    uint32_t total, i;
    float zc;
    GLuint vbo;

    if (!sSceneOpen)
        return -1;
    sSceneOpen = 0;
    if (!sGlOk)
    {
        struct timespec ts = { 0, 16666667 };

        nanosleep(&ts, NULL);
        sFrame++;
        xbox_maple_poll();
        arm_home_poll();
        arm_perf_tick();
        arm_frame_presented();
        return 0;
    }

    if (sPtRefApplied != sPtAlphaRef)
    {
        set_pt_ref();
        sPtRefApplied = sPtAlphaRef;
    }
    if (sSceneToTexture)
        bind_target(sRttFbo, sRttW, sRttH);
    else
        bind_target(sPicFbo, sPicW, sPicH);

    /* the background plane: the scene's colour at the Z clip depth */
    zc = depth_of(sZClip);
    glDepthMask(GL_TRUE);
    sGl.depth_write = 1;
    glClearColor(sBg[0], sBg[1], sBg[2], 1.0f);
    glClearDepthf(zc);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    /* every vertex of the scene, uploaded once: the opaque and punch-through ones, then the translucent ones in
     * their sorted order */
    if (sTriCount > 1)
        qsort(sTris, sTriCount, sizeof(XbTri), tri_cmp);
    for (i = 0; i < sTriCount; i++)
        memcpy(&sSorted[i * 3], &sTrVerts[sTris[i].first], 3 * sizeof(XbVert));
    total = sVertCount + sTriCount * 3;
    if (total > 0)
    {
        vbo = sVbo[sVboIdx];
        sVboIdx = (sVboIdx + 1) % 6;
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)total * (GLsizeiptr)sizeof(XbVert), NULL, GL_STREAM_DRAW);
        if (sVertCount)
            glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)sVertCount * (GLsizeiptr)sizeof(XbVert), sVerts);
        if (sTriCount)
            glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)sVertCount * (GLintptr)sizeof(XbVert),
                            (GLsizeiptr)sTriCount * 3 * (GLsizeiptr)sizeof(XbVert), sSorted);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glEnableVertexAttribArray(2);
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(XbVert), (const void *)0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(XbVert), (const void *)16);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(XbVert), (const void *)24);
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(XbVert), (const void *)28);

        glActiveTexture(GL_TEXTURE0);
        draw_batches(0);            /* opaque */
        draw_batches(1);            /* punch-through */
        draw_translucent(sVertCount);
    }

    if (!sSceneToTexture)
    {
        blit_to_window();
        arm_window_swap();
        xbox_maple_poll();
        arm_home_poll();
        arm_perf_tick();
        arm_frame_presented();
        sFrameTris = 0;
        fill_report();
    }
    sSceneToTexture = 0;

    if (sDropped)
    {
        static uint32_t told;

        if (told++ < 8)
            arm_log("pvr: scene over budget, %u primitives dropped\n", (unsigned)sDropped);
        sDropped = 0;
    }

    sFrame++;
    run_deferred();
    tex_housekeeping();
    xbox_maple_rumble_pump();
    return 0;
}

int pvr_wait_ready(void)
{
    /* The scene is drawn and flipped in pvr_scene_finish, which the display's vertical blank paces; there is never a
     * previous scene still in flight for the next one to wait on. */
    return 0;
}

int pvr_check_ready(void)
{
    return 0;
}

int pvr_wait_render_done(void)
{
    /* Texture memory here is CPU memory the GPU never reads (it reads the GL textures made from it), so a VRAM write
     * cannot race a render. */
    return 0;
}

/* ============================================================= init */

int pvr_init(const pvr_init_params_t *params)
{
    uint8_t *base;
    int i;

    (void)params;               /* bin sizes and vertex buffers are the TA's */
    if (sInited)
        return 0;

    /* texture memory: map 16 MB, use the part that is aligned to 8 MB */
    base = (uint8_t *)mmap(NULL, 2 * VRAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
    {
        arm_log("pvr: no address space for texture memory\n");
        return -1;
    }
    sVram = (uint8_t *)(((uintptr_t)base + VRAM_SIZE - 1) & ~(uintptr_t)(VRAM_SIZE - 1));
    vram_init_alloc();

    sVerts = (XbVert *)malloc(MAX_VERTS * sizeof(XbVert));
    sTrVerts = (XbVert *)malloc(MAX_VERTS * sizeof(XbVert));
    sSorted = (XbVert *)malloc(MAX_VERTS * sizeof(XbVert));
    sTris = (XbTri *)malloc((MAX_VERTS / 3) * sizeof(XbTri));
    sStates = (XbState *)malloc(MAX_STATES * sizeof(XbState));
    sBatches[0] = (XbBatch *)malloc(MAX_BATCHES * sizeof(XbBatch));
    sBatches[1] = (XbBatch *)malloc(MAX_BATCHES * sizeof(XbBatch));
    if (!sVerts || !sTrVerts || !sSorted || !sTris || !sStates || !sBatches[0] || !sBatches[1])
    {
        arm_log("pvr: no memory for the vertex and batch buffers\n");
        return -1;
    }

    if (arm_cfg_int("headless", 0))
    {
        arm_log("pvr: headless -- nothing is drawn\n");
        sInited = 1;
        return 0;
    }
    if (arm_window_open(&sDispW, &sDispH) != 0)
        return -1;

    sPicW = arm_cfg_int("renderwidth", SCR_W);
    sPicH = arm_cfg_int("renderheight", SCR_H);
    if (sPicW < 64 || sPicW > 2048 || sPicH < 64 || sPicH > 2048)
    {
        sPicW = SCR_W;
        sPicH = SCR_H;
    }
    sDepth16 = arm_cfg_int("depth16", 0);
    sRgb565 = arm_cfg_int("rgb565", 0);
    sCullFlip = arm_cfg_int("cullflip", 0);
    sFrontToBack = arm_cfg_int("ftb", 0);
    if (sFrontToBack)
        arm_log("pvr: opaque batches drawn front to back (ftb)\n");

    arm_log("pvr: GL %s | %s | %s\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER),
            (const char *)glGetString(GL_VENDOR));
    {
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);

        if (!sDepth16 && (ext == NULL || strstr(ext, "GL_OES_depth24") == NULL))
        {
            arm_log("pvr: no 24-bit depth; using 16\n");
            sDepth16 = 1;
        }
    }
    if (make_target(&sPicFbo, &sPicTex, &sPicDepth, sPicW, sPicH, sDepth16, sRgb565) < 0)
    {
        arm_log("pvr: the %dx%d picture target could not be made\n", sPicW, sPicH);
        return -1;
    }
    /* the stretch to the display is bilinear */
    glBindTexture(GL_TEXTURE_2D, sPicTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    glGenBuffers(6, sVbo);
    if (build_programs() < 0 || build_blit() < 0)
    {
        arm_log("pvr: the shaders could not be built\n");
        return -1;
    }
    sPtRefApplied = 0xFFFFFFFFu;
    for (i = 0; i < 2; i++)     /* a black first frame rather than whatever the boot left */
    {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, sDispW, sDispH);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        arm_window_swap();
    }
    sGlOk = 1;
    sInited = 1;
    arm_log("pvr: GLES2 up, display %dx%d, picture %dx%d (%s, %d-bit depth), %d programs, texture RAM at %p\n",
            sDispW, sDispH, sPicW, sPicH, sRgb565 ? "565" : "8888", sDepth16 ? 16 : 24, 68, (void *)sVram);
    return 0;
}

int pvr_init_defaults(void)
{
    return pvr_init(NULL);
}

int pvr_shutdown(void)
{
    return 0;
}

/* ===================================================== header compiler
 * KallistiOS's own (kernel/arch/dreamcast/hardware/pvr/pvr_prim.c), so the
 * words the port's headers carry are exactly the Dreamcast's. */

void pvr_poly_compile(pvr_poly_hdr_t *dst, const pvr_poly_cxt_t *src)
{
    uint32_t cmd, mode2, mode3;

    cmd = PVR_CMD_POLYHDR
        | FIELD_PREP(PVR_TA_CMD_TXRENABLE, (uint32_t)src->txr.enable)
        | FIELD_PREP(PVR_TA_CMD_TYPE, (uint32_t)src->list_type)
        | FIELD_PREP(PVR_TA_CMD_CLRFMT, (uint32_t)src->fmt.color)
        | FIELD_PREP(PVR_TA_CMD_SHADE, (uint32_t)src->gen.shading)
        | FIELD_PREP(PVR_TA_CMD_UVFMT, (uint32_t)src->fmt.uv)
        | FIELD_PREP(PVR_TA_CMD_USERCLIP, (uint32_t)src->gen.clip_mode)
        | FIELD_PREP(PVR_TA_CMD_MODIFIER, (uint32_t)src->fmt.modifier)
        | FIELD_PREP(PVR_TA_CMD_MODIFIERMODE, (uint32_t)src->gen.modifier_mode)
        | FIELD_PREP(PVR_TA_CMD_SPECULAR, (uint32_t)src->gen.specular);
    dst->cmd = cmd;

    dst->mode1 = FIELD_PREP(PVR_TA_PM1_DEPTHCMP, (uint32_t)src->depth.comparison)
        | FIELD_PREP(PVR_TA_PM1_CULLING, (uint32_t)src->gen.culling)
        | FIELD_PREP(PVR_TA_PM1_DEPTHWRITE, (uint32_t)src->depth.write)
        | FIELD_PREP(PVR_TA_PM1_TXRENABLE, (uint32_t)src->txr.enable);

    mode2 = FIELD_PREP(PVR_TA_PM2_SRCBLEND, (uint32_t)src->blend.src)
        | FIELD_PREP(PVR_TA_PM2_DSTBLEND, (uint32_t)src->blend.dst)
        | FIELD_PREP(PVR_TA_PM2_SRCENABLE, (uint32_t)src->blend.src_enable)
        | FIELD_PREP(PVR_TA_PM2_DSTENABLE, (uint32_t)src->blend.dst_enable)
        | FIELD_PREP(PVR_TA_PM2_FOG, (uint32_t)src->gen.fog_type)
        | FIELD_PREP(PVR_TA_PM2_CLAMP, (uint32_t)src->gen.color_clamp)
        | FIELD_PREP(PVR_TA_PM2_ALPHA, (uint32_t)src->gen.alpha);

    if (!src->txr.enable)
    {
        mode3 = 0;
    }
    else
    {
        mode2 |= FIELD_PREP(PVR_TA_PM2_TXRALPHA, (uint32_t)src->txr.alpha)
            | FIELD_PREP(PVR_TA_PM2_UVFLIP, (uint32_t)src->txr.uv_flip)
            | FIELD_PREP(PVR_TA_PM2_UVCLAMP, (uint32_t)src->txr.uv_clamp)
            | FIELD_PREP(PVR_TA_PM2_FILTER, (uint32_t)src->txr.filter)
            | FIELD_PREP(PVR_TA_PM2_MIPBIAS, (uint32_t)src->txr.mipmap_bias)
            | FIELD_PREP(PVR_TA_PM2_TXRENV, (uint32_t)src->txr.env)
            | FIELD_PREP(PVR_TA_PM2_USIZE, (uint32_t)(__builtin_ctz(src->txr.width) - 3))
            | FIELD_PREP(PVR_TA_PM2_VSIZE, (uint32_t)(__builtin_ctz(src->txr.height) - 3));
        mode3 = FIELD_PREP(PVR_TA_PM3_MIPMAP, (uint32_t)src->txr.mipmap)
            | (uint32_t)src->txr.format
            | to_pvr_txr_ptr(src->txr.base);
    }
    dst->mode2 = mode2;
    dst->mode3 = mode3;
    if (src->fmt.modifier && src->gen.modifier_mode)
    {
        dst->mode2_1 = mode2;
        dst->mode3_1 = mode3;
    }
}

void pvr_poly_cxt_col(pvr_poly_cxt_t *dst, pvr_list_t list)
{
    bool alpha;

    memset(dst, 0, sizeof(pvr_poly_cxt_t));
    dst->list_type = list;
    alpha = list > PVR_LIST_OP_MOD;
    dst->fmt.color = PVR_CLRFMT_ARGBPACKED;
    dst->fmt.uv = false;
    dst->gen.shading = true;
    dst->depth.comparison = PVR_DEPTHCMP_GREATER;
    dst->depth.write = PVR_DEPTHWRITE_ENABLE;
    dst->gen.culling = PVR_CULLING_CCW;
    dst->txr.enable = false;
    dst->gen.alpha = alpha;
    if (!alpha)
    {
        dst->blend.src = PVR_BLEND_ONE;
        dst->blend.dst = PVR_BLEND_ZERO;
    }
    else
    {
        dst->blend.src = PVR_BLEND_SRCALPHA;
        dst->blend.dst = PVR_BLEND_INVSRCALPHA;
    }
    dst->blend.src_enable = PVR_BLEND_DISABLE;
    dst->blend.dst_enable = PVR_BLEND_DISABLE;
    dst->gen.fog_type = PVR_FOG_DISABLE;
    dst->gen.color_clamp = false;
}

void pvr_poly_cxt_txr(pvr_poly_cxt_t *dst, pvr_list_t list,
                                 int textureformat, int tw, int th, pvr_ptr_t textureaddr,
                                 int filtering)
{
    bool alpha;

    memset(dst, 0, sizeof(pvr_poly_cxt_t));
    dst->list_type = list;
    alpha = list > PVR_LIST_OP_MOD;
    dst->fmt.color = PVR_CLRFMT_ARGBPACKED;
    dst->fmt.uv = false;
    dst->gen.shading = true;
    dst->depth.comparison = PVR_DEPTHCMP_GREATER;
    dst->depth.write = PVR_DEPTHWRITE_ENABLE;
    dst->gen.culling = PVR_CULLING_CCW;
    dst->txr.enable = true;
    dst->gen.alpha = alpha;
    dst->txr.alpha = false;
    if (!alpha)
    {
        dst->blend.src = PVR_BLEND_ONE;
        dst->blend.dst = PVR_BLEND_ZERO;
        dst->txr.env = PVR_TXRENV_MODULATE;
    }
    else
    {
        dst->blend.src = PVR_BLEND_SRCALPHA;
        dst->blend.dst = PVR_BLEND_INVSRCALPHA;
        dst->txr.env = PVR_TXRENV_MODULATEALPHA;
    }
    dst->blend.src_enable = PVR_BLEND_DISABLE;
    dst->blend.dst_enable = PVR_BLEND_DISABLE;
    dst->gen.fog_type = PVR_FOG_DISABLE;
    dst->gen.color_clamp = false;
    dst->txr.uv_flip = PVR_UVFLIP_NONE;
    dst->txr.uv_clamp = PVR_UVCLAMP_NONE;
    dst->txr.filter = (pvr_filter_mode_t)filtering;
    dst->txr.mipmap_bias = PVR_MIPBIAS_NORMAL;
    dst->txr.width = tw;
    dst->txr.height = th;
    dst->txr.base = textureaddr;
    dst->txr.format = textureformat;
}


/* ================================================= registers and misc */

void pvr_xbox_reg_write(uint32_t reg, uint32_t value)
{
    if (reg == PVR_PT_ALPHA_REF)
        sPtAlphaRef = value & 0xFF;
    else if (reg == PVR_TEXTURE_MODULO)
        sTxrStride = (value & 0x1F) * 32;
    else if (reg >= PVR_PALETTE_TABLE_BASE && reg < PVR_PALETTE_TABLE_BASE + 4 * 1024)
        pvr_set_pal_entry((reg - PVR_PALETTE_TABLE_BASE) / 4, value);
    /* every other register is the TA's or the display's, which the backend does not model */
}

uint32_t pvr_xbox_reg_read(uint32_t reg)
{
    if (reg == PVR_PT_ALPHA_REF)
        return sPtAlphaRef;
    if (reg == PVR_TEXTURE_MODULO)
        return sTxrStride / 32;
    if (reg >= PVR_PALETTE_TABLE_BASE && reg < PVR_PALETTE_TABLE_BASE + 4 * 1024)
        return sPal[(reg - PVR_PALETTE_TABLE_BASE) / 4];
    return 0;
}

void pvr_set_bg_color(float r, float g, float b)
{
    sBg[0] = clampf(r, 0.0f, 1.0f);
    sBg[1] = clampf(g, 0.0f, 1.0f);
    sBg[2] = clampf(b, 0.0f, 1.0f);
}

void pvr_set_zclip(float zc)
{
    sZClip = zc;
}

int pvr_get_vbl_count(void)
{
    return (int)sFrame;
}

int pvr_get_stats(pvr_stats_t *stat)
{
    if (!sInited || stat == NULL)
        return -1;
    memset(stat, 0, sizeof(*stat));
    stat->frame_count = sFrame;
    stat->vbl_count = sFrame;
    stat->vtx_buffer_used = sVertCount * sizeof(XbVert);
    stat->vtx_buffer_used_max = MAX_VERTS * sizeof(XbVert);
    stat->frame_rate = 60.0f;
    stat->enabled_list_mask = (1u << PVR_LIST_OP_POLY) | (1u << PVR_LIST_PT_POLY) | (1u << PVR_LIST_TR_POLY);
    return 0;
}

/* ================================================================ video */

void vid_set_mode(int dm, vid_pixel_mode_t pm)
{
    /* the display is opened by pvr_init; see dc/video.h */
    (void)dm;
    (void)pm;
}

void vid_waitvbl(void)
{
    /* the scene flip is what the vertical blank paces; a wait that is not a flip sleeps one retrace */
    struct timespec ts = { 0, 16666667 };

    nanosleep(&ts, NULL);
}

void vid_border_color(int r, int g, int b)
{
    (void)r;
    (void)g;
    (void)b;
}
