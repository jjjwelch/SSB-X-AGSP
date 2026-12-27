/* kos_maple_arm.c -- the Dreamcast's maple bus on the console's pads (SDL joysticks).
 * See Platform/arm/dc/maple.h for the device layout.
 *
 * Which pad button is which N64 button comes from buttons.txt (arm_padmap.h; the AGSP Game Tool's Controls tab writes
 * it), or from the built-in layout. The game itself reads a Dreamcast pad (src/dc/input.c), so the N64 buttons are
 * put on the Dreamcast pad the way that file takes them:
 *
 *   A -> CONT_A (attack)   B -> CONT_X (special)   Z -> left trigger (shield)   R -> right trigger (grab)
 *   C-up / C-down -> CONT_Y / CONT_B (jump). Outside a match they press CONT_A instead: Cross confirms in menus.
 *   D-pad (and C-left/right, L) -> the D-pad, which the game turns into taunt / costume pick by scene
 *   Start -> CONT_START
 *
 * Smash attack: the game has no smash button, a smash is Attack with the stick flicked. The "sel" button (Triangle)
 * presses Attack and snaps the stick to full tilt for a few frames, in the direction held (or the way the fighter last
 * faced). The second stick does the same past 60% of its travel and keeps Attack held while it stays there.
 *
 * Every pad is a player: the ones plugged in or paired come first, in SDL's order, then the console's own two (always listed first by the system). Jump pack: each pad's rumble. Memory card: port A unit 2
 * always (the save folder, kos_vmu_arm.c). */
#define _GNU_SOURCE
#include <SDL2/SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/maple/purupuru.h>
#include <kos/dbglog.h>
#include <sc/scmanager.h>
#include <sc/sctypes.h>
#include "arm_glue.h"
#include "input.h"

#define PADS 4
#define MAXSRC 8

typedef struct {
    SDL_JoystickID id;
    SDL_GameController *gc;
    SDL_Joystick *js;
    int stock;
    int kind;       /* K_CONSOLE, K_PS4 or K_PAD: the buttons.txt section */
    int idx;        /* SDL's device index (for the log) */
    uint32_t prev;
} Src;

static Src sSrc[MAXSRC];
static int sSrcN;
static int sSeen = -1;

#include "arm_padmap.h"

typedef struct {
    maple_device_t cont;        /* unit 0 */
    maple_device_t puru;        /* unit 1 */
    cont_state_t state;
    int facing;                 /* the way the fighter last faced: -1 left, +1 right */
    uint64_t snapUntil, snapMs; /* the stick snap of the left-hand smash */
    int snapX, snapY, rsOn, rsSnapUntilSet;
    uint64_t rsSnapUntil;
    int rsX, rsY;
    uint32_t selPrev;
} Pad;

static Pad sPads[PADS];
static maple_device_t sCard;
static int sReady;

static int IsStock(int idx)
{
    const char *n = SDL_JoystickNameForIndex(idx);

    return (n && (strstr(n, "ShanWan") || strstr(n, "Shanwan") || strstr(n, "SHANWAN"))) ||
           SDL_JoystickGetDeviceVendor(idx) == 0x20bc;
}

static void CloseSources(void)
{
    int i;

    for (i = 0; i < sSrcN; i++)
    {
        if (sSrc[i].gc)
            SDL_GameControllerClose(sSrc[i].gc);
        else if (sSrc[i].js)
            SDL_JoystickClose(sSrc[i].js);
    }
    sSrcN = 0;
}

static void Rescan(void)
{
    int i, n = SDL_NumJoysticks();

    if (!sMapsLoaded)
        load_maps();
    CloseSources();
    for (i = 0; i < n && sSrcN < MAXSRC; i++)
    {
        Src *s = &sSrc[sSrcN];

        memset(s, 0, sizeof(*s));
        s->stock = IsStock(i);
        s->idx = i;
        s->kind = s->stock ? K_CONSOLE : (SDL_JoystickGetDeviceVendor(i) == 0x054c ? K_PS4 : K_PAD);
        if (SDL_IsGameController(i))
            s->gc = SDL_GameControllerOpen(i);
        /* The built-in layout reads a DualSense by SDL's standard button names (Square = X, Cross = A, ...), the way
         * the first build did and as every other pad is read; only a buttons.txt from the Game Tool's Controls tab
         * speaks the [ps4] section's raw button numbers. */
        if (s->kind == K_PS4 && s->gc && !sHaveButtonsFile)
            s->kind = K_PAD;
        s->js = s->gc ? SDL_GameControllerGetJoystick(s->gc) : SDL_JoystickOpen(i);
        if (!s->js)
            continue;
        s->id = SDL_JoystickInstanceID(s->js);
        sSrcN++;
    }
    /* player 1 is the first pad that isn't the console's own; those follow */
    {
        Src tmp[MAXSRC];
        int k, m = 0;

        for (k = 0; k < sSrcN; k++)
            if (!sSrc[k].stock) tmp[m++] = sSrc[k];
        for (k = 0; k < sSrcN; k++)
            if (sSrc[k].stock) tmp[m++] = sSrc[k];
        memcpy(sSrc, tmp, sizeof(Src) * sSrcN);
    }
    if (sSeen != n)
    {
        arm_log("pad: %d joystick(s) seen\n", n);
        for (i = 0; i < n; i++)
            arm_log("pad: #%d \"%s\" %04x:%04x is a gamecontroller: %d (%s)\n", i,
                    SDL_JoystickNameForIndex(i) ? SDL_JoystickNameForIndex(i) : "?", SDL_JoystickGetDeviceVendor(i),
                    SDL_JoystickGetDeviceProduct(i), SDL_IsGameController(i) ? 1 : 0,
                    IsStock(i) ? "[console]" : (SDL_JoystickGetDeviceVendor(i) == 0x054c ? "[ps4]" : "[pad]"));
        for (i = 0; i < sSrcN; i++)
            arm_log("pad: player %d is #%d\n", i + 1, sSrc[i].idx);
        sSeen = n;
    }
}

void xbox_maple_init(void)
{
    int i;

    if (sReady)
        return;
    for (i = 0; i < PADS; i++)
    {
        Pad *p = &sPads[i];

        memset(p, 0, sizeof(*p));
        p->facing = 1;
        p->cont.valid = 1;
        p->cont.port = i;
        p->cont.unit = 0;
        p->cont.info.functions = MAPLE_FUNC_CONTROLLER;
        strncpy(p->cont.info.product_name, "Console Controller", sizeof(p->cont.info.product_name));
        p->cont.status = &p->state;
        p->puru.valid = 1;
        p->puru.port = i;
        p->puru.unit = 1;
        p->puru.info.functions = MAPLE_FUNC_PURUPURU;
        strncpy(p->puru.info.product_name, "Console Controller Rumble", sizeof(p->puru.info.product_name));
    }
    memset(&sCard, 0, sizeof(sCard));
    sCard.valid = 1;
    sCard.port = 0;
    sCard.unit = 2;
    sCard.info.functions = MAPLE_FUNC_MEMCARD;
    strncpy(sCard.info.product_name, "Console Memory", sizeof(sCard.info.product_name));
    sReady = 1;
}

/* SDL joystick state is only current after its event pump; the window's HandleEvents is the game thread's one place
 * for it, once a frame (arm_window.c calls xbox_maple_poll) */
void xbox_maple_poll(void)
{
    static uint64_t lastCheck, lastPump;
    uint64_t now = arm_now_ms();

    if (now != lastPump && SDL_WasInit(SDL_INIT_EVENTS))
    {
        lastPump = now;
        SDL_PumpEvents();
        SDL_JoystickUpdate();
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);     /* state is read directly; the queue is never drained otherwise */
    }
    if (sSeen < 0 || (now - lastCheck > 1000 && SDL_NumJoysticks() != sSrcN && SDL_WasInit(SDL_INIT_JOYSTICK)))
    {
        lastCheck = now;
        if (SDL_WasInit(SDL_INIT_JOYSTICK))
            Rescan();
    }
}

maple_device_t *maple_enum_dev(int p, int u)
{
    if (p < 0 || p >= PADS)
        return NULL;
    if (!sReady)
        xbox_maple_init();
    xbox_maple_poll();
    if (p == 0 && u == 2)
        return &sCard;
    if (p >= sSrcN)
        return NULL;
    if (u == 0)
        return &sPads[p].cont;
    if (u == 1)
        return &sPads[p].puru;
    return NULL;
}

maple_device_t *maple_enum_type(int n, uint32_t func)
{
    int p, u, seen = 0;

    for (p = 0; p < PADS; p++)
        for (u = 0; u < 3; u++)
        {
            maple_device_t *d = maple_enum_dev(p, u);

            if (d != NULL && (d->info.functions & func))
            {
                if (seen == n)
                    return d;
                seen++;
            }
        }
    return NULL;
}

static int Axis(int v, int dead)
{
    int a = abs(v), out;

    if (a < dead)
        return 0;
    out = (int)((long)(a - dead) * 127 / (32767 - dead));
    if (out > 127)
        out = 127;
    return v < 0 ? -out : out;
}

static int InMatch(void)
{
    int ctx = sy_input_dpad_context(gSCManagerSceneData.scene_curr,
                                    gSCManagerBattleState != NULL ? gSCManagerBattleState->game_status : -1);

    return ctx == SY_DPAD_TAUNT || (gSCManagerBattleState != NULL && gSCManagerBattleState->game_status == 1 && ctx != SY_DPAD_SELECT);
}

/* Cross is Jump for the whole of a battle scene, whatever the match state is at the moment (the game's status is not Go
 * at the start, after a pause, or while a result shows, and a Cross that turned into Attack there was the bug). The
 * menus between matches are other scenes, where Cross confirms. */
static int InBattleScene(void)
{
    switch (gSCManagerSceneData.scene_curr)
    {
        case nSCKindVSBattle:
        case nSCKind1PGame:
        case nSCKind1PBonusStage:
        case nSCKind1PTrainingMode:
            return 1;
        default:
            break;
    }
    /* the 1P ladder runs its fights inside one router scene, so scene_curr never says "battle" there: a live battle
     * state (waiting, going, paused, ending) outside the character selects does */
    if (gSCManagerBattleState != NULL && gSCManagerBattleState->game_status >= 0 && gSCManagerBattleState->game_status <= 3 &&
        sy_input_dpad_context(gSCManagerSceneData.scene_curr, -1) != SY_DPAD_SELECT)
        return 1;
    return 0;
}

#define SMASH_MS 100

void *maple_dev_status(maple_device_t *dev)
{
    Pad *p;
    const Src *s;
    cont_state_t *st;
    unsigned act = 0;
    int k, a, bx = 0, by = 0, rx = 0, ry = 0, match, sx, sy;
    uint64_t now = arm_now_ms();
    uint32_t b = 0;

    if (dev == NULL || dev->unit != 0 || dev->port < 0 || dev->port >= PADS || dev->port >= sSrcN)
        return NULL;
    p = &sPads[dev->port];
    s = &sSrc[dev->port];
    st = &p->state;
    memset(st, 0, sizeof(*st));
    {
        const Map *m = &sMap[s->kind];

        log_presses((Src *)s);
        for (a = 0; a < NACT; a++)
            if (list_down(s, &m->act[a]))
                act |= sActs[a].mask;
        src_stick(s, m->stick, &bx, &by);
        src_stick(s, m->stick2, &rx, &ry);
    }
    match = InMatch();

    if (act & PM_A)
        b |= CONT_A;
    if (act & PM_B)
        b |= CONT_X;
    if (act & (PM_CU | PM_CD))
        b |= (match || InBattleScene()) ? ((act & PM_CU ? CONT_Y : 0) | (act & PM_CD ? CONT_B : 0)) : CONT_A;
    if (act & PM_START)
        b |= CONT_START;
    if (act & (PM_DU | PM_DD | PM_DL | PM_DR | PM_CL | PM_CR | PM_L))
    {
        if (act & PM_DU) b |= CONT_DPAD_UP;
        if (act & PM_DD) b |= CONT_DPAD_DOWN;
        if (act & (PM_DL | PM_CL)) b |= CONT_DPAD_LEFT;
        if (act & (PM_DR | PM_CR)) b |= CONT_DPAD_RIGHT;
        if ((act & PM_L) && match) b |= CONT_DPAD_UP;
    }
    st->ltrig = (act & PM_Z) ? 255 : 0;
    st->rtrig = (act & PM_R) ? 255 : 0;
    sx = Axis(bx, 5000);
    sy = Axis(by, 5000);
    if (sx)
        p->facing = sx > 0 ? 1 : -1;

    /* the left-hand smash: Attack and a full-tilt stick for a few frames, on the press */
    if ((act & PM_SEL) && !(p->selPrev & 1))
    {
        p->snapUntil = now + SMASH_MS;
        if (abs(sx) > 40 || abs(sy) > 40)
        {
            if (abs(sx) >= abs(sy)) { p->snapX = sx > 0 ? 127 : -127; p->snapY = 0; }
            else { p->snapX = 0; p->snapY = sy > 0 ? 127 : -127; }
        }
        else { p->snapX = p->facing * 127; p->snapY = 0; }
    }
    p->selPrev = (act & PM_SEL) ? 1 : 0;
    if (now < p->snapUntil)
    {
        b |= CONT_A;
        sx = p->snapX;
        sy = p->snapY;
    }
    /* the second stick: past 60% it attacks, and keeps attacking while held; the first frames flick that way */
    {
        int ax = Axis(rx, 5000), ay = Axis(ry, 5000);
        int on = (abs(ax) * 100 / 127 > 60) || (abs(ay) * 100 / 127 > 60);

        if (on)
        {
            b |= CONT_A;
            if (!p->rsOn)
            {
                p->rsOn = 1;
                p->rsSnapUntil = now + SMASH_MS;
                if (abs(ax) >= abs(ay)) { p->rsX = ax > 0 ? 127 : -127; p->rsY = 0; }
                else { p->rsX = 0; p->rsY = ay > 0 ? 127 : -127; }
            }
            if (now < p->rsSnapUntil)
            {
                sx = p->rsX;
                sy = p->rsY;
            }
        }
        else
            p->rsOn = 0;
    }
    st->buttons = b;
    st->joyx = sx;
    st->joyy = sy;       /* maple: +y down, as SDL's axes */
    (void)k;
    return st;
}

/* ================================================================ rumble */

int purupuru_rumble(maple_device_t *dev, const purupuru_effect_t *effect)
{
    const Src *s;
    unsigned speed;

    if (dev == NULL || effect == NULL || dev->unit != 1 || dev->port < 0 || dev->port >= PADS)
        return MAPLE_EINVALID;
    if (dev->port >= sSrcN)
        return MAPLE_EFAIL;
    s = &sSrc[dev->port];
    speed = (unsigned)((effect->fpow > 7 ? 7 : effect->fpow) * 65535u / 7u);
    if (s->js)
        SDL_JoystickRumble(s->js, (Uint16)speed, (Uint16)(speed / 2), speed ? 120 : 0);
    return MAPLE_EOK;
}

int purupuru_rumble_raw(maple_device_t *dev, uint32_t effect)
{
    purupuru_effect_t e;

    e.raw = effect;
    return purupuru_rumble(dev, &e);
}

void xbox_maple_rumble_pump(void) {}
