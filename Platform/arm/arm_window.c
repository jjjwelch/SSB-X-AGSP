/* arm_window.c -- SDL2 on KMSDRM: a full-screen window and an OpenGL ES 2 context on the Mali-400 (libmali.so.1). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <SDL.h>

#include "arm_glue.h"
#include "arm_window.h"

static SDL_Window *sWin;
static SDL_GLContext sCtx;

int arm_window_open(int *w, int *h)
{
    int dw = 0, dh = 0;

    if (sWin != NULL)
    {
        SDL_GL_GetDrawableSize(sWin, w, h);
        return 0;
    }
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    /* the pads: the pad layer (kos_maple_arm.c) reads SDL's joysticks and game controllers */
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) != 0)
    {
        arm_log("window: SDL video init failed: %s\n", SDL_GetError());
        return -1;
    }
    if (SDL_GL_LoadLibrary("libmali.so.1") != 0)
        arm_log("window: libmali.so.1: %s (trying the default GL library)\n", SDL_GetError());
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);      /* the picture has its own off-screen target */
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    sWin = SDL_CreateWindow("Super Smash Bros.", 0, 0, 0, 0,
                            SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_SHOWN);
    if (sWin == NULL)
    {
        arm_log("window: SDL_CreateWindow failed: %s\n", SDL_GetError());
        return -1;
    }
    sCtx = SDL_GL_CreateContext(sWin);
    if (sCtx == NULL)
    {
        arm_log("window: no ES2 context: %s\n", SDL_GetError());
        return -1;
    }
    SDL_GL_MakeCurrent(sWin, sCtx);
    SDL_ShowCursor(SDL_DISABLE);
    SDL_GL_SetSwapInterval(arm_cfg_int("novsync", 0) ? 0 : 1);
    SDL_GL_GetDrawableSize(sWin, &dw, &dh);
    if (dw <= 0 || dh <= 0)
        SDL_GetWindowSize(sWin, &dw, &dh);
    *w = dw;
    *h = dh;
    arm_log("window: %dx%d, %s\n", dw, dh, SDL_GetCurrentVideoDriver());
    return 0;
}

void arm_window_swap(void)
{
    SDL_GL_SwapWindow(sWin);
}

void *arm_window_proc(const char *name)
{
    return SDL_GL_GetProcAddress(name);
}
