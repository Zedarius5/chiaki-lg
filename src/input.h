#pragma once

#include <SDL2/SDL.h>
#include <chiaki/session.h>
#include <chiaki/controller.h>

typedef struct InputContext InputContext;

InputContext *input_init(void);
void          input_fini(InputContext *ctx);

// Set the active chiaki session so the evdev reader thread can push
// controller state updates directly (bypassing SDL's joystick subsystem).
// Call this after chiaki_session_start() succeeds.
void input_set_session(InputContext *ctx, ChiakiSession *session);

// Running count of gamepad button presses (any button).  Compare two readings
// to tell whether a button was pressed in between.  While no session is set,
// the D-pad, Cross and Circle are also delivered to SDL as arrow keys,
// Enter and Escape so menus work with the controller.
unsigned input_button_presses(InputContext *ctx);

// True (once) after the player held L1+R1+L3+R3 during a stream, meaning
// "end the stream and go back to the main menu".
bool input_take_menu_request(InputContext *ctx);

// Handle SDL keyboard events from the TV remote only.
// Gamepad buttons/axes are handled internally via direct evdev + EVIOCGRAB.
void input_handle_event(SDL_Event *ev, InputContext *ctx, ChiakiSession *session);
