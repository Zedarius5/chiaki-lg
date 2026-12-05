#pragma once

#include <stdbool.h>
#include <SDL2/SDL.h>
#include <chiaki/log.h>
#include "config.h"

typedef enum {
    UI_RESULT_CONNECT,      // user chose to connect
    UI_RESULT_QUIT,         // user dismissed the setup/launcher screen
    UI_RESULT_ERROR,
} UIResult;

// Minimal fullscreen loading screen (SDL renderer).
// Call once per tick while you're doing blocking startup work.
// This draws, but does NOT call SDL_RenderPresent().
void ui_render_loading(SDL_Renderer *renderer, const char *base_text);

// Fullscreen message (e.g. why a connection failed).  Title is drawn large,
// detail may contain '\n' for multiple lines.  Does NOT call SDL_RenderPresent().
void ui_render_message(SDL_Renderer *renderer, const char *title, const char *detail);

// Show the launcher/setup screen.
// Displayed on every launch. Lets the user:
//  - enter PS5 IP address
//  - import chiaki-ng config (chiaki-ng-Default.ini) into config.json
//  - connect to start the stream
UIResult ui_run_registration(SDL_Renderer *renderer, AppConfig *cfg,
                             const char *config_path, ChiakiLog *log);

// Draw a semi-transparent stats overlay on top of the current frame.
// This draws, but does NOT call SDL_RenderPresent().
void ui_render_stats_overlay(SDL_Renderer *renderer, const char *text);

// Draw temporary pop up at launch for stats overlay
void ui_render_hint(SDL_Renderer *r, const char *text, float opacity);

// The remote's Back key as SDL-webOS reports it (SDL_SCANCODE_WEBOS_BACK = 482,
// keycode 0x400001E2), standard SDL "AC Back", or Escape (which input.c sends
// for Circle on the controller in menus).  Back only reaches the app because
// main.c claims it with SDL_WEBOS_ACCESS_POLICY_KEYS_BACK.
static inline bool ui_is_back_key(const SDL_Keysym *k)
{
    return k->scancode == (SDL_Scancode)482 ||
           k->sym == SDLK_AC_BACK || k->sym == SDLK_ESCAPE;
}