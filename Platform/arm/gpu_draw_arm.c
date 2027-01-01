/* gpu_draw_arm.c -- draws the pictures gpu_arm.c describes, on the Mali-400 (OpenGL ES 2), and shows them.
 *
 * What costs time on this chip, and what is done about it:
 *   pixels   drawn front to back (an opaque triangle behind another costs nothing), by shaders that do only what the draw needs: a colour that is
 *            white in every vertex isn't multiplied, an offset that is zero isn't added, alpha that can't be anything but 1 isn't blended
 *   memory   every target is cleared before it is drawn into (or the chip reads back what it held), the depth buffer isn't written out
 *   the CPU  the triangles of a material are one draw; vertices and indices are sent once a picture
 *   waiting  a thread of its own (ssbx.ini renderthread): the game works on the next step while this picture is drawn */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <GLES2/gl2.h>
#include "arm_glue.h"
#include "arm_window.h"
#include "gpu_arm.h"

#ifndef GL_DEPTH_COMPONENT24_OES
#define GL_DEPTH_COMPONENT24_OES 0x81A6
#endif
extern void glDiscardFramebufferEXT(GLenum, GLsizei, const GLenum *);

static int sDispW, sDispH, sPicW, sPicH, sDirect, sRgb565, sDiscard;
static GLuint sPicFbo, sPicTex, sPicDepth, sRttFbo, sRttTex, sRttDepth, sBlit, sVbo[8], sIbo[8];
static unsigned sBuf;
static int sRttW, sRttH;

/* ------------------------------------------------------------------------------------------------ textures, by the game side's numbers */
static GLuint sTex[GPU_MAX_TEX];
static uint8_t sMips[GPU_MAX_TEX + 1];          /* a finer picture: with its smaller copies (1) or without (2) */
static uint8_t sSampler[GPU_MAX_TEX + 1];       /* what is set on it: 1 | filter << 1 | wrap u << 2 | wrap v << 4; the last is the render target's */
static GLuint sBound[2];
static int sUnit;

static void bind_tex(int unit, GLuint t)
{
    if (sBound[unit] == t) return;
    if (sUnit != unit) { glActiveTexture(GL_TEXTURE0 + unit); sUnit = unit; }
    glBindTexture(GL_TEXTURE_2D, t);
    sBound[unit] = t;
}

static void use_tex(int unit, int n, const GpuMat *m)
{
    static const GLint wrap[4] = { GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE };
    const int slot = m->rtt ? GPU_MAX_TEX : n;
    const uint8_t want = (uint8_t)(1 | m->filter << 1 | (m->rtt ? 2 : m->wu) << 2 | (m->rtt ? 2 : m->wv) << 4), have = sSampler[slot];

    bind_tex(unit, m->rtt ? sRttTex : sTex[n]);
    if (have == want) return;
    if (sUnit != unit) { glActiveTexture(GL_TEXTURE0 + unit); sUnit = unit; }
    if (!have || ((have ^ want) & 2))
    {
        const int mips = m->rtt ? 0 : sMips[n];

        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mips == 1 ? GL_LINEAR_MIPMAP_NEAREST : mips || m->filter ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mips || m->filter ? GL_LINEAR : GL_NEAREST);
    }
    if (!have || ((have ^ want) & 12)) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap[want >> 2 & 3]);
    if (!have || ((have ^ want) & 48)) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap[want >> 4 & 3]);
    sSampler[slot] = want;
}

static void uploads(GpuFrame *f)
{
    uint32_t i;

    for (i = 0; i < f->nup; i++)
    {
        GpuUpload *u = &f->up[i];

        if (u->data == NULL)
        {
            int k;

            for (k = 0; k < 2; k++) if (sBound[k] == sTex[u->tex]) sBound[k] = 0;
            glDeleteTextures(1, &sTex[u->tex]);
            sTex[u->tex] = 0;
            sSampler[u->tex] = 0;
            continue;
        }
        if (sTex[u->tex] == 0) glGenTextures(1, &sTex[u->tex]);
        sSampler[u->tex] = 0;
        bind_tex(0, sTex[u->tex]);
        if (sUnit != 0) { glActiveTexture(GL_TEXTURE0); sUnit = 0; }
        sMips[u->tex] = u->levels > 1 ? 1 : u->levels ? 2 : 0;
        if (u->levels)
        {
            const uint8_t *p = u->data;
            int k, w = u->w, h = u->h;

            for (k = 0; k < u->levels; k++)
            {
                const int n = u->fmt == GPU_ETC1 ? (w + 3) / 4 * ((h + 3) / 4) * 8 : w * h * 2;

                if (u->fmt == GPU_ETC1) glCompressedTexImage2D(GL_TEXTURE_2D, k, GPU_ETC1, w, h, 0, n, p);
                else glTexImage2D(GL_TEXTURE_2D, k, (GLint)u->fmt, w, h, 0, u->fmt, u->type, p);
                p += n;
                w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
            }
        }
        else glTexImage2D(GL_TEXTURE_2D, 0, (GLint)u->fmt, u->w, u->h, 0, u->fmt, u->type, u->data);
        if (!u->keep) free(u->data);
        u->data = NULL;
    }
    f->nup = 0;
}

/* ------------------------------------------------------------------------------------------------ shaders */
#define P_TEX   1u              /* a texture; its colour and alpha as env (2 bits) says */
#define P_ENV   1               /* (shift) 0 texel, 1 colour * texel, 2 decal, 3 colour * texel, alpha * alpha */
#define P_NOTA  8u              /* the texel's alpha isn't looked at */
#define P_OFS   16u             /* the offset colour is added */
#define P_ALPHA 32u             /* alpha comes out (else 1) */
#define P_TEST  64u             /* below the reference: not drawn */
#define P_CLEAR 128u            /* clear: not drawn (blended, and depth is written) */
#define P_WHITE 256u            /* the vertices' colour is white */
#define P_SOLID 512u            /* the vertices' alpha is 1 */
#define P_FADE  1024u           /* two textures cross-faded */
typedef struct Prog { struct Prog *next; uint32_t key; GLuint id; GLint uRef, uFade; float ref, fade[4]; } Prog;
static Prog *sProgs, *sCur;
static int sMediump;

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;

    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[512] = "";

        glGetShaderInfoLog(s, sizeof(log) - 1, NULL, log);
        arm_log("gpu: shader: %s\n%s\n", log, src);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link(GLuint v, GLuint f)
{
    GLuint p = glCreateProgram();
    GLint ok = 0;

    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glBindAttribLocation(p, 1, "aUV");
    glBindAttribLocation(p, 2, "aCol");
    glBindAttribLocation(p, 3, "aOfs");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { arm_log("gpu: a shader program did not link\n"); return 0; }
    return p;
}

/* the same picture from fewer steps */
static uint32_t simplest(uint32_t k)
{
    const unsigned env = k >> P_ENV & 3;

    if (!(k & P_TEX)) return k & (P_OFS | P_ALPHA);
    if (!(k & (P_ALPHA | P_TEST))) k &= ~P_SOLID;                   /* alpha isn't used at all */
    if (env == 0) k &= ~(P_WHITE | P_SOLID);
    if (env == 1) k &= ~P_SOLID;                                    /* (its alpha is the texel's) */
    if (env == 2 && (k & P_NOTA)) k &= ~P_WHITE;
    if (env == 3 && !(k & (P_ALPHA | P_TEST))) k = (k & ~(3u << P_ENV)) | 1u << P_ENV;
    if (env != 2 && !(k & (P_ALPHA | P_TEST))) k |= P_NOTA;
    if (k & P_NOTA && env == 1) k &= ~P_CLEAR;                      /* alpha is 1 */
    return k;
}

static Prog *program(uint32_t key)
{
    Prog *p;
    char vs[700], fs[1200];
    int env, tex, white, solid, n, needCol;
    GLuint v, f;
    const char *hp = sMediump ? "mediump" : "highp", *c, *a;

    for (p = sProgs; p; p = p->next) if (p->key == key) return p;
    tex = key & P_TEX; env = key >> P_ENV & 3; white = (key & P_WHITE) != 0; solid = (key & P_SOLID) != 0;
    if (!tex) { c = "vCol.rgb"; a = "vCol.a"; needCol = 1; }
    else
    {
        const char *ta = key & P_NOTA ? "1.0" : "t.a";

        c = env == 0 || ((env == 1 || env == 3) && white) || (env == 2 && (key & P_NOTA)) ? "t.rgb" : env == 2 ? "mix(vCol.rgb, t.rgb, t.a)" : "vCol.rgb * t.rgb";
        a = env < 2 ? ta : env == 2 ? (solid ? "1.0" : "vCol.a") : solid ? ta : key & P_NOTA ? "vCol.a" : "vCol.a * t.a";
        needCol = strstr(c, "vCol") != NULL || ((key & (P_ALPHA | P_TEST)) && strstr(a, "vCol") != NULL);
    }
    snprintf(vs, sizeof(vs), "attribute vec4 aPos;\n%s%s%s%s%svoid main() {\n gl_Position = aPos;\n%s%s%s%s}\n",
             tex ? "attribute highp vec2 aUV;\nvarying " : "", tex ? hp : "", tex ? " vec2 vUV;\n" : "",
             needCol ? "attribute lowp vec4 aCol;\nvarying lowp vec4 vCol;\n" : "", key & P_OFS ? "attribute lowp vec4 aOfs;\nvarying lowp vec3 vOfs;\n" : "",
             key & P_FADE ? "" : "", tex ? " vUV = aUV;\n" : "", needCol ? " vCol = aCol.bgra;\n" : "", key & P_OFS ? " vOfs = aOfs.bgr;\n" : "");
    if (key & P_FADE)
        snprintf(vs, sizeof(vs), "attribute vec4 aPos;\nattribute highp vec2 aUV;\nuniform vec4 uFade;\nvarying %s vec2 vUV;\nvarying %s vec2 vUV2;\n%s%s"
                 "void main() {\n gl_Position = aPos;\n vUV = aUV;\n vUV2 = aUV + uFade.xy;\n%s%s}\n", hp, hp,
                 needCol ? "attribute lowp vec4 aCol;\nvarying lowp vec4 vCol;\n" : "", key & P_OFS ? "attribute lowp vec4 aOfs;\nvarying lowp vec3 vOfs;\n" : "",
                 needCol ? " vCol = aCol.bgra;\n" : "", key & P_OFS ? " vOfs = aOfs.bgr;\n" : "");
    n = snprintf(fs, sizeof(fs), "precision mediump float;\n");
    if (tex) n += snprintf(fs + n, sizeof(fs) - n, "varying %s vec2 vUV;\nuniform sampler2D uTex;\n", hp);
    if (key & P_FADE) n += snprintf(fs + n, sizeof(fs) - n, "varying %s vec2 vUV2;\nuniform sampler2D uTex2;\nuniform vec4 uFade2;\n", hp);
    if (needCol) n += snprintf(fs + n, sizeof(fs) - n, "varying lowp vec4 vCol;\n");
    if (key & P_OFS) n += snprintf(fs + n, sizeof(fs) - n, "varying lowp vec3 vOfs;\n");
    if (key & P_TEST) n += snprintf(fs + n, sizeof(fs) - n, "uniform float uRef;\n");
    n += snprintf(fs + n, sizeof(fs) - n, "void main() {\n");
    if (tex) n += snprintf(fs + n, sizeof(fs) - n, key & P_FADE ? " vec4 t = texture2D(uTex, vUV);\n t.a = mix(t.a, texture2D(uTex2, vUV2).a, uFade2.x);\n" : " vec4 t = texture2D(uTex, vUV);\n");
    if (key & (P_TEST | P_ALPHA)) n += snprintf(fs + n, sizeof(fs) - n, " float a = %s;\n", a);
    if (key & P_TEST) n += snprintf(fs + n, sizeof(fs) - n, " if (a < uRef) discard;\n");
    else if (key & P_CLEAR) n += snprintf(fs + n, sizeof(fs) - n, " if (a < 0.004) discard;\n");
    snprintf(fs + n, sizeof(fs) - n, " gl_FragColor = vec4(%s%s, %s);\n}\n", c, key & P_OFS ? " + vOfs" : "", key & P_ALPHA ? "a" : "1.0");
    v = compile(GL_VERTEX_SHADER, vs);
    f = compile(GL_FRAGMENT_SHADER, fs);
    if ((!v || !f) && !sMediump && tex) { arm_log("gpu: no highp texture coordinates here, mediump then\n"); sMediump = 1; return program(key); }
    p = calloc(1, sizeof(*p));
    p->key = key;
    p->id = v && f ? link(v, f) : 0;
    glUseProgram(p->id);
    sCur = p;
    if (tex) glUniform1i(glGetUniformLocation(p->id, "uTex"), 0);
    if (key & P_FADE) glUniform1i(glGetUniformLocation(p->id, "uTex2"), 1);
    p->uRef = glGetUniformLocation(p->id, "uRef");
    p->uFade = glGetUniformLocation(p->id, "uFade");
    p->ref = -1.0f;
    p->next = sProgs;
    sProgs = p;
    return p;
}

/* what the matches, the menus and the films use, built at the start: ssbx.log names one that isn't here */
static const uint16_t kProgs[] = {
#include "gpu_programs.inc"
};

/* ------------------------------------------------------------------------------------------------ targets */
static int make_target(GLuint *fbo, GLuint *tex, GLuint *depth, int w, int h, int rgb565)
{
    int k;

    glGenFramebuffers(1, fbo);
    glGenRenderbuffers(1, depth);
    glGenTextures(1, tex);
    bind_tex(0, *tex);
    if (sUnit != 0) { glActiveTexture(GL_TEXTURE0); sUnit = 0; }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    for (k = 0; k < 4; k++)             /* as asked; 16-bit depth; the other colour format */
    {
        const int c565 = k < 2 ? rgb565 : !rgb565;

        glTexImage2D(GL_TEXTURE_2D, 0, c565 ? GL_RGB : GL_RGBA, w, h, 0, c565 ? GL_RGB : GL_RGBA, c565 ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_BYTE, NULL);
        glBindRenderbuffer(GL_RENDERBUFFER, *depth);
        glRenderbufferStorage(GL_RENDERBUFFER, k & 1 ? GL_DEPTH_COMPONENT16 : GL_DEPTH_COMPONENT24_OES, w, h);
        while (glGetError() != GL_NO_ERROR) {}
        glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, *depth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
        {
            arm_log("gpu: %dx%d picture, %s colour, %d-bit depth\n", w, h, c565 ? "16-bit" : "32-bit", k & 1 ? 16 : 24);
            return 0;
        }
    }
    arm_log("gpu: no %dx%d picture to draw into\n", w, h);
    return -1;
}

static void rtt_target(int w, int h)
{
    if (sRttTex && (sRttW != w || sRttH != h))
    {
        if (sBound[0] == sRttTex) sBound[0] = 0;
        if (sBound[1] == sRttTex) sBound[1] = 0;
        glDeleteTextures(1, &sRttTex);
        glDeleteFramebuffers(1, &sRttFbo);
        glDeleteRenderbuffers(1, &sRttDepth);
        sRttTex = 0;
    }
    if (!sRttTex)
    {
        make_target(&sRttFbo, &sRttTex, &sRttDepth, w, h, sRgb565);
        sRttW = w; sRttH = h;
        sSampler[GPU_MAX_TEX] = 0;
    }
}

/* ------------------------------------------------------------------------------------------------ the state */
static struct { int cmp, write, blend, src, dst; } sGl;

static void gl_forget(void)
{
    sGl.cmp = sGl.write = sGl.blend = sGl.src = sGl.dst = -1;
    sCur = NULL;
}

static void set_state(const GpuMat *m, int blend)
{
    static const GLenum cmp[8] = { GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS };
    static const GLenum src[8] = { GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
    static const GLenum dst[8] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };

    if (sGl.cmp != m->cmp) { glDepthFunc(cmp[m->cmp & 7]); sGl.cmp = m->cmp; }
    if (sGl.write != m->write) { glDepthMask(m->write ? GL_TRUE : GL_FALSE); sGl.write = m->write; }
    if (sGl.blend != blend) { if (blend) glEnable(GL_BLEND); else glDisable(GL_BLEND); sGl.blend = blend; }
    if (blend && (sGl.src != m->src || sGl.dst != m->dst)) { glBlendFunc(src[m->src & 7], dst[m->dst & 7]); sGl.src = m->src; sGl.dst = m->dst; }
}

static uint32_t sNew;           /* shaders met after the start */

static void draw(const GpuFrame *f, const GpuMat *m, uint32_t first, uint32_t count)
{
    uint32_t k = 0;
    int blend = !(m->src == 1 && m->dst == 0);
    Prog *p;

    if (m->textured) k |= P_TEX | (uint32_t)(m->env & 3) << P_ENV | (m->ignore ? P_NOTA : 0);
    if (m->tex2 >= 0) k |= P_FADE;
    if (m->offset && (m->ofsOr & 0xFFFFFF)) k |= P_OFS;
    if (m->alpha) k |= P_ALPHA;
    if (m->list == 1 && m->textured) k |= P_TEST;
    if ((m->colAnd & 0xFFFFFF) == 0xFFFFFF) k |= P_WHITE;
    if (m->colAnd >> 24 == 255) k |= P_SOLID;
    /* blended with an alpha that is 1 everywhere, over what is there: just drawn */
    if (blend && m->src == 4 && m->dst == 5 && (!m->alpha || ((k & P_SOLID) && (!m->textured || (m->env != 0 && m->env != 1 && (m->env == 2 || m->ignore)))))) blend = 0;
    if (!blend) k &= ~P_ALPHA;
    if ((k & (P_TEX | P_ALPHA)) == (P_TEX | P_ALPHA) && !(k & P_TEST) && m->write) k |= P_CLEAR;
    k = simplest(k);
    set_state(m, blend);
    p = sCur;
    if (p == NULL || p->key != k)
    {
        for (p = sProgs; p && p->key != k; p = p->next) {}
        if (p == NULL)
        {
            p = program(k);
            arm_log("gpu: shader %u built during play\n", (unsigned)k);
            sNew++;
        }
        glUseProgram(p->id);
        sCur = p;
    }
    if (p->uRef >= 0 && p->ref != f->ptref) { glUniform1f(p->uRef, f->ptref); p->ref = f->ptref; }
    if (k & P_FADE)
    {
        const float a[4] = { m->du, m->dv, m->lf, 0 };

        if (memcmp(p->fade, a, 16) != 0)
        {
            memcpy(p->fade, a, 16);
            glUniform4fv(p->uFade, 1, a);
            glUniform4f(glGetUniformLocation(p->id, "uFade2"), m->lf, 0, 0, 0);
        }
        use_tex(1, m->tex2, m);
    }
    if (m->textured) use_tex(0, m->tex, m);
    glDrawElements(GL_TRIANGLES, (GLsizei)count, GL_UNSIGNED_SHORT, (const void *)(uintptr_t)(first * 2));
}

/* ------------------------------------------------------------------------------------------------ a picture */
typedef struct Group { uint16_t mat, seg; float z; uint32_t list, count, first; } Group;
static Group *sGroup;
static uint32_t *sOf;           /* the group a run is in */
static uint16_t *sIdx;
static GpuTri *sSort;

static int group_cmp(const void *pa, const void *pb)
{
    const Group *a = pa, *b = pb;

    if (a->list != b->list) return a->list < b->list ? -1 : 1;
    if (a->seg != b->seg) return a->seg < b->seg ? -1 : 1;
    if (a->z != b->z) return a->z > b->z ? -1 : 1;          /* near before far */
    return a->mat < b->mat ? -1 : a->mat > b->mat;
}

/* far to near by the nearest corner, ties in the order they came: what the PVR's own sorting does, by triangles */
static GpuTri *sort_tris(GpuTri *t, uint32_t n)
{
    GpuTri *a = t, *b = sSort;
    uint32_t w, i;

    for (i = 0; i < n; i += 8)          /* runs of eight, by insertion */
    {
        const uint32_t e = i + 8 < n ? i + 8 : n;
        uint32_t j, k;

        for (j = i + 1; j < e; j++)
        {
            const GpuTri x = a[j];

            for (k = j; k > i && a[k - 1].key > x.key; k--) a[k] = a[k - 1];
            a[k] = x;
        }
    }
    for (w = 8; w < n; w *= 2)
    {
        for (i = 0; i < n; i += 2 * w)
        {
            uint32_t l = i, m = i + w < n ? i + w : n, r = m, e = i + 2 * w < n ? i + 2 * w : n, o = i;

            while (l < m && r < e) b[o++] = a[r].key < a[l].key ? a[r++] : a[l++];
            while (l < m) b[o++] = a[l++];
            while (r < e) b[o++] = a[r++];
        }
        { GpuTri *x = a; a = b; b = x; }
    }
    return a;
}

static void draw_frame(GpuFrame *f)
{
    static uint16_t last[GPU_MAX_MATS];
    uint32_t i, ng = 0, ni = 0, trFirst;
    const GpuTri *t;
    GLuint fbo;
    int w, h;

    uploads(f);
    if (f->toTexture) { rtt_target(f->rttW, f->rttH); fbo = sRttFbo; w = sRttW; h = sRttH; }
    else if (sDirect) { fbo = 0; w = sDispW; h = sDispH; }
    else { fbo = sPicFbo; w = sPicW; h = sPicH; }

    /* the opaque lists: the runs of a material together, near ones first; one that has to keep its place starts a new segment */
    memset(last, 0xFF, f->nmat * 2);
    for (i = 0; i < f->nrun; i++)
    {
        const GpuRun *r = &f->run[i];
        uint32_t g = last[r->mat];

        if (g == 0xFFFF || sGroup[g].seg != r->seg)
        {
            g = ng++;
            last[r->mat] = (uint16_t)g;
            sGroup[g].mat = r->mat; sGroup[g].seg = r->seg; sGroup[g].z = r->z; sGroup[g].list = f->mat[r->mat].list; sGroup[g].count = 0;
            sGroup[g].first = g;
        }
        else if (r->z > sGroup[g].z) sGroup[g].z = r->z;
        sGroup[g].count += r->count;
        sOf[i] = g;
    }
    if (ng > 1) qsort(sGroup, ng, sizeof(Group), group_cmp);
    {
        static uint32_t at[GPU_MAX_RUNS];

        for (i = 0; i < ng; i++) { at[sGroup[i].first] = ni; sGroup[i].first = ni; ni += sGroup[i].count; }
        for (i = 0; i < f->nrun; i++)
        {
            memcpy(&sIdx[at[sOf[i]]], &f->idx[f->run[i].first], f->run[i].count * 2);
            at[sOf[i]] += f->run[i].count;
        }
    }
    trFirst = ni;
    t = sort_tris(f->tri, f->ntri);
    for (i = 0; i < f->ntri; i++) { sIdx[ni] = t[i].i[0]; sIdx[ni + 1] = t[i].i[1]; sIdx[ni + 2] = t[i].i[2]; ni += 3; }

    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl_forget();
    if (f->toTexture || !sDirect) glViewport(0, 0, w, h);
    else
    {
        /* straight to the screen: the picture is as much larger as its black border has to be off the screen */
        const float kx = (float)w / (640.0f - f->crop[0] - f->crop[2]), ky = (float)h / (480.0f - f->crop[1] - f->crop[3]);

        glViewport(-(int)(f->crop[0] * kx + 0.5f), -(int)(f->crop[3] * ky + 0.5f), (int)(640.0f * kx + 0.5f), (int)(480.0f * ky + 0.5f));
    }
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    sGl.write = 1;
    glClearColor(f->bg[0], f->bg[1], f->bg[2], 1.0f);
    glClearDepthf(f->clearz);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (ni > 0)
    {
        sBuf = (sBuf + 1) & 7;
        glBindBuffer(GL_ARRAY_BUFFER, sVbo[sBuf]);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(f->nv * sizeof(GpuVtx)), f->v, GL_STREAM_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sIbo[sBuf]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(ni * 2), sIdx, GL_STREAM_DRAW);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, x));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, u));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, col));
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, ofs));
        glEnableVertexAttribArray(1);
        glEnableVertexAttribArray(2);
        glEnableVertexAttribArray(3);
        for (i = 0; i < ng; i++) draw(f, &f->mat[sGroup[i].mat], sGroup[i].first, sGroup[i].count);
        for (i = 0; i < f->ntri;)
        {
            uint32_t n = 1;

            while (i + n < f->ntri && t[i + n].mat == t[i].mat) n++;
            draw(f, &f->mat[t[i].mat], trFirst + i * 3, n * 3);
            i += n;
        }
    }
    if (fbo && sDiscard)                /* the depth isn't needed again: it needn't be written to memory */
    {
        static const GLenum what = GL_DEPTH_ATTACHMENT;

        glDiscardFramebufferEXT(GL_FRAMEBUFFER, 1, &what);
    }
    if (!f->toTexture && !sDirect)
    {
        /* (half a point further in than the border, which the smoothing would mix in) */
        const float *c = f->crop, u0 = c[0] > 0 ? (c[0] + 0.5f) / 640.0f : 0, u1 = c[2] > 0 ? 1.0f - (c[2] + 0.5f) / 640.0f : 1;
        const float v0 = c[3] > 0 ? (c[3] + 0.5f) / 480.0f : 0, v1 = c[1] > 0 ? 1.0f - (c[1] + 0.5f) / 480.0f : 1;
        const float quad[16] = { -1, -1, u0, v0, 1, -1, u1, v0, -1, 1, u0, v1, 1, 1, u1, v1 };

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glViewport(0, 0, sDispW, sDispH);
        glClear(GL_COLOR_BUFFER_BIT);   /* (or the chip reads back what the screen's buffer held) */
        glUseProgram(sBlit);
        bind_tex(0, sPicTex);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glDisableVertexAttribArray(1);
        glDisableVertexAttribArray(2);
        glDisableVertexAttribArray(3);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, quad);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

/* ------------------------------------------------------------------------------------------------ start, and the frames' way round */
#define FRAMES 3
static GpuFrame sFrame[FRAMES];
static int sThreaded;
static pthread_mutex_t sMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sCv = PTHREAD_COND_INITIALIZER;
static uint32_t sPut, sTaken, sDone, sShown;    /* pictures handed in / begun / finished with / shown */
static double sDrawMs, sSwapMs, sWaitMs;
static uint32_t sPicN, sLate;

static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int gl_start(void)
{
    const char *e;
    unsigned i;
    double t0 = now_ms();

    sGroup = malloc(sizeof(Group) * GPU_MAX_RUNS);
    sOf = malloc(4 * GPU_MAX_RUNS);
    sIdx = malloc(2 * (GPU_MAX_IDX + 3 * GPU_MAX_TRIS));
    sSort = malloc(sizeof(GpuTri) * GPU_MAX_TRIS);
    if (!sGroup || !sOf || !sIdx || !sSort) return -1;
    arm_log("gpu: %s | %s\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    e = (const char *)glGetString(GL_EXTENSIONS);
    sDiscard = e && strstr(e, "GL_EXT_discard_framebuffer") && arm_cfg_int("discard", 1);
    glDisable(GL_DITHER);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glEnableVertexAttribArray(0);
    glGenBuffers(8, sVbo);
    glGenBuffers(8, sIbo);
    if (!sDirect)
    {
        GLuint v = compile(GL_VERTEX_SHADER, "attribute vec4 aPos; varying mediump vec2 vUV;\nvoid main() { gl_Position = vec4(aPos.xy, 0.0, 1.0); vUV = aPos.zw; }\n");
        GLuint f = compile(GL_FRAGMENT_SHADER, "precision mediump float; varying mediump vec2 vUV; uniform sampler2D uTex;\nvoid main() { gl_FragColor = vec4(texture2D(uTex, vUV).rgb, 1.0); }\n");

        if (make_target(&sPicFbo, &sPicTex, &sPicDepth, sPicW, sPicH, sRgb565) != 0 || !v || !f) return -1;
        sBlit = link(v, f);
        glUseProgram(sBlit);
        glUniform1i(glGetUniformLocation(sBlit, "uTex"), 0);
    }
    for (i = 0; i < sizeof(kProgs) / sizeof(kProgs[0]); i++) if (kProgs[i] != 0xFFFF) program(kProgs[i]);
    arm_log("gpu: drawing at %dx%d on %dx%d%s, %u shaders built in %.0f ms%s\n", sDirect ? sDispW : sPicW, sDirect ? sDispH : sPicH, sDispW, sDispH, sDirect ? " (straight to the screen)" : "",
            (unsigned)i, now_ms() - t0, sThreaded ? ", on a thread of its own" : "");
    return 0;
}

static void show(GpuFrame *f)
{
    static double prev;
    double t0 = now_ms(), t1, t2;

    draw_frame(f);
    if (f->toTexture) return;
    t1 = now_ms();
    arm_window_swap();
    t2 = now_ms();
    sDrawMs += t1 - t0; sSwapMs += t2 - t1; sPicN++;
    /* how many of the display's pictures this one took, against how many of the game's steps it stands for: what is missing is made up by steps
     * that aren't drawn (gpu_step_late) */
    if (prev > 0)
    {
        int n = (int)((t2 - prev) * 60.0 / 1000.0 + 0.5), owed;

        owed = (int)__atomic_load_n(&sLate, __ATOMIC_ACQUIRE) + (n > 15 ? 0 : n) - (int)f->ticks;
        __atomic_store_n(&sLate, (uint32_t)(owed < 0 || n > 15 ? 0 : owed > 4 ? 4 : owed), __ATOMIC_RELEASE);
    }
    prev = t2;
    __atomic_add_fetch(&sShown, 1, __ATOMIC_RELEASE);
    arm_frame_presented();
}

static void *draw_thread(void *arg)
{
    (void)arg;
    arm_window_own();
    if (gl_start() != 0) { arm_log("gpu: the renderer did not start\n"); arm_exit_now(); }
    for (;;)
    {
        GpuFrame *f;

        pthread_mutex_lock(&sMu);
        while (sTaken == sPut)
        {
            struct timespec ts;

            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50000000;
            if (ts.tv_nsec >= 1000000000) { ts.tv_nsec -= 1000000000; ts.tv_sec++; }
            pthread_cond_timedwait(&sCv, &sMu, &ts);
            if (sTaken == sPut) { pthread_mutex_unlock(&sMu); arm_window_quit_check(); pthread_mutex_lock(&sMu); }
        }
        f = &sFrame[sTaken % FRAMES];
        sTaken++;
        pthread_mutex_unlock(&sMu);
        arm_window_quit_check();
        show(f);
        pthread_mutex_lock(&sMu);
        sDone++;
        pthread_cond_broadcast(&sCv);
        pthread_mutex_unlock(&sMu);
    }
    return NULL;
}

int gpu_draw_start(void)
{
    int k;

    for (k = 0; k < FRAMES; k++)
    {
        GpuFrame *f = &sFrame[k];

        f->v = malloc(sizeof(GpuVtx) * GPU_MAX_VERTS);
        f->idx = malloc(2 * GPU_MAX_IDX);
        f->run = malloc(sizeof(GpuRun) * GPU_MAX_RUNS);
        f->tri = malloc(sizeof(GpuTri) * GPU_MAX_TRIS);
        f->mat = malloc(sizeof(GpuMat) * GPU_MAX_MATS);
        if (!f->v || !f->idx || !f->run || !f->tri || !f->mat) return -1;
    }
    if (arm_cfg_int("headless", 0)) { arm_log("gpu: headless, nothing is drawn\n"); return 0; }
    if (arm_window_open(&sDispW, &sDispH) != 0) return -1;
    /* the game's 640x480 picture, on the whole screen: drawn at renderheight lines, stored renderwidth wide (0: as the screen is shaped) */
    sPicH = arm_cfg_int("renderheight", 480);
    if (sPicH < 120 || sPicH > sDispH) sPicH = sDispH;
    sPicW = arm_cfg_int("renderwidth", 640);
    if (sPicW < 160 || sPicW > sDispW) sPicW = (int)((long)sPicH * sDispW / sDispH) & ~1;
    sDirect = sPicW == sDispW && sPicH == sDispH;
    sRgb565 = arm_cfg_int("rgb565", 1);
    sThreaded = arm_cfg_int("renderthread", 1);
    arm_window_loading();
    if (sThreaded)
    {
        pthread_t th;
        pthread_attr_t a;

        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 512 * 1024);
        arm_window_release();
        if (pthread_create(&th, &a, draw_thread, NULL) == 0) { pthread_detach(th); return 0; }
        sThreaded = 0;
    }
    arm_window_own();
    return gl_start();
}

GpuFrame *gpu_frame_get(void)
{
    GpuFrame *f = &sFrame[sPut % FRAMES];

    if (sThreaded)
    {
        pthread_mutex_lock(&sMu);
        while (sPut - sDone >= FRAMES) pthread_cond_wait(&sCv, &sMu);
        pthread_mutex_unlock(&sMu);
    }
    f->nv = f->ni = f->nrun = f->ntri = f->nmat = 0;
    f->toTexture = 0;
    return f;
}

void gpu_frame_put(GpuFrame *f)
{
    if (!sThreaded) { arm_window_quit_check(); show(f); sPut++; return; }
    pthread_mutex_lock(&sMu);
    sPut++;
    pthread_cond_broadcast(&sCv);
    pthread_mutex_unlock(&sMu);
}

/* One picture may be waiting or being drawn while the game makes the next: no more, or what the pad does would show later */
void gpu_frame_wait(void)
{
    double t0;

    if (!sThreaded) return;
    t0 = now_ms();
    pthread_mutex_lock(&sMu);
    while (sPut - sDone >= 2) pthread_cond_wait(&sCv, &sMu);
    pthread_mutex_unlock(&sMu);
    sWaitMs += now_ms() - t0;
}

uint32_t gpu_frames_shown(void) { return __atomic_load_n(&sShown, __ATOMIC_ACQUIRE); }

uint32_t gArmSkipped;

/* the game is behind the clock: this step is made without its picture (never two of them in a row) */
int gpu_step_late(void)
{
    static int skipped, on = -1;
    uint32_t n;

    if (on < 0) on = arm_cfg_int("keepspeed", 1);
    if (!on || skipped) { skipped = 0; return 0; }
    n = __atomic_load_n(&sLate, __ATOMIC_ACQUIRE);
    if (n == 0) return 0;
    skipped = 1;
    gArmSkipped++;
    return 1;
}

/* for the log, every ten seconds: per picture, drawing it / showing it / the game waiting */
void gpu_perf(double *draw, double *swap, double *wait, unsigned *made)
{
    const double n = sPicN ? sPicN : 1;

    *draw = sDrawMs / n; *swap = sSwapMs / n; *wait = sWaitMs / n; *made = sNew;
    sDrawMs = sSwapMs = sWaitMs = 0;
    sPicN = 0;
}
