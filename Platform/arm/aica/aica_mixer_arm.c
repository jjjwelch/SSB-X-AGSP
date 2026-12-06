/* aica_mixer_xbox.c -- the AICA's 64 channels and its DSP, in software, into
 * one DirectSound stream.
 *
 * Each channel plays what its registers say, as KallistiOS's aica.c wrote
 * them (aica_fw_xbox.c) and the port's firmware adjusted them
 * (src/dc/aica/seqsyn.c):
 *
 *   reg 0x00  KYONB (key on, handled at the KYONEX write), LPCTL (loop),
 *             PCMS (0 PCM16, 1 PCM8, 2/3 ADPCM)
 *   reg 0x08  LSA, reg 0x0C LEA -- loop start / end, in samples
 *   reg 0x18  OCT (bits 11-14, signed) and FNS (bits 0-9): the channel plays
 *             2^OCT * (1 + FNS/1024) samples per 44.1 kHz output sample
 *   reg 0x20  IMXL (bits 4-7): the send into the DSP, 3 dB a step, 0 = off
 *   reg 0x24  DIPAN (bits 0-4) and DISDL (bits 8-11, 3 dB a step, 0 = off)
 *   reg 0x28  TL (bits 8-15): attenuation, 16 steps to 6 dB
 *
 * The decoder is the AICA's Yamaha ADPCM (tools/lib/ssb_adpcm.py, the port's
 * encoder, models the same chip): a nibble moves the prediction by
 * (2m + 1) * scale / 8 and the scale by {230 x4, 307, 409, 512, 614} / 256,
 * clamped to 127..24576. On a loop the prediction and scale go back to what
 * they were at the loop start, as the chip does. Between samples the
 * channel is linearly interpolated.
 *
 * The DSP: every channel's send (sample x TL x IMXL) sums into the DSP's
 * input, and its output (EFREG 0) comes back at EFSDL/EFPAN (0x2000). The
 * program the port loads into the DSP is libultra's AL_FX_CUSTOM reverb; the
 * mixer runs that reverb's network itself (Platform/xbox/gen/xbox_reverb.h),
 * once dc_aica_dsp_load has turned the DSP's output up.
 *
 * Every 100 samples the clock word gains its 10 ticks of 4410 Hz and the
 * firmware takes a pass (aica_fw_pass), so its commands land, its sequencer
 * moves and its voices change on the boundaries they do on the Dreamcast. */
#define _GNU_SOURCE
#include <pthread.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#include <string.h>

#include <kos/dbglog.h>
#include "../aica_cmd_iface.h"
#include "aica_xbox.h"
#include "aica_reverb_net.h"

#include "aica_decode.h"
#include "../arm_glue.h"

static Voice sV[64];
static pthread_mutex_t sLock;  /* key on/off from the firmware vs the mix */
static int sLockReady;

/* ==================================================== key on / key off */

void aica_mixer_key_on(int ch)
{
    Voice *v = &sV[ch];
    volatile unsigned char *r = xbox_aica_regs + 0x80 * ch;
    uint32_t r0;

    if (v->keyed)
        return;                 /* already on: KYONEX does not restart it */
    if (sLockReady)
        pthread_mutex_lock(&sLock);
    r0 = *(volatile uint32_t *)r;
    v->fmt = (int)((r0 >> 7) & 3);
    v->loop = (r0 & 0x0200) != 0;
    v->lsa = *(volatile uint32_t *)(r + 8) & 0xFFFF;
    v->lea = *(volatile uint32_t *)(r + 12) & 0xFFFF;
    v->data = (const uint8_t *)aica_host(xbox_aica_chan_base[ch]);
    v->pos = 0;
    v->frac = 0;
    v->dec = 0;
    v->pred = 0;
    v->scale = 127;
    v->loop_saved = 0;
    v->keyed = 1;
    v->playing = (v->lea > 0 && v->data != NULL);
    if (v->playing)
    {
        v->cur = decode_next(v);
        v->nxt = (v->lea > 1 || v->loop) ? decode_next(v) : 0;
    }
    if (sLockReady)
        pthread_mutex_unlock(&sLock);
}

void aica_mixer_key_off(int ch)
{
    sV[ch].keyed = 0;
    sV[ch].playing = 0;
}

uint32_t aica_mixer_pos(int ch)
{
    return sV[ch].pos;
}

/* ============================================================ levels */

/* 2^(-n/16): TL, 16 steps a halving */
static float sTlGain[256];
/* DISDL / IMXL / EFSDL / MVOL: 15 = 0 dB, 3 dB a step, 0 = off */
static float sLevelGain[16];
/* DIPAN's attenuation of the far side: 3 dB a step, 15 = off */
static float sPanGain[16];

/* Built by multiplication, not pow(): libm's pow drags libcpp's unwinder
 * into the link, and that wants __eh_frame bounds this XBE does not have
 * (the OoT-X port met the same thing with log10). 2^(-1/16) and 2^(-1/2)
 * to double precision; the powers are exact to float. */
static void tables_init(void)
{
    const double r16 = 0.95760328069857364693630563514;    /* 2^(-1/16) */
    const double r2 = 0.70710678118654752440084436210;     /* 2^(-1/2) */
    double g;
    int i;

    for (i = 0, g = 1.0; i < 256; i++, g *= r16)
        sTlGain[i] = (float)g;
    sLevelGain[0] = 0.0f;
    for (i = 15, g = 1.0; i >= 1; i--, g *= r2)
        sLevelGain[i] = (float)g;
    for (i = 0, g = 1.0; i < 15; i++, g *= r2)
        sPanGain[i] = (float)g;
    sPanGain[15] = 0.0f;
}

/* ============================================================ the DSP */

static XbReverb sReverb;

/* =========================================================== the mix */

/* `n` stereo samples into out[]. */
static void mix(int16_t *out, int n)
{
    float accL[AICA_PASS], accR[AICA_PASS], accS[AICA_PASS];
    int ch, i, any_send = 0;
    float mvol = sLevelGain[xbox_aica_regs[0x2800] & 0x0F];
    uint32_t ef = *(volatile uint32_t *)(xbox_aica_regs + 0x2000);
    float efsdl = sLevelGain[(ef >> 8) & 0x0F];
    int efpan = (int)(ef & 0x1F);
    float efL = efsdl, efR = efsdl;

    memset(accL, 0, sizeof(float) * n);
    memset(accR, 0, sizeof(float) * n);
    memset(accS, 0, sizeof(float) * n);

    pthread_mutex_lock(&sLock);
    for (ch = 0; ch < 64; ch++)
    {
        Voice *v = &sV[ch];
        volatile unsigned char *r = xbox_aica_regs + 0x80 * ch;
        uint32_t pitch, step, r24;
        int oct, dipan;
        float tl, gL, gR, gS;

        if (!v->playing)
            continue;
        r24 = *(volatile uint32_t *)(r + 0x24);
        pitch = *(volatile uint32_t *)(r + 0x18);
        oct = (int)((pitch >> 11) & 0xF);
        if (oct & 8)
            oct -= 16;
        step = (1024u + (pitch & 0x3FF));       /* x 2^oct / 1024, in 16.16 */
        step = (oct >= -6) ? step << (oct + 6) : step >> (-oct - 6);
        tl = sTlGain[r[0x29]];
        dipan = (int)(r24 & 0x1F);
        gL = gR = tl * sLevelGain[(r24 >> 8) & 0x0F];
        if (dipan & 0x10)
            gR *= sPanGain[dipan & 0x0F];       /* to the left */
        else
            gL *= sPanGain[dipan & 0x0F];       /* to the right */
        gS = tl * sLevelGain[(*(volatile uint32_t *)(r + 0x20) >> 4) & 0x0F];
        if (gS != 0.0f)
            any_send = 1;

        for (i = 0; i < n && v->playing; i++)
        {
            float s = (float)v->cur + (float)(v->nxt - v->cur) * ((float)v->frac * (1.0f / 65536.0f));

            accL[i] += s * gL;
            accR[i] += s * gR;
            accS[i] += s * gS;
            v->frac += step;
            while (v->frac >= 65536u)
            {
                v->frac -= 65536u;
                v->pos++;
                if (v->pos >= v->lea)
                {
                    if (!v->loop)
                    {
                        /* a one-shot ends at LEA; the slot stays keyed on */
                        v->playing = 0;
                        break;
                    }
                    v->pos = v->lsa;
                }
                v->cur = v->nxt;
                v->nxt = (v->loop || v->dec < v->lea) ? decode_next(v) : 0;
            }
        }
    }
    pthread_mutex_unlock(&sLock);

    if (efpan & 0x0F)
    {
        if (efpan & 0x10)
            efR *= sPanGain[efpan & 0x0F];
        else
            efL *= sPanGain[efpan & 0x0F];
    }
    for (i = 0; i < n; i++)
    {
        float wet = (any_send || efsdl != 0.0f) ? xb_reverb_sample(&sReverb, accS[i]) : 0.0f;
        float l = (accL[i] + wet * efL) * mvol;
        float rr = (accR[i] + wet * efR) * mvol;
        int il = (int)l, ir = (int)rr;

        out[2 * i] = (int16_t)(il > 32767 ? 32767 : il < -32768 ? -32768 : il);
        out[2 * i + 1] = (int16_t)(ir > 32767 ? 32767 : ir < -32768 ? -32768 : ir);
    }
}

/* ====================================================== the stream
 * The mix is made in packets of PACKET_PASSES firmware passes (9 ms at 44.1 kHz) by a thread of its own, and written to
 * ALSA, whose blocking write is the thread's pace. The device is opened at 48 kHz (ssbx.ini audiorate) and the mix
 * upsampled linearly: the sound system's own resampler costs more than this does. */

#define PACKET_PASSES  4                    /* 400 samples, 9 ms */
#define PACKET_SAMPLES (AICA_PASS * PACKET_PASSES)

typedef struct snd_pcm snd_pcm_t;
static int (*p_open)(snd_pcm_t **, const char *, int, int);
static int (*p_set_params)(snd_pcm_t *, int fmt, int access, unsigned ch, unsigned rate, int resample, unsigned latency);
static long (*p_writei)(snd_pcm_t *, const void *, unsigned long);
static int (*p_recover)(snd_pcm_t *, int err, int silent);
static snd_pcm_t *sPcm;
static int sDevRate = 48000;
static unsigned sLatencyUs = 120000;
static int sStarted;

static int pcm_open(void)
{
    /* ssbx.ini audiodev: 0 = "default" first (the sound system's dmix), 1 = "plughw:0,0" first, 2 = "hw:0,0" first */
    static const char *const orders[3][3] = { { "default", "plughw:0,0", "hw:0,0" },
                                              { "plughw:0,0", "default", "hw:0,0" },
                                              { "hw:0,0", "plughw:0,0", "default" } };
    int dev = arm_cfg_int("audiodev", 0), i;
    static void *lib;

    if (dev < 0 || dev > 2)
        dev = 0;
    if (!lib)
    {
        lib = dlopen("libasound.so.2", RTLD_NOW);
        if (!lib)
            lib = dlopen("libasound.so", RTLD_NOW);
        if (!lib)
        {
            static int told;

            if (!told++)
                arm_log("audio: libasound not found\n");
            return -1;
        }
        *(void **)&p_open = dlsym(lib, "snd_pcm_open");
        *(void **)&p_set_params = dlsym(lib, "snd_pcm_set_params");
        *(void **)&p_writei = dlsym(lib, "snd_pcm_writei");
        *(void **)&p_recover = dlsym(lib, "snd_pcm_recover");
    }
    if (!p_open || !p_set_params || !p_writei || !p_recover)
        return -1;
    for (i = 0; i < 3; i++)
    {
        snd_pcm_t *h = NULL;
        static short silence[1600 * 2];
        int n;

        if (p_open(&h, orders[dev][i], 0, 0) < 0 || h == NULL)
        {
            arm_log("audio: cannot open \"%s\"\n", orders[dev][i]);
            continue;
        }
        /* S16_LE 2, RW_INTERLEAVED 3 */
        if (p_set_params(h, 2, 3, 2, (unsigned)sDevRate, 1, sLatencyUs) < 0)
        {
            arm_log("audio: \"%s\" refused %d Hz stereo\n", orders[dev][i], sDevRate);
            continue;
        }
        sPcm = h;
        for (n = 0; n < 3 && p_writei(sPcm, silence, 1600) > 0; n++)
            ;
        arm_log("audio: opened \"%s\" at %d Hz (the mix is %d Hz)\n", orders[dev][i], sDevRate, AICA_RATE);
        return 0;
    }
    return -1;
}

static int16_t sPcmBuf[PACKET_SAMPLES * 2];

static void fill_packet(void)
{
    int p;

    for (p = 0; p < PACKET_PASSES; p++)
    {
        /* the clock word: 10 ticks of 4410 Hz per 100 samples */
        volatile uint32_t *clock = (volatile uint32_t *)aica_host(AICA_MEM_CLOCK);

        *clock += 10;
        aica_fw_pass();
        mix(sPcmBuf + p * AICA_PASS * 2, AICA_PASS);
    }
}

/* linear upsampling from the mix's rate to the device's */
static long upsample(const int16_t *in, long frames, int16_t *out, long cap)
{
    static double phase;
    static int16_t prev[2];
    const double step = (double)AICA_RATE / sDevRate;
    long n = 0, i = 0;

    while (i < frames && n < cap)
    {
        const int16_t *a = i == 0 ? prev : in + (i - 1) * 2;
        const int16_t *b = in + i * 2;
        float t = (float)phase;

        out[n * 2] = (int16_t)(a[0] + (b[0] - a[0]) * t);
        out[n * 2 + 1] = (int16_t)(a[1] + (b[1] - a[1]) * t);
        n++;
        phase += step;
        if (phase >= 1.0)
        {
            phase -= 1.0;
            i++;
        }
    }
    prev[0] = in[(frames - 1) * 2];
    prev[1] = in[(frames - 1) * 2 + 1];
    return n;
}

static void *mixer_thread(void *arg)
{
    static int16_t up[PACKET_SAMPLES * 2 * 2 + 64];
    uint64_t nextTry = 0;
    int boost = arm_cfg_int("audioprio", -10);

    (void)arg;
    arm_fpu_setup();    /* denormals in a dying reverb tail are slow */
    if (boost)
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), boost);
    for (;;)
    {
        long n, r;
        const int16_t *buf = sPcmBuf;

        fill_packet();
        if (!sPcm)
        {
            /* no device (yet): the firmware still has to run, and keep its time */
            struct timespec ts = { 0, (long)(PACKET_SAMPLES * 1000000000ll / AICA_RATE) };
            uint64_t now = arm_now_ms();

            if (now >= nextTry)
            {
                nextTry = now + 1000;
                pcm_open();
            }
            if (!sPcm)
            {
                nanosleep(&ts, NULL);
                continue;
            }
        }
        if (sDevRate != AICA_RATE)
        {
            n = upsample(sPcmBuf, PACKET_SAMPLES, up, (long)(sizeof(up) / 4));
            buf = up;
        }
        else
            n = PACKET_SAMPLES;
        r = p_writei(sPcm, buf, (unsigned long)n);
        if (r < 0)
        {
            p_recover(sPcm, (int)r, 1);
            r = p_writei(sPcm, buf, (unsigned long)n);
            if (r < 0)
                p_recover(sPcm, (int)r, 1);
        }
    }
    return NULL;
}

int aica_mixer_start(void)
{
    pthread_t th;
    pthread_mutexattr_t a;
    int k;

    if (sStarted)
        return 0;
    sStarted = 1;
    if (!sLockReady)
    {
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&sLock, &a);
        sLockReady = 1;
    }
    tables_init();
    sDevRate = arm_cfg_int("audiorate", 48000);
    if (sDevRate < AICA_RATE)
        sDevRate = AICA_RATE;
    sLatencyUs = (unsigned)arm_cfg_int("audiolatency", 120000);
    for (k = 0; k < 3 && pcm_open() != 0; k++)
        usleep(200000);
    if (!sPcm)
        arm_log("audio: no ALSA device, trying again while the game runs\n");
    /* the first packets before the thread starts, so the game's first look at the firmware's status finds it up */
    if (pthread_create(&th, NULL, mixer_thread, NULL) != 0)
    {
        arm_log("audio: cannot start the mixer thread\n");
        return -1;
    }
    pthread_detach(th);
    dbglog(DBG_INFO, "aica: software AICA up -- 64 channels, %d Hz\n", AICA_RATE);
    return 0;
}
