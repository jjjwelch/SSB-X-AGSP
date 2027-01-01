/* gpu_arm.c -- the picture as the game describes it: KallistiOS's PowerVR calls, taken down for the console's renderer (gpu_draw_arm.c).
 *
 * The Dreamcast port draws with pvr_prim: a polygon header (what to draw with) and vertices in screen pixels, z = 1/w, into an opaque, a
 * punch-through and a translucent list; its textures and palettes are in the PVR's memory. Nothing of the chip is played through here:
 *   a header     is looked up, by its four words, in a table of materials: read once, and again only when texture memory or a palette changed
 *   a vertex     goes straight into the picture's vertex buffer, once: the models (src/dc/fighter.c, most of a match) hand each of theirs over
 *                with gpu_vertex and their triangles by number, the rest comes as strips
 *   a triangle   turned away or off the screen isn't kept
 * Texture memory is an 8 MB buffer the game loads into, as before; a texture is made from it (pvr_texdecode.h) when a header first names it,
 * through the palette as it is then, and goes along with the picture that uses it.
 *
 * Depth. The port's z goes from 1e-10 (the wallpaper) to 1e4 (the border), more than a depth buffer holds; it is mapped straight in four pieces
 * (gGpuDepthZ). A triangle across an edge of them is cut there, so that depth stays exact inside each. */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/mman.h>
#include <GLES2/gl2.h>

#include <kos/dbglog.h>
#include <dc/pvr.h>
#include <dc/video.h>
#include <dc/sq.h>

#include "pvr_texdecode.h"
#include "tex_hd.h"
#include "arm_glue.h"
#include "gpu_arm.h"

void xbox_maple_rumble_pump(void);
void xbox_maple_poll(void);

#define SCR_W 640               /* the game's screen, which every vertex is in */
#define SCR_H 480

#define VRAM_SIZE   (8u * 1024u * 1024u)
#define VRAM_PAGE   4096u
#define VRAM_PAGES  (VRAM_SIZE / VRAM_PAGE)

struct GpuBuild gGpu;

static int sInited, sHeadless;
static uint32_t sFrame;
static uint32_t sStamp = 1;     /* counts whatever a material can depend on: texture memory, palettes, the stride, the picture in a texture */

static uint8_t *sVram;          /* 8 MB, 8 MB-aligned: KOS packs an address into a header as its offset */
static uint32_t sPageGen[VRAM_PAGES];
static uint32_t sGenCounter = 1;
static pthread_mutex_t sVramLock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t sPal[1024];
static int sPalFmt = PVR_PAL_ARGB1555;
static uint32_t sPtAlphaRef = 0xFF;     /* KOS's; dcpvr.h writes 0x80 */
static uint32_t sTxrStride;
static float sBg[3];
static float sZClip = 0.0001f;

static void *sRttAddr;                  /* the texture-memory address the picture in a texture is "at" */
static int sRttW, sRttH;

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
    __atomic_add_fetch(&sStamp, 1, __ATOMIC_RELAXED);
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

static void rtt_forget(const void *p)
{
    if (p != NULL && p == sRttAddr) { sRttAddr = NULL; sStamp++; }
}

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

/* sq_set32 on texture memory (kos_sys_arm.c) */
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

            static uint32_t tx[1024];

            for (x = 0; x < w && x < 1024; x++)
                tx[x] = TWIDOUT(x & mask, 0) + x / min * min * min;
            for (y = 0; y < h; y++)
            {
                uint32_t ty;

                yout = invert ? (h - 1) - y : y;
                ty = TWIDOUT(0, yout & mask) + yout / min * min * min;
                for (x = 0; x < w; x++)
                    vtex[tx[x] + ty] = pixels[y * w + x];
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
    if (sTxrStride != (uint32_t)texture_width) sStamp++;
    sTxrStride = (uint32_t)texture_width;
}

size_t pvr_txr_get_stride(void)
{
    return sTxrStride;
}

/* =============================================================== palettes */

void pvr_set_pal_format(pvr_palfmt_t fmt)
{
    if (sPalFmt != (int)fmt) sStamp++;
    sPalFmt = (int)fmt;
}

void pvr_set_pal_entry(uint32_t idx, uint32_t value)
{
    idx &= 1023;
    if (sPal[idx] == value) return;
    sPal[idx] = value;
    sStamp++;
}

/* ================================================================ textures */

#define TEX_SLOTS 4096
#define TEX_BYTES_MAX (72u * 1024u * 1024u)
#define TEX_KEEP 4                      /* pictures a texture outlives its last use by, at least: they may not be drawn yet */

typedef struct TexEntry
{
    uint32_t key_off, key_fmt, key_pal; /* where in texture memory; format and size; the palette it was made through */
    int32_t tex;                        /* its number for the drawing side, 0 none */
    uint32_t gen, bytes, last_used;
    uint8_t used;
} TexEntry;
static TexEntry sTex[TEX_SLOTS];
static uint32_t sTexBytes, sBadTexFmt, sTexMade;

/* numbers for textures; one that is let go of comes back when the pictures that may name it are done */
static int32_t sFreeTex[GPU_MAX_TEX];
static int sFreeN, sNextTex = 1;
typedef struct Gone { int32_t tex; uint32_t frame; } Gone;
static Gone sGone[GPU_MAX_TEX];
static uint32_t sGoneAt, sGoneN;

static void upload(int32_t tex, uint32_t w, uint32_t h, uint32_t fmt, uint32_t type, void *data)
{
    GpuFrame *f = gGpu.f;
    GpuUpload *u;

    if (f->nup == f->upMax)
    {
        GpuUpload *n = realloc(f->up, (f->upMax ? f->upMax * 2 : 256) * sizeof(*n));

        if (n == NULL) { free(data); return; }
        f->up = n;
        f->upMax = f->upMax ? f->upMax * 2 : 256;
    }
    u = &f->up[f->nup++];
    u->tex = tex; u->w = (uint16_t)w; u->h = (uint16_t)h; u->fmt = fmt; u->type = type; u->data = data; u->levels = u->keep = 0;
}

static void tex_release(int32_t t)
{
    if (t == 0 || sGoneN == GPU_MAX_TEX) return;
    sGone[(sGoneAt + sGoneN) % GPU_MAX_TEX] = (Gone){ t, sFrame };
    sGoneN++;
}

static void tex_gone(void)
{
    while (sGoneN > 0 && sFrame - sGone[sGoneAt].frame >= TEX_KEEP)
    {
        upload(sGone[sGoneAt].tex, 0, 0, 0, 0, NULL);
        sFreeTex[sFreeN++] = sGone[sGoneAt].tex;
        sGoneAt = (sGoneAt + 1) % GPU_MAX_TEX;
        sGoneN--;
    }
}

static inline uint16_t pal16(uint32_t v)
{
    switch (sPalFmt)
    {
        case PVR_PAL_RGB565:   return (uint16_t)v;
        case PVR_PAL_ARGB4444: return (uint16_t)((v << 4) | ((v >> 12) & 15));
        default:               return (uint16_t)((v << 1) | ((v >> 15) & 1));   /* ARGB1555 -> RGBA5551 */
    }
}

static int sHd, sTexLog;                /* how many finer pictures there are (tex_hd.h); ssbx.ini texlog */

/* a finer picture for the texels, by their own sum (tools/arm/hd_ssb.py); then that goes to the chip */
static int32_t finer(const uint8_t *texels, uint32_t w, uint32_t h, int pixfmt, uint32_t *bytes)
{
    const uint32_t *v = (const uint32_t *)texels;
    const int kind = pixfmt == PVR_PIXEL_MODE_ARGB1555 ? 1 : 2;
    uint32_t i, n = w * h / 2, sum = 2166136261u;
    GpuUpload *u;
    int32_t t;
    HdPic p;
    int there;

    for (i = 0; i < n; i++) sum = (sum ^ v[i]) * 16777619u;
    there = hd_find(sum, 0, 7, kind, &p);
    if (sTexLog) arm_log("tex: %08lX %d %lux%lu%s\n", (unsigned long)sum, kind, (unsigned long)w, (unsigned long)h, there ? " there" : "");
    if (!there || p.kind >= HD_ROW8) return 0;
    t = sFreeN > 0 ? sFreeTex[--sFreeN] : sNextTex < GPU_MAX_TEX ? sNextTex++ : 0;
    if (t == 0) return 0;
    i = gGpu.f->nup;
    upload(t, p.w, p.h, p.format, p.type, (void *)p.data);
    if (gGpu.f->nup == i) return 0;
    u = &gGpu.f->up[i];
    u->levels = p.levels;
    u->keep = 1;
    *bytes = p.bytes;
    sTexMade++;
    return t;
}

/* the texels a header names, as GL takes them; 0 for a format the port doesn't use (YUV, bump, VQ paletted or mipmapped) */
static int32_t tex_build(uint32_t off, uint32_t w, uint32_t h, uint32_t m3, uint32_t *bytes)
{
    static uint8_t *lin;
    static size_t linSize;
    const int pixfmt = (int)((m3 >> 27) & 7);
    const uint32_t n = w * h;
    uint32_t i, first = 0, colours = 0;
    uint32_t fmt, type;
    void *out;
    int32_t t;

    *bytes = 0;
    if ((size_t)n * 2 > linSize)
    {
        free(lin);
        lin = malloc((size_t)n * 2);
        linSize = lin ? (size_t)n * 2 : 0;
        if (!lin) return 0;
    }
    if (pvr_td_decode(sVram + off, w, h, m3, sTxrStride, VRAM_SIZE - off, lin) == 0)
    {
        if (sBadTexFmt++ < 4)
            arm_log("gpu: texture at %06lx (mode3 %08lx, %lux%lu) is not drawn\n", (unsigned long)off, (unsigned long)m3, (unsigned long)w, (unsigned long)h);
        return 0;
    }
    if (pixfmt == PVR_PIXEL_MODE_PAL_4BPP) { colours = 16; first = ((m3 >> 21) & 63) * 16; }
    else if (pixfmt == PVR_PIXEL_MODE_PAL_8BPP) { colours = 256; first = ((m3 >> 25) & 3) * 256; }
    if ((sHd || sTexLog) && !colours && (pixfmt == PVR_PIXEL_MODE_ARGB1555 || pixfmt == PVR_PIXEL_MODE_ARGB4444) && (t = finer(lin, w, h, pixfmt, bytes)) != 0) return t;
    *bytes = n * (colours && sPalFmt == PVR_PAL_ARGB8888 ? 4 : 2);
    out = malloc(*bytes);
    if (!out) return 0;
    if (colours && sPalFmt == PVR_PAL_ARGB8888)
    {
        uint32_t lut[256], *o = out;

        for (i = 0; i < colours; i++)
        {
            const uint32_t v = sPal[(first + i) & 1023];

            lut[i] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16);
        }
        for (i = 0; i < n; i++) o[i] = lut[lin[i]];
        fmt = GL_RGBA; type = GL_UNSIGNED_BYTE;
    }
    else if (colours)
    {
        uint16_t lut[256], *o = out;

        for (i = 0; i < colours; i++) lut[i] = pal16(sPal[(first + i) & 1023]);
        for (i = 0; i < n; i++) o[i] = lut[lin[i]];
        fmt = sPalFmt == PVR_PAL_RGB565 ? GL_RGB : GL_RGBA;
        type = sPalFmt == PVR_PAL_RGB565 ? GL_UNSIGNED_SHORT_5_6_5 : sPalFmt == PVR_PAL_ARGB4444 ? GL_UNSIGNED_SHORT_4_4_4_4 : GL_UNSIGNED_SHORT_5_5_5_1;
    }
    else
    {
        const uint16_t *s = (const uint16_t *)lin;
        uint16_t *o = out;

        fmt = GL_RGBA;
        if (pixfmt == PVR_PIXEL_MODE_ARGB1555) { for (i = 0; i < n; i++) o[i] = (uint16_t)((s[i] << 1) | (s[i] >> 15)); type = GL_UNSIGNED_SHORT_5_5_5_1; }
        else if (pixfmt == PVR_PIXEL_MODE_ARGB4444) { for (i = 0; i < n; i++) o[i] = (uint16_t)((s[i] << 4) | (s[i] >> 12)); type = GL_UNSIGNED_SHORT_4_4_4_4; }
        else { memcpy(o, s, (size_t)n * 2); fmt = GL_RGB; type = GL_UNSIGNED_SHORT_5_6_5; }
    }
    t = sFreeN > 0 ? sFreeTex[--sFreeN] : sNextTex < GPU_MAX_TEX ? sNextTex++ : 0;
    if (t == 0) { free(out); return 0; }
    upload(t, w, h, fmt, type, out);
    sTexMade++;
    return t;
}

/* The palette a header names, as a hash of its entries (and the palette format). */
static uint32_t pal_hash(uint32_t m3, int pixfmt)
{
    uint32_t first, n, i, h = 2166136261u ^ (uint32_t)sPalFmt;

    if (pixfmt == PVR_PIXEL_MODE_PAL_4BPP) { first = ((m3 >> 21) & 63) * 16; n = 16; }
    else if (pixfmt == PVR_PIXEL_MODE_PAL_8BPP) { first = ((m3 >> 25) & 3) * 256; n = 256; }
    else return 0;
    for (i = 0; i < n; i++)
        h = (h ^ sPal[(first + i) & 1023]) * 16777619u;
    return h | 1;
}

/* The texture a header names, as texture memory and the palettes are now. */
static TexEntry *tex_lookup(uint32_t m2, uint32_t m3)
{
    uint32_t off = (m3 & 0x1FFFFF) << 3;
    uint32_t w = 8u << ((m2 >> 3) & 7), h = 8u << (m2 & 7);
    uint32_t fbits = ((m3 >> 25) & 0x7F) | ((m2 & 0x3F) << 16);
    uint32_t pal = pal_hash(m3, (int)((m3 >> 27) & 7));
    uint32_t slot, i, gen;
    TexEntry *e = NULL, *dead = NULL;

    /* a strided texture's rows depend on the stride register */
    if (((m3 >> 26) & 1) && ((m3 >> 25) & 1) && !pal)
        fbits ^= sTxrStride << 23;
    slot = off * 2654435761u ^ fbits * 2246822519u ^ pal * 3266489917u;
    slot = (slot ^ (slot >> 15)) & (TEX_SLOTS - 1);
    pthread_mutex_lock(&sVramLock);
    gen = vram_gen(off, pvr_td_bytes(w, h, m3));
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
            dead = c;               /* its slot is free to take, once the chain is read to its end */
    }
    if (e == NULL)
        e = dead;
    if (e == NULL)
        return NULL;                /* table full; the next sweep frees room */
    e->last_used = sFrame;
    if (e->used && e->tex != 0 && e->key_off == off && e->key_fmt == fbits && e->key_pal == pal && e->gen == gen)
        return e;
    if (e->used && e->tex != 0)
    {
        tex_release(e->tex);
        sTexBytes -= e->bytes;
    }
    e->used = 1;
    e->key_off = off;
    e->key_fmt = fbits;
    e->key_pal = pal;
    e->gen = gen;
    e->tex = tex_build(off, w, h, m3, &e->bytes);
    sTexBytes += e->bytes;
    return e;
}

/* Let go of textures no header has named for `age` pictures. */
static void tex_sweep(uint32_t age)
{
    uint32_t i;

    for (i = 0; i < TEX_SLOTS; i++)
    {
        TexEntry *e = &sTex[i];

        if (e->used && e->tex != 0 && sFrame - e->last_used > age)
        {
            tex_release(e->tex);
            sTexBytes -= e->bytes;
            e->tex = 0;
            e->bytes = 0;
            e->gen = 0xFFFFFFFF;
            sStamp++;
        }
    }
}

/* ================================================================ materials */

#define HDR_SLOTS 2048
typedef struct Hdr
{
    uint32_t w[4], list, stamp;
    TexEntry *e;
    uint32_t frame;                     /* the picture `mi` is of */
    uint16_t mi;
    uint8_t used, nothing;
    GpuMat m;
} Hdr;
static Hdr sHdr[HDR_SLOTS];
static uint32_t sHdrN;

static int sList = -1;                  /* 0 opaque, 1 punch-through, 2 translucent, -1 none is open */
int gGpuGhost;
static uint16_t sSeg;                   /* counts the places in the opaque lists that drawing can't be moved across */
static int sSegHeld;                    /* the last triangles had to keep their place */

static void hdr_read(Hdr *h)
{
    const uint32_t cmd = h->w[0], m1 = h->w[1], m2 = h->w[2], m3 = h->w[3];
    GpuMat *m = &h->m;

    memset(m, 0, sizeof(*m));
    h->e = NULL;
    h->nothing = 0;
    m->list = (uint8_t)(h->list & 3);
    m->tex = m->tex2 = -1;
    m->cmp = (uint8_t)((m1 >> 29) & 7);
    m->cull = (uint8_t)((m1 >> 27) & 3);
    m->write = (uint8_t)!((m1 >> 26) & 1);
    m->src = (uint8_t)((m2 >> 29) & 7);
    m->dst = (uint8_t)((m2 >> 26) & 7);
    m->alpha = (uint8_t)((m2 >> 20) & 1);
    m->offset = 0;
    m->us = m->vs = 1.0f;
    if ((m2 >> 24) & 3) { h->nothing = 1; return; }     /* the PVR's second picture: its one use is gpu_crossfade's now */
    if ((cmd & 8) && (m1 & (1u << 25)))
    {
        const uint32_t off = (m3 & 0x1FFFFF) << 3, clamp = (m2 >> 15) & 3, flip = (m2 >> 17) & 3;

        m->textured = 1;
        m->env = (uint8_t)((m2 >> 6) & 3);
        m->ignore = (uint8_t)((m2 >> 19) & 1);
        m->filter = ((m2 >> 13) & 3) != PVR_FILTER_NEAREST;
        m->offset = (uint8_t)((cmd >> 2) & 1);
        if (sRttAddr != NULL && off == (uint32_t)((uint8_t *)sRttAddr - sVram) && ((m3 >> 26) & 1))
        {
            m->rtt = 1;                 /* the picture drawn into a texture: its size isn't the header's */
            m->tex = 0;
            m->us = (float)(8u << ((m2 >> 3) & 7)) / (float)sRttW;
            m->vs = (float)(8u << (m2 & 7)) / (float)sRttH;
        }
        else
        {
            h->e = tex_lookup(m2, m3);
            m->wu = (clamp & 2) ? 2 : (flip & 2) ? 1 : 0;
            m->wv = (clamp & 1) ? 2 : (flip & 1) ? 1 : 0;
            if (h->e && h->e->tex) m->tex = h->e->tex;
            else { m->textured = m->offset = 0; h->e = NULL; }  /* drawn in its vertex colours, as a fallback */
        }
    }
    /* The PVR sorts the translucent list by itself and compares its depths "nearer or equal", whatever the header asks for: the second layer of
     * a cross-fade is at exactly the first one's depth. */
    if (m->list == 2 && m->cmp == 4) m->cmp = 6;
    if (h->list & 4) m->write = 0;
    m->loose = m->list < 2 && m->write && (m->cmp == 4 || m->cmp == 6) && m->src == 1 && m->dst == 0;
    /* drawn over whatever is there, and nothing over it: the border */
}

static void mat_use(const GpuMat *m)
{
    GpuFrame *f = gGpu.f;
    uint32_t i = f->nmat;

    if (i >= GPU_MAX_MATS) { gGpu.m = NULL; gGpu.dropped++; return; }
    f->mat[i] = *m;
    f->mat[i].colAnd = 0xFFFFFFFFu;
    f->mat[i].ofsOr = 0;
    f->nmat = i + 1;
    gGpu.m = &f->mat[i];
    gGpu.mi = (uint16_t)i;
}

static Hdr *hdr_find(const uint32_t *w)
{
    const uint32_t list = (uint32_t)sList | (sList == 2 && gGpuGhost ? 4 : 0);
    uint32_t k = (w[0] ^ w[1] * 31) * 2654435761u ^ w[2] * 2246822519u ^ w[3] * 3266489917u ^ list * 668265263u, stamp = __atomic_load_n(&sStamp, __ATOMIC_RELAXED);
    Hdr *h;

    for (k = (k ^ k >> 15) & (HDR_SLOTS - 1);; k = (k + 1) & (HDR_SLOTS - 1))
    {
        h = &sHdr[k];
        if (!h->used || (h->w[3] == w[3] && h->w[2] == w[2] && h->w[1] == w[1] && h->w[0] == w[0] && h->list == list)) break;
    }
    if (!h->used)
    {
        if (sHdrN > HDR_SLOTS * 3 / 4) { memset(sHdr, 0, sizeof(sHdr)); sHdrN = 0; }        /* scenes on end: start again */
        sHdrN++;
        h->used = 1;
        memcpy(h->w, w, 16);
        h->list = list;
        h->stamp = stamp - 1;
        h->frame = sFrame - 1;
    }
    if (h->stamp != stamp)
    {
        const GpuMat was = h->m;

        hdr_read(h);
        h->stamp = stamp;
        if (memcmp(&was, &h->m, sizeof(was)) != 0) h->frame = sFrame - 1;
    }
    if (h->e) h->e->last_used = sFrame;
    return h;
}

void gpu_material(const uint32_t *hdr)
{
    Hdr *h;

    if (sList < 0 || gGpu.f == NULL) { gGpu.m = NULL; return; }
    h = hdr_find(hdr);
    if (h->nothing) { gGpu.m = NULL; return; }
    if (h->frame == sFrame) { gGpu.mi = h->mi; gGpu.m = &gGpu.f->mat[h->mi]; return; }
    mat_use(&h->m);
    if (gGpu.m) { h->mi = gGpu.mi; h->frame = sFrame; }
}

void gpu_crossfade(const uint32_t *hdrB, float lf, float du, float dv)
{
    const Hdr *b;
    GpuMat m;

    if (gGpu.m == NULL || !gGpu.m->textured || gGpu.m->rtt) return;
    m = *gGpu.m;
    b = hdr_find(hdrB);
    if (b->nothing || !b->m.textured || b->m.rtt) return;
    m.tex2 = b->m.tex;
    m.lf = lf; m.du = du; m.dv = dv;
    mat_use(&m);
}

/* =============================================================== triangles */

const float gGpuDepthZ[5] = { 0.0f, 3.3e-5f, 0.05f, 8.0f, 1.0e4f };
/* depth 0, 0.10, 0.60, 0.95 and 1 there; as -1..1: A + B z in each piece */
#define DA(d0, d1, z0, z1) (float)(2.0 * ((d0) - (z0) * ((d1) - (d0)) / ((z1) - (z0))) - 1.0)
#define DB(d0, d1, z0, z1) (float)(2.0 * ((d1) - (d0)) / ((z1) - (z0)))
const float gGpuDepthA[4] = { DA(0.0, 0.10, 0.0, 3.3e-5), DA(0.10, 0.60, 3.3e-5, 0.05), DA(0.60, 0.95, 0.05, 8.0), DA(0.95, 1.0, 8.0, 1.0e4) };
const float gGpuDepthB[4] = { DB(0.0, 0.10, 0.0, 3.3e-5), DB(0.10, 0.60, 3.3e-5, 0.05), DB(0.60, 0.95, 0.05, 8.0), DB(0.95, 1.0, 8.0, 1.0e4) };

static uint32_t sTris;
static float sWhole;                    /* the nearest z of the triangle that pieces are being cut from; 0 none is */

static unsigned on_edge(unsigned a, unsigned b, float t)    /* the point t of the way along a..b, a line on the screen */
{
    const GpuAux p = gGpu.aux[a], q = gGpu.aux[b];
    const GpuVtx s = gGpu.f->v[a], e = gGpu.f->v[b];
    /* 1/w is straight on the screen; what goes with the texture is straight in space */
    const float z = p.z + (q.z - p.z) * t, k = t * q.z / z;
    uint32_t col = 0, ofs = 0;
    int i;

    for (i = 0; i < 32; i += 8)
    {
        const float c0 = (float)(s.col >> i & 255), c1 = (float)(e.col >> i & 255), o0 = (float)(s.ofs >> i & 255), o1 = (float)(e.ofs >> i & 255);

        col |= (uint32_t)(c0 + (c1 - c0) * k + 0.5f) << i;
        ofs |= (uint32_t)(o0 + (o1 - o0) * k + 0.5f) << i;
    }
    return gpu_vertex(p.sx + (q.sx - p.sx) * t, p.sy + (q.sy - p.sy) * t, z, (s.u + (e.u - s.u) * k) / gGpu.m->us, (s.v + (e.v - s.v) * k) / gGpu.m->vs, col, ofs,
                      s.w == 1.0f && e.w == 1.0f && p.z == q.z);
}

static float nearest(unsigned a, unsigned b, unsigned c)
{
    const float x = gGpu.aux[a].z, y = gGpu.aux[b].z, z = gGpu.aux[c].z;

    return x > y ? (x > z ? x : z) : y > z ? y : z;
}

/* One that reaches more than a screen's width past the screen's edge is cut there first: depth over a triangle many screens large isn't exact */
static void tri_guard(unsigned a, unsigned b, unsigned c, float w, float h)
{
    unsigned p[10] = { a, b, c }, o[10];
    int n = 3, m, side, i;

    if (gGpu.f->nv + 32 > GPU_MAX_VERTS) { gGpu.dropped++; return; }
    for (side = 0; side < 4 && n >= 3; side++)
    {
        for (m = i = 0; i < n; i++)
        {
            const unsigned v = p[i], u = p[(i + 1) % n];
            const float size = side < 2 ? w : h, cv = side < 2 ? gGpu.aux[v].sx : gGpu.aux[v].sy, cu = side < 2 ? gGpu.aux[u].sx : gGpu.aux[u].sy;
            const float dv = side & 1 ? 2.0f * size - cv : cv + size, du = side & 1 ? 2.0f * size - cu : cu + size;     /* >= 0: this side of the cut */

            if (dv >= 0.0f) o[m++] = v;
            if ((dv >= 0.0f) != (du >= 0.0f))
            {
                const unsigned x = on_edge(v, u, dv / (dv - du));

                /* (exactly there, or the next look would cut it again) */
                if (side < 2) gGpu.aux[x].sx = side & 1 ? 2.0f * size : -size;
                else gGpu.aux[x].sy = side & 1 ? 2.0f * size : -size;
                o[m++] = x;
            }
        }
        memcpy(p, o, sizeof(p));
        n = m;
    }
    {
        const float was = sWhole;

        if (was == 0.0f) sWhole = nearest(a, b, c);
        for (i = 1; i + 1 < n; i++) gpu_tri_out(p[0], p[i], p[i + 1]);
        sWhole = was;
    }
}

void gpu_tri_out(unsigned a, unsigned b, unsigned c)
{
    GpuFrame *f = gGpu.f;
    const GpuMat *m = gGpu.m;
    const GpuAux *p = &gGpu.aux[a], *q = &gGpu.aux[b], *r = &gGpu.aux[c];
    const float w = f->toTexture ? (float)f->rttW : (float)SCR_W, h = f->toTexture ? (float)f->rttH : (float)SCR_H;
    float z = p->z > q->z ? p->z : q->z, area;

    if (r->z > z) z = r->z;
    if ((p->sx < 0.0f && q->sx < 0.0f && r->sx < 0.0f) || (p->sy < 0.0f && q->sy < 0.0f && r->sy < 0.0f) ||
        (p->sx > w && q->sx > w && r->sx > w) || (p->sy > h && q->sy > h && r->sy > h)) return;
    area = (q->sx - p->sx) * (r->sy - p->sy) - (r->sx - p->sx) * (q->sy - p->sy);       /* y down: > 0 is clockwise on the screen */
    if (area == 0.0f || (m->cull == PVR_CULLING_CCW && area < 0.0f) || (m->cull == PVR_CULLING_CW && area > 0.0f)) return;
#define FAR_OUT(v) ((v)->sx < -w || (v)->sx > 2.0f * w || (v)->sy < -h || (v)->sy > 2.0f * h)
    if (__builtin_expect(FAR_OUT(p) || FAR_OUT(q) || FAR_OUT(r), 0)) { tri_guard(a, b, c, w, h); return; }
    sTris++;
    if (m->list == 2)
    {
        GpuTri *t = &f->tri[f->ntri];

        if (f->ntri >= GPU_MAX_TRIS) { gGpu.dropped++; return; }
        t->key = sWhole > 0.0f ? sWhole : z; t->mat = gGpu.mi; t->i[0] = (uint16_t)a; t->i[1] = (uint16_t)b; t->i[2] = (uint16_t)c;
        f->ntri++;
        return;
    }
    {
        GpuRun *u = &f->run[f->nrun];
        uint16_t *o = &f->idx[f->ni];

        if (f->ni + 3 > GPU_MAX_IDX) { gGpu.dropped++; return; }
        if (f->nrun == 0 || u[-1].mat != gGpu.mi || u[-1].seg != sSeg)
        {
            if (f->nrun >= GPU_MAX_RUNS) { gGpu.dropped++; return; }
            /* one that isn't settled by depth alone: what came before is drawn before it, what comes after, after */
            if (!m->loose || sSegHeld) { sSeg++; sSegHeld = !m->loose; }
            u->first = f->ni; u->count = 0; u->mat = gGpu.mi; u->seg = sSeg; u->z = z;
            f->nrun++;
            u++;
        }
        o[0] = (uint16_t)a; o[1] = (uint16_t)b; o[2] = (uint16_t)c;
        f->ni += 3;
        u[-1].count += 3;
        if (z > u[-1].z) u[-1].z = z;
    }
}

static unsigned between(unsigned a, unsigned b, float z)        /* where the depth is z */
{
    const unsigned n = on_edge(a, b, (z - gGpu.aux[a].z) / (gGpu.aux[b].z - gGpu.aux[a].z));

    gGpu.aux[n].z = z;
    return n;
}

void gpu_tri_cut(unsigned a, unsigned b, unsigned c)
{
    unsigned p[8] = { a, b, c }, n = 3, i, s;

    if (gGpu.f->nv + 64 > GPU_MAX_VERTS) { gGpu.dropped++; return; }
    sWhole = nearest(a, b, c);
    for (s = 0; s < 4 && n >= 3; s++)           /* the part of it in each piece of the depth map */
    {
        unsigned lo[8], hi[8], nl = 0, nh = 0;
        const float edge = gGpuDepthZ[s + 1];

        for (i = 0; i < n; i++)
        {
            const unsigned v = p[i], w = p[(i + 1) % n];
            const float zv = gGpu.aux[v].z, zw = gGpu.aux[w].z;

            if (zv <= edge) lo[nl++] = v;
            else hi[nh++] = v;
            if (s < 3 && (zv <= edge) != (zw <= edge) && nl < 7 && nh < 7)
            {
                /* the same point once for either side: the depth map is read by the piece it is in */
                unsigned x = between(v, w, edge), y = between(v, w, edge);
                GpuVtx *o = &gGpu.f->v[y];

                gGpu.aux[x].seg = s;
                gGpu.f->v[x].z = gGpuDepthA[s] * gGpu.f->v[x].w + gGpuDepthB[s];
                gGpu.aux[y].seg = s + 1;
                o->z = gGpuDepthA[s + 1] * o->w + gGpuDepthB[s + 1];
                lo[nl++] = x;
                hi[nh++] = y;
            }
        }
        for (i = 1; i + 1 < nl; i++) gpu_tri_out(lo[0], lo[i], lo[i + 1]);
        memcpy(p, hi, sizeof(hi));
        n = nh;
    }
    sWhole = 0.0f;
}

/* ================================================================ pvr_prim */

#define STRIP 64
static pvr_vertex_t sStrip[STRIP];
static int sStripN, sUv16, sFlatShade;

static void strip_out(void)
{
    unsigned v[STRIP];
    int i, flat = 1;
    const int n = sStripN;

    if (n >= 3 && gGpu.m != NULL && gGpu.f->nv + STRIP * 3 < GPU_MAX_VERTS)
    {
        for (i = 1; i < n; i++) if (sStrip[i].z != sStrip[0].z) flat = 0;
        for (i = 0; i < n; i++)
        {
            const pvr_vertex_t *p = &sStrip[i];
            float tu = p->u, tv = p->v;

            if (sUv16)
            {
                union { float f; uint32_t i; } x, y;

                x.i = p->argb0 & 0xFFFF0000u;
                y.i = p->argb0 << 16;
                tu = x.f;
                tv = y.f;
            }
            v[i] = gpu_vertex(p->x, p->y, p->z, tu, tv, p->argb, p->oargb, flat);
        }
        for (i = 2; i < n; i++)
        {
            unsigned a = v[i - 2], b = v[i - 1], c = v[i];

            if (sFlatShade)             /* the last vertex colours the triangle */
            {
                const pvr_vertex_t *p = &sStrip[i - 2], *q = &sStrip[i - 1], *l = &sStrip[i];

                a = gpu_vertex(p->x, p->y, p->z, p->u, p->v, l->argb, l->oargb, flat);
                b = gpu_vertex(q->x, q->y, q->z, q->u, q->v, l->argb, l->oargb, flat);
            }
            if (i & 1) gpu_tri(b, a, c);
            else gpu_tri(a, b, c);
        }
    }
    sStripN = 0;
}

int pvr_prim(const void *data, size_t size)
{
    const uint32_t *w = (const uint32_t *)data;

    if (gGpu.f == NULL || sList < 0)
        return -1;
    for (; size >= 32; size -= 32, w += 8)
    {
        switch (w[0] >> 29)
        {
            case 7:                     /* a vertex */
                if (sStripN == STRIP)   /* (longer than any the port has) */
                {
                    const pvr_vertex_t p = sStrip[STRIP - 2], q = sStrip[STRIP - 1];

                    strip_out();
                    sStrip[0] = p;
                    sStrip[1] = q;
                    sStripN = 2;
                }
                sStrip[sStripN++] = *(const pvr_vertex_t *)w;
                if (w[0] & 0x10000000u) strip_out();
                break;
            case 4:                     /* a polygon header */
            case 5:
                sStripN = 0;
                sUv16 = (int)(w[0] & 1);
                sFlatShade = !((w[0] >> 1) & 1);
                gpu_material(w);
                break;
            default:
                sStripN = 0;
                break;
        }
    }
    return 0;
}

/* ============================================================= the picture */

static uint32_t sTicks;                 /* the game's steps since the last picture (taskman.c) */
void arm_game_step(void) { sTicks++; }

static void scene_begin(int toTexture, int w, int h)
{
    GpuFrame *f;

    gGpu.f = NULL;
    if (!sInited) return;
    sFrame++;                           /* (materials and textures are dated by it) */
    f = gpu_frame_get();
    gGpu.f = f;
    f->toTexture = toTexture;
    f->rttW = w;
    f->rttH = h;
    f->ticks = 0;
    memset(f->crop, 0, sizeof(f->crop));
    gGpu.kx = 2.0f / (float)(toTexture ? w : SCR_W);
    gGpu.ky = 2.0f / (float)(toTexture ? h : SCR_H);
    gGpu.oy = 1.0f;
    if (toTexture) { gGpu.ky = -gGpu.ky; gGpu.oy = -1.0f; }     /* its first row is the top one */
    gGpu.m = NULL;
    sSeg = 0;
    sSegHeld = 0;
    sStripN = 0;
    sList = -1;
    tex_gone();
}

/* The game leaves ten of the N64's pixels black on every side, for the televisions of its time. What is seen, x0..x1 and y0..y1 of 640x480, fills the
 * screen here (ssbx.ini border 1: as it was). 1: nothing is left to blacken. */
int gpu_border(float x0, float y0, float x1, float y1)
{
    static int keep = -1;
    float *c;
    int i, left = 0;

    if (keep < 0) keep = arm_cfg_int("border", 0);
    if (keep || gGpu.f == NULL || gGpu.f->toTexture) return 0;
    c = gGpu.f->crop;
    c[0] = x0; c[1] = y0; c[2] = SCR_W - x1; c[3] = SCR_H - y1;
    for (i = 0; i < 4; i++)
    {
        if (c[i] < 0.0f) c[i] = 0.0f;
        if (c[i] > 20.5f) { c[i] = 20.0f; left = 1; }
    }
    return !left;
}

void pvr_scene_begin(void) { scene_begin(0, 0, 0); }

int pvr_scene_begin_rtt(pvr_ptr_t txr, uint32_t render_w, uint32_t render_h, uint32_t stride_px)
{
    if (!txr || render_w == 0 || render_h == 0 || stride_px < render_w || (stride_px & 3) || !sInited)
        return -1;
    if (sHeadless) return -1;
    sRttAddr = txr;
    sRttW = (int)render_w;
    sRttH = (int)render_h;
    sStamp++;
    scene_begin(1, sRttW, sRttH);
    return 0;
}

int pvr_list_begin(pvr_list_t list)
{
    if (gGpu.f == NULL)
        return -1;
    sList = list == PVR_LIST_PT_POLY ? 1 : (list == PVR_LIST_TR_POLY || list == PVR_LIST_TR_MOD) ? 2 : 0;
    gGpu.m = NULL;
    sStripN = 0;
    return 0;
}

int pvr_list_finish(void)
{
    sList = -1;
    gGpu.m = NULL;
    sStripN = 0;
    return 0;
}

static void perf(void)
{
    static uint64_t last;
    static uint32_t n, verts, mats;
    const uint64_t now = arm_now_ms();
    extern void gpu_perf(double *, double *, double *, unsigned *);
    extern uint32_t gArmSkipped;
    double d, s, w;
    unsigned made;

    n++; verts += gGpu.f->nv; mats += gGpu.f->nmat;
    if (last == 0) last = now;
    if (now - last < 10000) return;
    gpu_perf(&d, &s, &w, &made);
    arm_log("gpu: a picture: %u triangles, %u vertices, %u materials; drawing %.1f ms, showing %.1f ms, the game waited %.1f ms; %u steps without a picture; %u textures made, %u KB held%s\n",
            (unsigned)(sTris / n), (unsigned)(verts / n), (unsigned)(mats / n), d, s, w, (unsigned)gArmSkipped, (unsigned)sTexMade, (unsigned)(sTexBytes >> 10), gGpu.dropped ? "; PARTS LEFT OUT" : "");
    last = now; n = verts = mats = sTris = sTexMade = gArmSkipped = gGpu.dropped = 0;
}

int pvr_scene_finish(void)
{
    GpuFrame *f = gGpu.f;

    if (f == NULL)
        return -1;
    f->bg[0] = sBg[0]; f->bg[1] = sBg[1]; f->bg[2] = sBg[2];
    {
        const float z = sZClip;
        const int s = (z > gGpuDepthZ[1]) + (z > gGpuDepthZ[2]) + (z > gGpuDepthZ[3]);

        f->clearz = (gGpuDepthA[s] + gGpuDepthB[s] * z) * 0.5f + 0.5f;
    }
    f->ptref = ((float)sPtAlphaRef - 0.5f) / 255.0f;    /* the PVR draws alpha >= ref */
    if (!f->toTexture) { f->ticks = sTicks ? sTicks : 1; sTicks = 0; perf(); }
    gGpu.f = NULL;
    gGpu.m = NULL;
    if (sHeadless)
    {
        struct timespec ts = { 0, 16666667 };
        uint32_t i;

        for (i = 0; i < f->nup; i++) free(f->up[i].data);
        f->nup = 0;
        nanosleep(&ts, NULL);
        arm_frame_presented();
    }
    else
    {
        const int shown = !f->toTexture;

        gpu_frame_put(f);
        if (shown) gpu_frame_wait();
    }
    xbox_maple_poll();
    arm_home_poll();
    arm_perf_tick();
    if ((sFrame & 127) == 0)
        tex_sweep(600);
    if (sTexBytes > TEX_BYTES_MAX)
    {
        tex_sweep(30);
        if (sTexBytes > TEX_BYTES_MAX)
            tex_sweep(TEX_KEEP);
    }
    xbox_maple_rumble_pump();
    return 0;
}

int pvr_wait_ready(void) { return 0; }  /* the pictures wait for each other in gpu_frame_get */
int pvr_check_ready(void) { return 0; }
int pvr_wait_render_done(void) { return 0; }    /* texture memory is only read here, on the game's thread */

/* ============================================================= init */

int pvr_init(const pvr_init_params_t *params)
{
    uint8_t *base;

    (void)params;
    if (sInited)
        return 0;
    base = (uint8_t *)mmap(NULL, 2 * VRAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return -1;
    sVram = (uint8_t *)(((uintptr_t)base + VRAM_SIZE - 1) & ~(uintptr_t)(VRAM_SIZE - 1));
    vram_init_alloc();
    gGpu.aux = (GpuAux *)malloc(GPU_MAX_VERTS * sizeof(GpuAux));
    if (!gGpu.aux)
        return -1;
    sHeadless = arm_cfg_int("headless", 0);
    sTexLog = arm_cfg_int("texlog", 0);
    if (arm_cfg_int("hdtextures", 1) && (sHd = hd_open("ssbhd.dat")) != 0) arm_log("hd: %d finer pictures\n", sHd);
    if (gpu_draw_start() != 0)
        return -1;
    sInited = 1;
    return 0;
}

int pvr_init_defaults(void) { return pvr_init(NULL); }
int pvr_shutdown(void) { return 0; }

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
        pvr_txr_set_stride((value & 0x1F) * 32);
    else if (reg >= PVR_PALETTE_TABLE_BASE && reg < PVR_PALETTE_TABLE_BASE + 4 * 1024)
        pvr_set_pal_entry((reg - PVR_PALETTE_TABLE_BASE) / 4, value);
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

static float unit(float x) { return x > 0.0f ? x < 1.0f ? x : 1.0f : 0.0f; }

void pvr_set_bg_color(float r, float g, float b)
{
    sBg[0] = unit(r);
    sBg[1] = unit(g);
    sBg[2] = unit(b);
}

void pvr_set_zclip(float zc) { sZClip = zc; }

int pvr_get_vbl_count(void) { return (int)sFrame; }

int pvr_get_stats(pvr_stats_t *stat)
{
    if (!sInited || stat == NULL)
        return -1;
    memset(stat, 0, sizeof(*stat));
    stat->frame_count = sFrame;
    stat->vbl_count = sFrame;
    stat->frame_rate = 60.0f;
    stat->enabled_list_mask = (1u << PVR_LIST_OP_POLY) | (1u << PVR_LIST_PT_POLY) | (1u << PVR_LIST_TR_POLY);
    return 0;
}

/* ================================================================ video */

void vid_set_mode(int dm, vid_pixel_mode_t pm)
{
    (void)dm;                   /* pvr_init opens the display */
    (void)pm;
}

void vid_waitvbl(void)
{
    struct timespec ts = { 0, 16666667 };

    nanosleep(&ts, NULL);
}

void vid_border_color(int r, int g, int b)
{
    (void)r;
    (void)g;
    (void)b;
}
