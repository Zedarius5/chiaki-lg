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

// ── DualSense rumble, adaptive triggers and lightbar ───────────────────────
// Only does anything when a DualSense is connected over Bluetooth and its raw
// HID node could be opened.  Safe to call from any thread; reports are sent
// from the input thread.

// True when a DualSense's raw HID node is open (so the PS5 should be told the
// controller is a DualSense).
bool input_dualsense_connected(InputContext *ctx);

// Whether effects may be sent at all (the "DualSense Effects" setting).  Off
// by default: then nothing is ever written to the controller.
void input_ds_allow(InputContext *ctx, bool allow);
// CHIAKI_EVENT_TRIGGER_EFFECTS.
void input_ds_trigger_effects(InputContext *ctx,
                              uint8_t type_left,  const uint8_t left[10],
                              uint8_t type_right, const uint8_t right[10]);
// CHIAKI_EVENT_RUMBLE (left = low-frequency, right = high-frequency motor).
void input_ds_rumble(InputContext *ctx, uint8_t left, uint8_t right);
// One frame from the session's haptics sink (stereo int16), played as rumble.
void input_ds_haptics_frame(InputContext *ctx, const uint8_t *buf, size_t size);
// CHIAKI_EVENT_LED_COLOR.
void input_ds_led(InputContext *ctx, const uint8_t rgb[3]);
// CHIAKI_EVENT_HAPTIC_INTENSITY / CHIAKI_EVENT_TRIGGER_INTENSITY.
void input_ds_haptic_intensity(InputContext *ctx, ChiakiDualSenseEffectIntensity v);
void input_ds_trigger_intensity(InputContext *ctx, ChiakiDualSenseEffectIntensity v);
// True (once) when effects were just switched off because the TV doesn't pass
// the controller's full input reports through.  The controller then needs
// turning off and on again; the app should say so.
bool input_ds_take_notice(InputContext *ctx);
// End of a stream: loosen the triggers, stop the motors, reset intensities.
void input_ds_reset(InputContext *ctx);

// ── Rumble test (Settings > DualSense Rumble Test) ─────────────────────────
// Sends test patterns straight to the DualSense, outside a stream, and
// watches whether the controller keeps sending input.  Works whatever the
// "DualSense Effects" setting says.  Every step is logged as "[RTEST]".
typedef enum {
    DS_TEST_IDLE,      // nothing run yet
    DS_TEST_RUNNING,
    DS_TEST_PASSED,    // ran its full time and the controller kept talking
    DS_TEST_SILENT,    // the controller stopped sending input
    DS_TEST_NO_FULL,   // the controller never switched to full reports
    DS_TEST_STOPPED,   // stopped by the user
    DS_TEST_NO_PAD,    // no DualSense raw HID node open
} DsTestResult;

typedef struct {
    bool     present;          // a DualSense hidraw node is open
    char     path[32];
    bool     full_mode;        // full (0x31) reports arriving
    unsigned full, simple;     // raw input reports received
    unsigned writes, write_errors;
    long     slowest_write_ms;
    long     ms_since_full;    // -1: none yet
    int      test;             // index of the test (last or running), -1 = none
    DsTestResult result;
    long     elapsed_ms;       // of the test (frozen when it ends)
    unsigned test_writes;
    long     fail_ms;          // when it went silent, from the test start
    char     probe[96];        // what the controller said when asked after it went silent
    uint32_t buttons;          // live controller state
    int16_t  lx, ly;
} DsTestStatus;

int         input_ds_test_count(void);
const char *input_ds_test_name(int i);
// While the test screen is open the controller doesn't drive the menus
// (the remote does), so pressing buttons only shows up as live input.
// Closing it stops a running test.
void        input_ds_test_open(InputContext *ctx, bool open);
void        input_ds_test_start(InputContext *ctx, int i);
void        input_ds_test_stop(InputContext *ctx);
void        input_ds_test_status(InputContext *ctx, DsTestStatus *out);

// Handle SDL keyboard events from the TV remote only.
// Gamepad buttons/axes are handled internally via direct evdev + EVIOCGRAB.
void input_handle_event(SDL_Event *ev, InputContext *ctx, ChiakiSession *session);
