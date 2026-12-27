#include <time.h>
/* testgame.c -- the game's side of the test build (see testsdl.c): where the boot goes, a clock that counts pictures, the random seed. */
#include <sc/scene.h>
#include <sc/scmanager.h>
#include <ft/fighter.h>
#include <gr/ground.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
extern int gTestSwaps;
extern void scManagerRunScene(void);
extern s32 *sSYUtilsRandomSeedPtr;
static int env(const char* n, int def) { const char* p = getenv(n); return p ? (int)strtol(p, 0, 0) : def; }
void T_scManagerRunScene(void) {
    int scene = env("SB_SCENE", -1), i, k[4] = { 0, 1, 6, 5 }, n = 0;
    SCBattleState* b = &gSCManagerTransferBattleState;
    if (getenv("SB_SEED")) *sSYUtilsRandomSeedPtr = env("SB_SEED", 1);
    if (scene >= 0) {
        const char* p = getenv("SB_KINDS"); if (!p) p = "0,1,6,5";
        while (n < 4 && *p) { char* e; k[n++] = (int)strtol(p, &e, 0); p = *e ? e + 1 : e; }
        b->game_rules = SCBATTLE_GAMERULE_STOCK; b->stocks = env("SB_STOCKS", 2) - 1; b->time_limit = SCBATTLE_TIMELIMIT_INFINITE; b->pl_count = env("SB_MAN", 0) ? 1 : 0; b->cp_count = n - b->pl_count;
        b->gkind = env("SB_STAGE", 0); b->is_reset_players = FALSE;
        if (env("SB_ITEMS", 0)) { b->item_toggles = ~(u32)0; b->item_appearance_rate = nSCBattleItemSwitchVeryHigh; }
        for (i = 0; i < 4; i++) { SCPlayerData* d = &b->players[i];
            d->pkind = i >= n ? nFTPlayerKindNot : i == 0 && env("SB_MAN", 0) ? nFTPlayerKindMan : nFTPlayerKindCom; d->fkind = i < n ? k[i] : nFTKindNull;
            d->team = d->player = d->tag = d->color = i; d->costume = d->shade = 0; d->level = env("SB_LEVEL", 9); d->handicap = 5; d->stock_count = b->stocks; }
        gSCManagerSceneData.gkind = gSCManagerSceneData.maps_vsmode_gkind = b->gkind;
        gSCManagerSceneData.player = 0; gSCManagerSceneData.fkind = k[0]; gSCManagerSceneData.spgame_stage = env("SB_1P", 0);
        gSCManagerSceneData.demo_fkind[0] = k[0]; gSCManagerSceneData.demo_fkind[1] = k[1];
        gSCManagerSceneData.scene_curr = scene; gSCManagerSceneData.scene_prev = env("SB_PREV", nSCKindTitle);
    }
    scManagerRunScene();
}
/* 60 pictures a second; something that waits for a time to come sees it come */
uint64_t T_timer_us_gettime64(void) { static int real = -1; if (real < 0) real = env("SB_PACE", 0); if (real) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000000ull + ts.tv_nsec / 1000; }
    static uint64_t n, extra; static int at; if (at != gTestSwaps) { at = gTestSwaps; n = 0; } n++; if (n > 400) extra += 8000; return 1000000 + (uint64_t)gTestSwaps * 16667 + (n < 400 ? n : 400) + extra; }
