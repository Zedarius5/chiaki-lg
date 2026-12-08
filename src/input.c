#include "input.h"
#include "app_log.h"
#include "dualsense.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <errno.h>

#include <sys/ioctl.h>
#include <sys/select.h>
#include <time.h>
#include <linux/input.h>
#include <linux/hidraw.h>
#include <sys/inotify.h>

// ── Fallback defines for old kernel headers (pre-3.16 webOS sysroot) ──────────
// These gamepad layout aliases were added in Linux 3.16.
// The webOS toolchain sysroot ships with older headers that only have BTN_A/B/X/Y.
#ifndef BTN_SOUTH
#define BTN_SOUTH    0x130   /* BTN_A  — Cross / A  */
#endif
#ifndef BTN_EAST
#define BTN_EAST     0x131   /* BTN_B  — Circle / B */
#endif
#ifndef BTN_NORTH
#define BTN_NORTH    0x133   /* BTN_X  — Square / X     (confusingly, kernel maps Xbox-X to NORTH) */
#endif
#ifndef BTN_WEST
#define BTN_WEST     0x134   /* BTN_Y  — Triangle / Y   (confusingly, kernel maps Xbox-Y to WEST)  */
#endif
#ifndef BTN_DPAD_UP
#define BTN_DPAD_UP    0x220
#define BTN_DPAD_DOWN  0x221
#define BTN_DPAD_LEFT  0x222
#define BTN_DPAD_RIGHT 0x223
#endif
#ifndef BTN_RECORD
#define BTN_RECORD     0x167   /* Xbox Series X|S capture/share button */
#endif

#include <chiaki/controller.h>

// ── webOS magic key codes (TV remote via SDL_KEYDOWN) ─────────────────────────
#define WEBOS_KEY_UP        1073741906
#define WEBOS_KEY_DOWN      1073741905
#define WEBOS_KEY_LEFT      1073741904
#define WEBOS_KEY_RIGHT     1073741903
#define WEBOS_KEY_OK        13
#define WEBOS_KEY_RED       403
#define WEBOS_KEY_GREEN     404
#define WEBOS_KEY_YELLOW    405
#define WEBOS_KEY_BLUE      406

// ── Evdev bit-test helper ──────────────────────────────────────────────────────
#define EVDEV_BITS_TEST(arr, bit) \
    (((arr)[(bit) / 8]) & (1 << ((bit) % 8)))

// ── Per-device state ───────────────────────────────────────────────────────────
#define MAX_GAMEPADS 4

// ── Touchpad chord: Select+Start → Touchpad (for Xbox controllers) ──────────
// When Select or Start is pressed alone, we defer emitting SHARE/OPTIONS for
// up to CHORD_WINDOW_MS to see if the other button follows.  If both arrive
// within the window → emit TOUCHPAD instead.  BTN_RECORD (Xbox Series capture
// button) maps directly to TOUCHPAD with no deferral.
#define CHORD_WINDOW_MS 100

typedef struct {
    bool            select_held;    // physical Select is currently down
    bool            start_held;     // physical Start is currently down
    bool            chord_active;   // chord detected → TOUCHPAD is pressed
    uint16_t        pending_btn;    // BTN_SELECT or BTN_START (0 = none)
    struct timespec pending_ts;     // when the pending button was pressed
    uint32_t        tap_pending;    // chiaki button bit needing immediate release after tap
} ChordState;

// How a controller reports its buttons and axes.  This differs by controller
// AND by which kernel driver the TV uses for it.
typedef enum {
    // Linux standard gamepad layout (hid-sony DS4, hid-playstation DualSense,
    // xpad): BTN_SOUTH.., right stick on ABS_RX/RY, analog L2/R2 on ABS_Z/RZ.
    LAYOUT_STANDARD,
    // Xbox Wireless through webOS's HID driver (as found by the original
    // author): right stick on ABS_Z/RZ, triggers on ABS_GAS/ABS_BRAKE.
    LAYOUT_XBOX_WEBOS,
    // A Sony controller (DualSense, or DS4 on some kernels) handled by the
    // kernel's generic HID driver — common on TVs whose kernel predates the
    // DualSense driver (Linux 5.12).  Buttons are numbered upward from a base
    // code in Sony's report order (base is BTN_GAMEPAD/0x130 when the device
    // describes itself as a gamepad, BTN_TRIGGER/0x120 as a joystick); right
    // stick on ABS_Z/RZ, L2/R2 on ABS_RX/RY.
    LAYOUT_SONY_GENERIC,
} PadLayout;

static const char *layout_name(PadLayout l)
{
    switch (l) {
    case LAYOUT_XBOX_WEBOS:   return "xbox-webos";
    case LAYOUT_SONY_GENERIC: return "sony-generic-hid";
    default:                  return "standard";
    }
}

typedef struct {
    int  fd;
    char path[64];
    char name[128];
    PadLayout layout;
    uint16_t  vendor;
    uint16_t  btn_base;   // LAYOUT_SONY_GENERIC: code of the first button (Square)
    int  abs_min[ABS_CNT];
    int  abs_max[ABS_CNT];
    ChordState chord;
} GamepadDev;

#define SONY_VENDOR_ID  0x054c
#define RESCAN_MS       5000   // fallback poll, only used without inotify
#define MAX_SEEN        32     // devices already reported in the log

// The PS5 sends haptics as audio (10 ms frames).  On Bluetooth they become
// rumble, averaged over 30 ms like chiaki-ng does, so the controller isn't
// flooded with reports.
// Haptics → rumble updates at most this often, and only when the strength
// changes noticeably: every output report is Bluetooth traffic the TV's
// shared Wi-Fi/Bluetooth radio has to carry next to the video stream.
#define HAPTIC_INTERVAL_MS       60
#define HAPTIC_FRAMES_PER_RUMBLE 6
#define RUMBLE_MIN_CHANGE        24     // of 255
#define DS_STALL_MS              1000   // full reports normally arrive every ~8 ms

// Give up on effects if the controller's full input reports don't arrive
// this long after the first effects report (see ds_watchdog()).
#define DS_ENHANCED_TIMEOUT_MS 2000

// DualSense raw HID channel: effects out, full input reports in.
typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t  cond;          // wakes the writer thread
    pthread_t       writer;
    bool            writer_running;

    int      fd;            // /dev/hidrawN of a DualSense (reader), or -1
    int      wfd;           // dup of fd, owned by the writer thread
    char     path[32];
    bool     enhanced;      // full reports arriving: input is read here
    bool     written;       // at least one effects report was sent
    bool     disabled;      // full reports never came: no effects this run
    bool     allowed;       // the "DualSense Effects" setting
    volatile bool notice;   // tell the player (read by input_ds_take_notice)
    bool     led_setup;     // lightbar released from its pairing animation
    bool     activated;     // feature reports read (see ds_activate())
    bool     vibration_v2;  // rumble format: v2 unless the firmware is old
    uint8_t  seq;
    struct timespec first_write, last_stats;
    struct timespec enhanced_since, last_state_log;
    struct timespec last_full;          // last full input report (reader thread)

    // Diagnostics
    unsigned evdev_events, hid_simple, hid_full, bad_reports;
    unsigned writes, write_errors;
    long     slowest_write_ms;
    unsigned kinds[8];      // (report id << 16 | size) already logged
    int      num_kinds;

    // Requests from chiaki's threads, sent by the writer thread.
    bool     trig_dirty;
    uint8_t  trig_left[11], trig_right[11];   // type + 10 parameter bytes
    bool     rumble_dirty;
    uint8_t  rumble_left, rumble_right;
    uint8_t  sent_left, sent_right;     // motors as last sent
    unsigned haptic_dropped;            // frames skipped because the lock was busy
    bool     led_dirty;
    uint8_t  led[3];
    int      trigger_intensity;   // 0x00 / 0x60 / 0x90, or -1 = off
    int      rumble_intensity;    // 0x00 / 0x02 / 0x03, or -1 = off
    uint32_t haptic_sum;
    unsigned haptic_frames;
    bool     haptic_on;
    struct timespec haptic_tick;

    // Rumble test (Settings > DualSense Rumble Test), see ds_test_report().
    int      test;              // running or last test, -1 = none
    DsTestResult test_result;
    bool     test_screen;       // test screen open: controller doesn't drive menus
    int      test_step;         // reports the test has sent
    unsigned test_writes;
    struct timespec test_start, test_next, test_end;
    long     test_fail_ms;
    bool     test_off;          // send "motors off" once the test has ended
    bool     test_probe;        // ask the controller something after it went silent
    char     test_probe_msg[96];

    // Full reports stopped (reader thread), to log it if they come back.
    bool     stalled;
    struct timespec stalled_at;

    // The last effects reports sent, logged when the controller goes silent.
    struct { struct timespec t; uint8_t f0, f1, f2, left, right; } recent[8];
    unsigned recent_n;
} DsState;

struct InputContext {
    ChiakiControllerState state;
    pthread_mutex_t       state_mutex;

    GamepadDev    pads[MAX_GAMEPADS];
    int           num_pads;   // slots in use (fd may be -1 after a disconnect)

    // "path|name" of every input device already described in the log, so the
    // periodic rescan doesn't repeat itself.
    char          seen[MAX_SEEN][200];
    int           num_seen;
    struct timespec last_scan;

    // Notified when /dev/input gains a device (or its permissions change),
    // so we only rescan when something actually connects.  -1 = unavailable.
    int           inotify_fd;

    pthread_t     reader_thread;
    volatile bool running;

    ChiakiSession *session;

    // Menu support: button bits from the last delivered state (to spot new
    // presses) and a running count of presses, read by input_button_presses().
    uint32_t      prev_buttons;
    volatile unsigned press_count;

    // Set when L1+R1+L3+R3 are held together during a stream.
    volatile bool menu_request;

    DsState       ds;
};

// Controller shortcut to leave the stream: unlikely in normal play.
#define MENU_COMBO (CHIAKI_CONTROLLER_BUTTON_L1 | CHIAKI_CONTROLLER_BUTTON_R1 | \
                    CHIAKI_CONTROLLER_BUTTON_L3 | CHIAKI_CONTROLLER_BUTTON_R3)

// ── Normalize evdev ABS value → int16 ─────────────────────────────────────────
static int16_t normalize_axis(int val, int min, int max)
{
    if (max == min) return 0;
    int32_t scaled = (int32_t)(((int64_t)(val - min) * 65534) / (max - min)) - 32767;
    if (scaled >  32767) scaled =  32767;
    if (scaled < -32768) scaled = -32768;
    return (int16_t)scaled;
}

// ── Monotonic clock helper ─────────────────────────────────────────────────────
static void get_monotonic(struct timespec *ts)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
}

static long ms_elapsed(const struct timespec *from)
{
    struct timespec now;
    get_monotonic(&now);
    return (now.tv_sec - from->tv_sec) * 1000L +
           (now.tv_nsec - from->tv_nsec) / 1000000L;
}

// ── Flush a deferred chord-pending button as its normal mapping ───────────────
static void chord_flush_pending(ChiakiControllerState *st, ChordState *ch)
{
    if (ch->pending_btn == BTN_SELECT) {
        st->buttons |= CHIAKI_CONTROLLER_BUTTON_SHARE;
        app_log("[INPUT] Chord timeout — flushing Select as Share\n");
    } else if (ch->pending_btn == BTN_START) {
        st->buttons |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
        app_log("[INPUT] Chord timeout — flushing Start as Options\n");
    }
    ch->pending_btn = 0;
}

// ── Map evdev EV_KEY → chiaki button (with Select+Start chord detection) ─────
// Returns true if state was modified, false otherwise.
static bool apply_key_event(ChiakiControllerState *st, GamepadDev *pad,
                            uint16_t code, int32_t val)
{
    bool pressed = (val != 0);
    ChordState *ch = &pad->chord;

    // ── Sony controller on the generic HID driver ────────────────────────────
    // Buttons arrive as btn_base + index, in the order of Sony's report:
    // Square, Cross, Circle, Triangle, L1, R1, L2, R2, Create/Share, Options,
    // L3, R3, PS, Touchpad click, Mute.
    if (pad->layout == LAYOUT_SONY_GENERIC) {
        static const uint32_t SONY_GENERIC_MAP[] = {
            CHIAKI_CONTROLLER_BUTTON_BOX,       // +0  Square
            CHIAKI_CONTROLLER_BUTTON_CROSS,     // +1  Cross
            CHIAKI_CONTROLLER_BUTTON_MOON,      // +2  Circle
            CHIAKI_CONTROLLER_BUTTON_PYRAMID,   // +3  Triangle
            CHIAKI_CONTROLLER_BUTTON_L1,        // +4
            CHIAKI_CONTROLLER_BUTTON_R1,        // +5
            0,                                  // +6  L2 (analog axis used)
            0,                                  // +7  R2 (analog axis used)
            CHIAKI_CONTROLLER_BUTTON_SHARE,     // +8  Create / Share
            CHIAKI_CONTROLLER_BUTTON_OPTIONS,   // +9
            CHIAKI_CONTROLLER_BUTTON_L3,        // +10
            CHIAKI_CONTROLLER_BUTTON_R3,        // +11
            CHIAKI_CONTROLLER_BUTTON_PS,        // +12
            CHIAKI_CONTROLLER_BUTTON_TOUCHPAD,  // +13 touchpad click
            0,                                  // +14 Mute (not sent)
        };
        uint16_t base = pad->btn_base;
        if (code < base ||
            code >= base + sizeof(SONY_GENERIC_MAP) / sizeof(SONY_GENERIC_MAP[0]))
            return false;
        uint32_t b = SONY_GENERIC_MAP[code - base];
        if (!b)
            return false;
        if (pressed) st->buttons |= b;
        else         st->buttons &= ~b;
        return true;
    }

    // ── BTN_RECORD: Xbox Series capture button → Touchpad (direct, no chord) ─
    if (code == BTN_RECORD) {
        if (pressed) st->buttons |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
        else         st->buttons &= ~CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
        return true;
    }

    // ── Select / Start: chord detection for Touchpad ─────────────────────────
    if (code == BTN_SELECT || code == BTN_START) {
        bool is_select = (code == BTN_SELECT);

        if (pressed) {
            if (is_select) ch->select_held = true;
            else           ch->start_held  = true;

            // Check if the other button is already pending → chord!
            bool other_pending = (is_select && ch->pending_btn == BTN_START) ||
                                 (!is_select && ch->pending_btn == BTN_SELECT);
            bool other_held    = is_select ? ch->start_held : ch->select_held;

            if (other_pending || (other_held && ch->chord_active)) {
                // Chord detected — clear any individual presses, set touchpad
                st->buttons &= ~(CHIAKI_CONTROLLER_BUTTON_SHARE |
                                 CHIAKI_CONTROLLER_BUTTON_OPTIONS);
                st->buttons |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
                ch->chord_active = true;
                ch->pending_btn  = 0;
                app_log("[INPUT] Chord detected: Select+Start → Touchpad\n");
                return true;
            }

            // No chord yet — defer this button
            ch->pending_btn = code;
            get_monotonic(&ch->pending_ts);
            return false;  // don't send state yet; wait for chord window
        }
        else {
            // Release
            if (is_select) ch->select_held = false;
            else           ch->start_held  = false;

            if (ch->chord_active) {
                // Releasing one of the chord buttons → clear touchpad
                if (!ch->select_held && !ch->start_held) {
                    st->buttons &= ~CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
                    ch->chord_active = false;
                    app_log("[INPUT] Chord released: Touchpad cleared\n");
                }
                return true;
            }

            // If this button was still pending (quick tap+release before window),
            // flush it as a press; caller will send an immediate release via tap_pending.
            if (ch->pending_btn == code) {
                uint32_t btn_bit = is_select ? CHIAKI_CONTROLLER_BUTTON_SHARE
                                             : CHIAKI_CONTROLLER_BUTTON_OPTIONS;
                st->buttons |= btn_bit;
                ch->pending_btn  = 0;
                ch->tap_pending  = btn_bit;  // signal immediate release needed
                return true;
            }

            // Normal release (was already flushed as individual button)
            if (is_select) st->buttons &= ~CHIAKI_CONTROLLER_BUTTON_SHARE;
            else           st->buttons &= ~CHIAKI_CONTROLLER_BUTTON_OPTIONS;
            return true;
        }
    }

    // ── All other buttons: direct mapping ────────────────────────────────────
    uint32_t btn = 0;
    switch (code) {
    case BTN_SOUTH:      btn = CHIAKI_CONTROLLER_BUTTON_CROSS;    break;
    case BTN_EAST:       btn = CHIAKI_CONTROLLER_BUTTON_MOON;     break;
    case BTN_NORTH:      btn = CHIAKI_CONTROLLER_BUTTON_BOX;      break;
    case BTN_WEST:       btn = CHIAKI_CONTROLLER_BUTTON_PYRAMID;  break;
    case BTN_TL:         btn = CHIAKI_CONTROLLER_BUTTON_L1;       break;
    case BTN_TR:         btn = CHIAKI_CONTROLLER_BUTTON_R1;       break;
    case BTN_TL2: /* fall-through */ case BTN_TR2: return false;
    case BTN_MODE:       btn = CHIAKI_CONTROLLER_BUTTON_PS;       break;
    case BTN_THUMBL:     btn = CHIAKI_CONTROLLER_BUTTON_L3;       break;
    case BTN_THUMBR:     btn = CHIAKI_CONTROLLER_BUTTON_R3;       break;
    case BTN_DPAD_UP:    btn = CHIAKI_CONTROLLER_BUTTON_DPAD_UP;    break;
    case BTN_DPAD_DOWN:  btn = CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;  break;
    case BTN_DPAD_LEFT:  btn = CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;  break;
    case BTN_DPAD_RIGHT: btn = CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT; break;
    default: return false;
    }

    if (pressed) st->buttons |= btn;
    else         st->buttons &= ~btn;
    return true;
}

// ── Map evdev EV_ABS → chiaki sticks/triggers/dpad ────────────────────────────
static void apply_abs_event(ChiakiControllerState *st, GamepadDev *pad,
                             uint16_t code, int32_t val)
{
    int min = pad->abs_min[code];
    int max = pad->abs_max[code];

    // Triggers report 0..max; scale to 0..255.
    #define TRIGGER_255(v) ((uint8_t)(max > min ? (((int64_t)((v) - min) * 255) / (max - min)) : 0))

    switch (code) {
    case ABS_X: st->left_x = normalize_axis(val, min, max); return;
    case ABS_Y: st->left_y = normalize_axis(val, min, max); return;
    default: break;
    }

    switch (pad->layout) {
    case LAYOUT_STANDARD:
        // hid-sony / hid-playstation / xpad
        switch (code) {
        case ABS_RX: st->right_x  = normalize_axis(val, min, max); return;
        case ABS_RY: st->right_y  = normalize_axis(val, min, max); return;
        case ABS_Z:  st->l2_state = TRIGGER_255(val); return;
        case ABS_RZ: st->r2_state = TRIGGER_255(val); return;
        default: break;
        }
        break;

    case LAYOUT_SONY_GENERIC:
        // Generic HID: right stick on Z/RZ, triggers on RX/RY
        switch (code) {
        case ABS_Z:  st->right_x  = normalize_axis(val, min, max); return;
        case ABS_RZ: st->right_y  = normalize_axis(val, min, max); return;
        case ABS_RX: st->l2_state = TRIGGER_255(val); return;
        case ABS_RY: st->r2_state = TRIGGER_255(val); return;
        default: break;
        }
        break;

    case LAYOUT_XBOX_WEBOS:
        // Xbox Wireless on webOS's HID driver, confirmed by the original
        // author's diagnostic logging: right stick on Z/RZ (0-65535),
        // ABS_GAS (9) = R2 and ABS_BRAKE (10) = L2 (0-1023).
        switch (code) {
        case ABS_Z:  st->right_x  = normalize_axis(val, min, max); return;
        case ABS_RZ: st->right_y  = normalize_axis(val, min, max); return;
        case 9:      st->r2_state = TRIGGER_255(val); return;   // ABS_GAS
        case 10:     st->l2_state = TRIGGER_255(val); return;   // ABS_BRAKE
        default: break;
        }
        break;
    }
    #undef TRIGGER_255

    switch (code) {
    case ABS_HAT0X:
        st->buttons &= ~(CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT |
                         CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT);
        if (val < 0) st->buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;
        if (val > 0) st->buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT;
        break;
    case ABS_HAT0Y:
        st->buttons &= ~(CHIAKI_CONTROLLER_BUTTON_DPAD_UP |
                         CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN);
        if (val < 0) st->buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_UP;
        if (val > 0) st->buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;
        break;
    default: break;
    }
}

static void scan_gamepads(InputContext *ctx);
static bool first_sighting(InputContext *ctx, const char *path, const char *name);

// Push a key press into SDL's queue so menus can be driven by the gamepad.
// SDL_PushEvent is safe to call from this thread.
static void push_menu_key(SDL_Keycode sym)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_KEYDOWN;
    ev.key.state = SDL_PRESSED;
    ev.key.keysym.sym = sym;
    SDL_PushEvent(&ev);
    ev.type = SDL_KEYUP;
    ev.key.state = SDL_RELEASED;
    SDL_PushEvent(&ev);
}

// Deliver a controller state.  During a stream it goes to the PS5.  Either way
// new button presses are counted, and when no stream is running the D-pad,
// Cross and Circle become arrow keys, Enter and Escape for the menus.  (The
// app holds the controller exclusively, so webOS can't do this for us.)
static void deliver_state(InputContext *ctx, ChiakiControllerState *snap)
{
    ChiakiSession *session = ctx->session;
    if (session)
        chiaki_session_set_controller_state(session, snap);

    if (session &&
        (snap->buttons & MENU_COMBO) == MENU_COMBO &&
        (ctx->prev_buttons & MENU_COMBO) != MENU_COMBO)
        ctx->menu_request = true;

    uint32_t pressed = snap->buttons & ~ctx->prev_buttons;
    ctx->prev_buttons = snap->buttons;
    if (!pressed)
        return;
    ctx->press_count++;

    if (session || ctx->ds.test_screen)   // the test screen is driven by the remote
        return;
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_UP)    push_menu_key(SDLK_UP);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN)  push_menu_key(SDLK_DOWN);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT)  push_menu_key(SDLK_LEFT);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT) push_menu_key(SDLK_RIGHT);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_CROSS)      push_menu_key(SDLK_RETURN);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_MOON)       push_menu_key(SDLK_ESCAPE);
}

// ── DualSense over raw HID ─────────────────────────────────────────────────────
//
// Two threads touch the controller's hidraw node:
//   - the reader thread reads input reports from `fd` (never writes), and
//   - a writer thread sends effects reports through `wfd`, a dup of it.
// Writes go to Bluetooth and can be slow; keeping them off the reader thread
// means a slow or stuck write can never freeze controller input.
//
// Safety net: the first effects report switches the controller to full
// (0x31) input reports.  If none reach us within DS_ENHANCED_TIMEOUT_MS, the
// TV isn't passing them through, so effects are switched off for the rest of
// this run (the controller works again after turning it off and on).

static void ds_signal(InputContext *ctx)
{
    pthread_cond_signal(&ctx->ds.cond);
}

static uint8_t ds_intensity_byte(const DsState *ds)
{
    uint8_t trig = ds->trigger_intensity < 0 ? 0xF0 : (uint8_t)ds->trigger_intensity;
    uint8_t rum  = ds->rumble_intensity  < 0 ? 0x0F : (uint8_t)ds->rumble_intensity;
    return trig | rum;
}

static void ds_drop_pending(DsState *ds)
{
    ds->trig_dirty = ds->rumble_dirty = ds->led_dirty = false;
    ds->haptic_sum = 0;
    ds->haptic_frames = 0;
    ds->haptic_on = false;
}

// Turn pending requests into one output report.  Called with ds->mutex held.
// Returns false if there is nothing to send.
static bool ds_take_report(DsState *ds, uint8_t report[DS_BT_REPORT_SIZE])
{
    // Haptics audio → rumble, at most every HAPTIC_INTERVAL_MS.  Silence
    // after rumbling sends one "motors off" and then nothing more.
    if ((ds->haptic_frames > 0 || ds->haptic_on) &&
        ms_elapsed(&ds->haptic_tick) >= HAPTIC_INTERVAL_MS) {
        get_monotonic(&ds->haptic_tick);
        unsigned div = ds->haptic_frames > HAPTIC_FRAMES_PER_RUMBLE
                     ? ds->haptic_frames : HAPTIC_FRAMES_PER_RUMBLE;
        uint32_t strength = ds->haptic_sum / div;
        if (strength > 0xFFFF) strength = 0xFFFF;
        uint8_t level = (uint8_t)(strength >> 8);
        int diff = (int)level - (int)ds->sent_left;
        if (diff < 0) diff = -diff;
        // Send only real changes: stopping, or a step of RUMBLE_MIN_CHANGE.
        if ((strength > 0 || ds->haptic_on) &&
            ((level == 0) != (ds->sent_left == 0) || diff >= RUMBLE_MIN_CHANGE)) {
            ds->rumble_left = ds->rumble_right = level;
            ds->rumble_dirty = true;
        }
        ds->haptic_on = strength > 0;
        ds->haptic_sum = 0;
        ds->haptic_frames = 0;
    }

    uint8_t fx[DS_COMMON_SIZE];
    memset(fx, 0, sizeof(fx));
    bool send = false;

    if (ds->rumble_dirty) {
        // "Compatible vibration v2" on newer firmware, the original flag on
        // older (as the Linux driver chooses; see ds_activate()).
        fx[DS_FX_FLAG0] |= 0x02;
        if (ds->vibration_v2)
            fx[DS_FX_FLAG2] |= 0x04;
        else
            fx[DS_FX_FLAG0] |= 0x01;   // firmware older than update 2.21
        fx[DS_FX_MOTOR_LEFT]  = ds->rumble_left;
        fx[DS_FX_MOTOR_RIGHT] = ds->rumble_right;
        ds->sent_left  = ds->rumble_left;
        ds->sent_right = ds->rumble_right;
        ds->rumble_dirty = false;
        send = true;
    }
    if (ds->trig_dirty) {
        fx[DS_FX_FLAG0] |= 0x04 | 0x08;
        memcpy(&fx[DS_FX_RIGHT_TRIGGER], ds->trig_right, 11);
        memcpy(&fx[DS_FX_LEFT_TRIGGER],  ds->trig_left,  11);
        ds->trig_dirty = false;
        send = true;
    }
    if (ds->led_dirty) {
        if (!ds->led_setup) {
            // Release the lightbar from the Bluetooth pairing animation so
            // the colour takes (the Linux driver does this at start-up).
            fx[DS_FX_FLAG2] |= 0x02;
            fx[41] = 0x02;
            ds->led_setup = true;
        }
        fx[DS_FX_FLAG1] |= 0x04;
        fx[DS_FX_LED_RED]   = ds->led[0];
        fx[DS_FX_LED_GREEN] = ds->led[1];
        fx[DS_FX_LED_BLUE]  = ds->led[2];
        ds->led_dirty = false;
        send = true;
    }
    if (!send)
        return false;

    fx[DS_FX_FLAG1] |= 0x40;
    fx[DS_FX_INTENSITY] = ds_intensity_byte(ds);
    ds_build_bt_output(report, ds->seq++, fx);
    return true;
}

// ── Rumble test ───────────────────────────────────────────────────────────────
// Each test sends one kind of report at a fixed rate for a while, so a log
// shows which ones make the controller go silent: the rate, the rumble
// itself, or the exact report layout.
enum { DS_K_LED, DS_K_ONCE, DS_K_VARY, DS_K_SAME, DS_K_LINUX, DS_K_V1 };
typedef struct { const char *name; int period_ms; int kind; int run_ms; } DsTestDef;
static const DsTestDef DS_TESTS[] = {
    { "Light bar only, 4 per second",          250, DS_K_LED,   30000 },
    { "One short rumble",                      300, DS_K_ONCE,   5000 },
    { "Rumble, 1 change per second",          1000, DS_K_VARY,  30000 },
    { "Rumble, 4 changes per second",          250, DS_K_VARY,  30000 },
    { "Rumble, 16 changes per second",          60, DS_K_VARY,  30000 },
    { "Rumble, same strength, 4 per second",   250, DS_K_SAME,  30000 },
    { "Rumble, Linux driver layout, 4/sec",    250, DS_K_LINUX, 30000 },
    { "Rumble, old firmware layout, 4/sec",    250, DS_K_V1,    30000 },
    { "Rumble stress, 60 per second",           16, DS_K_VARY,  30000 },
};
#define DS_TEST_COUNT ((int)(sizeof(DS_TESTS) / sizeof(DS_TESTS[0])))

// The test's report number `step`, or the "stop" report when `off`.  Returns
// false when there is nothing (more) to send.  Called with ds->mutex held.
static bool ds_test_report(DsState *ds, int step, bool off, uint8_t report[DS_BT_REPORT_SIZE])
{
    const DsTestDef *t = &DS_TESTS[ds->test];
    uint8_t fx[DS_COMMON_SIZE];
    memset(fx, 0, sizeof(fx));

    if (t->kind == DS_K_LED) {
        static const uint8_t RGB[3][3] = { {255, 0, 0}, {0, 255, 0}, {0, 0, 255} };
        if (off) return false;
        if (!ds->led_setup) {
            fx[DS_FX_FLAG2] |= 0x02;
            fx[41] = 0x02;
            ds->led_setup = true;
        }
        fx[DS_FX_FLAG1] |= 0x04;
        fx[DS_FX_LED_RED]   = RGB[step % 3][0];
        fx[DS_FX_LED_GREEN] = RGB[step % 3][1];
        fx[DS_FX_LED_BLUE]  = RGB[step % 3][2];
    } else {
        uint8_t level;
        if (off)                         level = 0;
        else if (t->kind == DS_K_ONCE) { if (step >= 2) return false;
                                         level = step == 0 ? 0xC0 : 0; }
        else if (t->kind == DS_K_SAME)   level = 0x80;
        else                             level = (step & 1) ? 0x60 : 0xC0;

        if (t->kind == DS_K_V1) {
            fx[DS_FX_FLAG0] |= 0x01 | 0x02;      // original "compatible vibration"
        } else {
            fx[DS_FX_FLAG0] |= 0x02;
            fx[DS_FX_FLAG2] |= 0x04;             // "compatible vibration v2"
        }
        fx[DS_FX_MOTOR_LEFT] = fx[DS_FX_MOTOR_RIGHT] = level;
        // What the app normally sends on top of the Linux driver's report:
        // the motor power ("intensity") byte and its valid flag.
        if (t->kind != DS_K_LINUX) {
            fx[DS_FX_FLAG1] |= 0x40;
            fx[DS_FX_INTENSITY] = 0x00;
        }
    }
    ds_build_bt_output(report, ds->seq++, fx);
    return true;
}

static long ms_between(const struct timespec *a, const struct timespec *b)
{
    return (b->tv_sec - a->tv_sec) * 1000L + (b->tv_nsec - a->tv_nsec) / 1000000L;
}

// After the controller went silent: does it still answer over Bluetooth?
// (A feature request is a round trip, unlike input reports.)  Writer thread.
static void ds_test_probe(DsState *ds, int fd)
{
    uint8_t buf[64];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x05;
    struct timespec t0;
    get_monotonic(&t0);
    int r = ioctl(fd, HIDIOCGFEATURE(41), buf);
    int err = errno;
    long took = ms_elapsed(&t0);
    char msg[96];
    if (r > 0)
        snprintf(msg, sizeof(msg), "Still answers requests (%d bytes in %ld ms)", r, took);
    else
        snprintf(msg, sizeof(msg), "No answer to a request (%s, %ld ms)",
                 r < 0 ? strerror(err) : "empty", took);
    app_log_always("[RTEST] After going silent: %s\n", msg);
    pthread_mutex_lock(&ds->mutex);
    snprintf(ds->test_probe_msg, sizeof(ds->test_probe_msg), "%s", msg);
    pthread_mutex_unlock(&ds->mutex);
}

static void ds_write_report(DsState *ds, int wfd, const uint8_t *report)
{
    struct timespec t0;
    get_monotonic(&t0);
    ssize_t n = write(wfd, report, DS_BT_REPORT_SIZE);
    int err = errno;
    long took = ms_elapsed(&t0);

    pthread_mutex_lock(&ds->mutex);
    {
        unsigned k = ds->recent_n++ % 8;
        const uint8_t *fx = report + 3;
        ds->recent[k].t     = t0;
        ds->recent[k].f0    = fx[DS_FX_FLAG0];
        ds->recent[k].f1    = fx[DS_FX_FLAG1];
        ds->recent[k].f2    = fx[DS_FX_FLAG2];
        ds->recent[k].left  = fx[DS_FX_MOTOR_LEFT];
        ds->recent[k].right = fx[DS_FX_MOTOR_RIGHT];
    }
    if (took > ds->slowest_write_ms)
        ds->slowest_write_ms = took;
    if (took >= 50)
        app_log_always("[DS] Effects write took %ld ms\n", took);
    if (n != DS_BT_REPORT_SIZE) {
        if (ds->write_errors++ < 5)
            app_log_always("[DS] Effects write to %s failed: %s\n", ds->path,
                           n < 0 ? strerror(err) : "short write");
    } else {
        ds->writes++;
        if (!ds->written) {
            ds->written = true;
            get_monotonic(&ds->first_write);
            ds->last_stats = ds->first_write;
            app_log_always("[DS] First effects report sent to %s (%ld ms) - "
                           "waiting for full input reports\n", ds->path, took);
        }
    }
    pthread_mutex_unlock(&ds->mutex);
}

static uint32_t le32_at(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// What the Linux DualSense driver does when a controller connects, before it
// sends any effects: read the firmware info (feature report 0x20) and the
// motion calibration (0x05).  On Bluetooth, reading these is what switches
// the controller to full reports; until then it ignores effects reports.
// Feature reads go over Bluetooth and can take a while, so this runs on the
// writer thread, before its first report.
static void ds_activate(DsState *ds, int fd)
{
    uint8_t buf[64];
    struct timespec t0;

    memset(buf, 0, sizeof(buf));
    buf[0] = 0x20;
    get_monotonic(&t0);
    int r = ioctl(fd, HIDIOCGFEATURE(64), buf);
    long took = ms_elapsed(&t0);
    bool v2 = true;
    if (r >= 48) {
        uint32_t hw = le32_at(&buf[24]);
        uint32_t fw = le32_at(&buf[28]);
        uint16_t update = (uint16_t)(buf[44] | (buf[45] << 8));
        v2 = update >= 0x0215;   // update version 2.21
        app_log_always("[DS] Firmware info: hw=%08x fw=%08x update=%u.%02u (%d bytes, %ld ms) - rumble %s\n",
                       hw, fw, update >> 8, update & 0xFF, r, took,
                       v2 ? "v2" : "v1");
    } else {
        app_log_always("[DS] Firmware info read failed (%d: %s, %ld ms) - assuming new firmware\n",
                       r, r < 0 ? strerror(errno) : "short", took);
    }

    memset(buf, 0, sizeof(buf));
    buf[0] = 0x05;
    get_monotonic(&t0);
    r = ioctl(fd, HIDIOCGFEATURE(41), buf);
    took = ms_elapsed(&t0);
    if (r > 0)
        app_log_always("[DS] Calibration read OK (%d bytes, %ld ms)\n", r, took);
    else
        app_log_always("[DS] Calibration read failed (%d: %s, %ld ms)\n",
                       r, r < 0 ? strerror(errno) : "empty", took);

    pthread_mutex_lock(&ds->mutex);
    ds->vibration_v2 = v2;
    pthread_mutex_unlock(&ds->mutex);
}

static void *ds_writer(void *arg)
{
    InputContext *ctx = (InputContext *)arg;
    DsState *ds = &ctx->ds;

    pthread_mutex_lock(&ds->mutex);
    while (ds->writer_running) {
        if (ds->fd < 0 && ds->wfd >= 0) {   // reader closed the device
            int old = ds->wfd;
            ds->wfd = -1;
            pthread_mutex_unlock(&ds->mutex);
            close(old);
            pthread_mutex_lock(&ds->mutex);
            continue;
        }
        // Rumble test: its own reports, whatever the setting says.
        if (ds->test >= 0 && ds->wfd >= 0 &&
            (ds->test_result == DS_TEST_RUNNING || ds->test_off || ds->test_probe)) {
            int wfd = ds->wfd;
            uint8_t report[DS_BT_REPORT_SIZE];
            if (ds->test_probe) {
                ds->test_probe = false;
                pthread_mutex_unlock(&ds->mutex);
                ds_test_probe(ds, wfd);
                pthread_mutex_lock(&ds->mutex);
                continue;
            }
            if (ds->test_result != DS_TEST_RUNNING) {   // ended: stop the motors
                ds->test_off = false;
                if (ds_test_report(ds, 0, true, report)) {
                    pthread_mutex_unlock(&ds->mutex);
                    ds_write_report(ds, wfd, report);
                    pthread_mutex_lock(&ds->mutex);
                }
                continue;
            }
            if (!ds->activated) {
                ds->activated = true;
                pthread_mutex_unlock(&ds->mutex);
                ds_activate(ds, wfd);
                pthread_mutex_lock(&ds->mutex);
                continue;
            }
            struct timespec now;
            get_monotonic(&now);
            long wait = ms_between(&now, &ds->test_next);
            if (wait <= 0) {
                if (ds_test_report(ds, ds->test_step, false, report)) {
                    ds->test_step++;
                    ds->test_writes++;
                    long period = DS_TESTS[ds->test].period_ms;
                    long ns = ds->test_next.tv_nsec + period * 1000000L;
                    ds->test_next.tv_sec += ns / 1000000000L;
                    ds->test_next.tv_nsec = ns % 1000000000L;
                    if (ms_between(&now, &ds->test_next) <= 0) {   // fell behind
                        ds->test_next = now;
                    }
                    pthread_mutex_unlock(&ds->mutex);
                    ds_write_report(ds, wfd, report);
                    pthread_mutex_lock(&ds->mutex);
                    continue;
                }
                wait = 100;   // nothing more to send; the watchdog ends the test
            }
            if (wait > 100) wait = 100;
            struct timespec until;
            clock_gettime(CLOCK_MONOTONIC, &until);
            until.tv_nsec += wait * 1000000L;
            if (until.tv_nsec >= 1000000000L) {
                until.tv_sec++;
                until.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&ds->cond, &ds->mutex, &until);
            continue;
        }

        if (ds->disabled || !ds->allowed)
            ds_drop_pending(ds);

        // Before the first effects report, prepare the controller like the
        // Linux driver does.
        bool pending = ds->trig_dirty || ds->rumble_dirty || ds->led_dirty ||
                       ds->haptic_frames > 0;
        bool may_write = ds->wfd >= 0 && ds->allowed && !ds->disabled;
        if (may_write && !ds->activated && pending) {
            ds->activated = true;
            int wfd = ds->wfd;
            pthread_mutex_unlock(&ds->mutex);
            ds_activate(ds, wfd);
            pthread_mutex_lock(&ds->mutex);
            continue;
        }

        uint8_t report[DS_BT_REPORT_SIZE];
        if (may_write && ds_take_report(ds, report)) {
            int wfd = ds->wfd;
            pthread_mutex_unlock(&ds->mutex);
            ds_write_report(ds, wfd, report);
            pthread_mutex_lock(&ds->mutex);
            continue;
        }

        if (ds->haptic_frames > 0 || ds->haptic_on) {
            // Haptics running: come back for the next rumble tick.
            struct timespec until;
            clock_gettime(CLOCK_MONOTONIC, &until);
            until.tv_nsec += HAPTIC_INTERVAL_MS * 1000000L;
            if (until.tv_nsec >= 1000000000L) {
                until.tv_sec++;
                until.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&ds->cond, &ds->mutex, &until);
        } else {
            pthread_cond_wait(&ds->cond, &ds->mutex);
        }
    }
    pthread_mutex_unlock(&ds->mutex);
    return NULL;
}

static void ds_close(InputContext *ctx, const char *why)
{
    DsState *ds = &ctx->ds;
    if (ds->fd < 0) return;
    app_log_always("[DS] Closing %s (%s)\n", ds->path, why);
    // Never hold the mutex across a syscall: chiaki's network thread takes
    // it for every haptics frame.
    pthread_mutex_lock(&ds->mutex);
    int fd = ds->fd;
    ds->fd = -1;          // the writer closes its copy
    ds->enhanced = false;
    ds_drop_pending(ds);
    if (ds->test >= 0 && ds->test_result == DS_TEST_RUNNING) {
        ds->test_result = DS_TEST_SILENT;
        get_monotonic(&ds->test_end);
        ds->test_fail_ms = ms_between(&ds->test_start, &ds->test_end);
        snprintf(ds->test_probe_msg, sizeof(ds->test_probe_msg),
                 "Controller disconnected (%s)", why);
    }
    pthread_mutex_unlock(&ds->mutex);
    close(fd);
    ds_signal(ctx);
}

// Log each kind of raw report once (id and size), for diagnosis.
static void ds_note_report_kind(DsState *ds, const uint8_t *buf, ssize_t n)
{
    unsigned kind = ((unsigned)buf[0] << 16) | (unsigned)(n & 0xFFFF);
    for (int i = 0; i < ds->num_kinds; i++)
        if (ds->kinds[i] == kind) return;
    if (ds->num_kinds >= (int)(sizeof(ds->kinds) / sizeof(ds->kinds[0]))) return;
    ds->kinds[ds->num_kinds++] = kind;
    char hex[3 * 12 + 1] = {0};
    for (int i = 0; i < 12 && i < n; i++)
        snprintf(hex + 3 * i, 4, "%02x ", buf[i]);
    app_log_always("[DS] Raw report id 0x%02x, %zd bytes: %s...\n", buf[0], n, hex);
}

// Read every queued raw report.  Simple-mode reports (0x01) are only counted —
// evdev already covers them.  Full reports (0x31) mean the controller is in
// enhanced mode and evdev has gone quiet, so input comes from here.
static void ds_read_input(InputContext *ctx)
{
    DsState *ds = &ctx->ds;
    uint8_t buf[128];
    for (;;) {
        ssize_t n = read(ds->fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno != EAGAIN && errno != EINTR)
                ds_close(ctx, strerror(errno));
            return;
        }
        if (n == 0)
            return;
        ds_note_report_kind(ds, buf, n);
        if (buf[0] != DS_BT_REPORT_ID) {
            ds->hid_simple++;
            continue;
        }

        pthread_mutex_lock(&ctx->state_mutex);
        ChiakiControllerState st = ctx->state;
        bool ok = ds_parse_bt_input(buf, (size_t)n, &st);
        if (ok)
            ctx->state = st;
        pthread_mutex_unlock(&ctx->state_mutex);

        if (!ok) {
            if (ds->bad_reports++ < 5)
                app_log_always("[DS] Ignored a bad input report (%zd bytes)\n", n);
            continue;
        }
        ds->hid_full++;
        if (ds->stalled) {
            ds->stalled = false;
            app_log_always("[DS] Full input reports came back %ld ms after they stopped\n",
                           ms_elapsed(&ds->stalled_at));
        }
        get_monotonic(&ds->last_full);
        if (!ds->enhanced) {
            ds->enhanced = true;
            get_monotonic(&ds->enhanced_since);
            ds->last_state_log.tv_sec = 0;
            app_log_always("[DS] Controller sends full reports now - reading input from %s\n",
                           ds->path);
        }
        // What the controller says, once a second for the first two minutes:
        // shows whether input really changes when sticks and buttons move.
        if (ms_elapsed(&ds->enhanced_since) < 120000 &&
            ms_elapsed(&ds->last_state_log) >= 1000) {
            get_monotonic(&ds->last_state_log);
            app_log_always("[DS] Input: report#%u seq=%u lx=%d ly=%d rx=%d ry=%d l2=%u r2=%u buttons=%08x\n",
                           ds->hid_full, (unsigned)buf[8], st.left_x, st.left_y,
                           st.right_x, st.right_y, (unsigned)st.l2_state,
                           (unsigned)st.r2_state, (unsigned)st.buttons);
        }
        deliver_state(ctx, &st);
    }
}

// Reader thread, every loop: the safety cut-off, the rumble test's clock and
// periodic statistics.
static void ds_watchdog(InputContext *ctx)
{
    DsState *ds = &ctx->ds;
    // Decide under the mutex, log after releasing it.
    bool cut = false, stalled = false, stats = false, passed = false;
    long since = 0, silent = 0;
    unsigned writes = 0;
    int testing = -1;
    DsState snap;
    pthread_mutex_lock(&ds->mutex);
    bool running = ds->test >= 0 && ds->test_result == DS_TEST_RUNNING;
    if (running) testing = ds->test;
    if (running && ms_elapsed(&ds->test_start) >= DS_TESTS[ds->test].run_ms) {
        ds->test_result = DS_TEST_PASSED;
        get_monotonic(&ds->test_end);
        ds->test_off = true;
        passed = true;
        writes = ds->test_writes;
        running = false;
    }
    if (ds->fd >= 0 && ds->written) {
        since = ms_elapsed(&ds->first_write);
        if (!ds->enhanced && !ds->disabled && since >= DS_ENHANCED_TIMEOUT_MS) {
            ds->disabled = true;
            ds_drop_pending(ds);
            cut = true;
            if (running) {
                ds->test_result = DS_TEST_NO_FULL;
                get_monotonic(&ds->test_end);
                ds->test_fail_ms = ms_between(&ds->test_start, &ds->test_end);
            } else {
                ds->notice = true;
            }
        }
        // Full reports were flowing and stopped: on this TV that happens
        // after a burst of rumble reports, and the controller only recovers
        // when it is turned off and on.  Stop writing so it isn't made worse.
        if (ds->enhanced && !ds->disabled &&
            (silent = ms_elapsed(&ds->last_full)) >= DS_STALL_MS) {
            ds->disabled = true;
            ds_drop_pending(ds);
            ds->enhanced = false;   // accept evdev again, in case it comes back
            ds->stalled = true;
            ds->stalled_at = ds->last_full;
            stalled = true;
            writes = ds->writes;
            snap = *ds;             // for the list of recent writes
            if (running) {
                ds->test_result = DS_TEST_SILENT;
                get_monotonic(&ds->test_end);
                // When it went quiet, not when we noticed.
                ds->test_fail_ms = ms_between(&ds->test_start, &ds->last_full);
                ds->test_probe = true;
                ds->test_off = true;
                writes = ds->test_writes;
            } else {
                ds->notice = true;
            }
        }
        long every = since < 30000 ? 3000 : 15000;
        if (ms_elapsed(&ds->last_stats) >= every) {
            get_monotonic(&ds->last_stats);
            stats = true;
            if (!stalled) snap = *ds;
        }
    }
    pthread_mutex_unlock(&ds->mutex);
    if (passed || stalled || cut)
        ds_signal(ctx);

    if (passed)
        app_log_always("[RTEST] PASSED \"%s\": controller kept sending input through "
                       "%u reports\n", DS_TESTS[testing].name, writes);
    if (cut)
        app_log_always("[DS] No full input reports %ld ms after the first effects "
                       "report - rumble and triggers OFF for this run. If the "
                       "controller stopped responding, turn it off and on.%s\n", since,
                       testing >= 0 ? " [RTEST] test ended" : "");
    if (stalled) {
        if (testing >= 0)
            app_log_always("[RTEST] FAILED \"%s\": controller went silent after %u test "
                           "reports\n", DS_TESTS[testing].name, writes);
        app_log_always("[DS] Controller stopped sending input %ld ms ago, after %u effects "
                       "reports - effects OFF for this run\n", silent, writes);
        // The last reports before the silence, oldest first, with their time
        // relative to the last input report (negative = before it).
        char list[512];
        size_t used = 0;
        list[0] = '\0';
        unsigned n = snap.recent_n < 8 ? snap.recent_n : 8;
        for (unsigned i = 0; i < n && used < sizeof(list) - 1; i++) {
            unsigned k = (snap.recent_n - n + i) % 8;
            used += (size_t)snprintf(list + used, sizeof(list) - used,
                                     "%s%+ldms L=%02x R=%02x f=%02x/%02x/%02x",
                                     i ? ", " : "",
                                     ms_between(&snap.last_full, &snap.recent[k].t),
                                     snap.recent[k].left, snap.recent[k].right,
                                     snap.recent[k].f0, snap.recent[k].f1, snap.recent[k].f2);
        }
        app_log_always("[DS] Last reports sent before the silence: %s\n", n ? list : "none");
    }
    if (stats)
        app_log_always("[DS] Stats after %ld ms: evdev events=%u, raw simple=%u, "
                       "raw full=%u, bad=%u, writes=%u, write errors=%u, slowest write=%ld ms, "
                       "haptics frames dropped=%u%s\n",
                       since, snap.evdev_events, snap.hid_simple, snap.hid_full,
                       snap.bad_reports, snap.writes, snap.write_errors,
                       snap.slowest_write_ms, snap.haptic_dropped,
                       snap.disabled ? ", effects OFF" : "");
}

// Log the report descriptor's size and whether it declares report 0x31 —
// without that the kernel drops the full input reports before hidraw.
static void ds_log_descriptor(int fd, const char *path)
{
    int size = 0;
    if (ioctl(fd, HIDIOCGRDESCSIZE, &size) < 0 || size <= 0) {
        app_log_always("[DS] %s: cannot read the HID descriptor size (%s)\n",
                       path, strerror(errno));
        return;
    }
    struct hidraw_report_descriptor *rd = calloc(1, sizeof(*rd));
    if (!rd) return;
    rd->size = (uint32_t)size;
    if (ioctl(fd, HIDIOCGRDESC, rd) < 0) {
        app_log_always("[DS] %s: cannot read the HID descriptor (%s)\n", path, strerror(errno));
        free(rd);
        return;
    }
    int ids = 0;
    bool has_31 = false;
    char list[160] = {0};
    size_t used = 0;
    for (int i = 0; i + 1 < size; i++) {
        if (rd->value[i] != 0x85) continue;      // Report ID item
        uint8_t id = rd->value[i + 1];
        if (id == DS_BT_REPORT_ID) has_31 = true;
        ids++;
        if (used + 6 < sizeof(list))
            used += (size_t)snprintf(list + used, sizeof(list) - used, "%02x ", id);
        i++;
    }
    app_log_always("[DS] %s: HID descriptor %d bytes, %d report ids (%s), report 0x31 %s\n",
                   path, size, ids, list, has_31 ? "declared" : "NOT declared");
    free(rd);
}

// Find a DualSense among the raw HID nodes, if none is open yet.  Every node
// is logged once, as before, so access problems show up in the log.
static void ds_open_hidraw(InputContext *ctx)
{
    if (ctx->ds.fd >= 0) return;

    DIR *dir = opendir("/dev");
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "hidraw", 6) != 0) continue;
        char path[32];
        snprintf(path, sizeof(path), "/dev/%s", ent->d_name);

        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (first_sighting(ctx, path, "(hidraw, unopenable)"))
                app_log_always("[HIDRAW] %s: cannot open read/write (%s)\n",
                               path, strerror(errno));
            continue;
        }
        struct hidraw_devinfo info;
        memset(&info, 0, sizeof(info));
        char name[128] = {0};
        ioctl(fd, HIDIOCGRAWINFO, &info);
        ioctl(fd, HIDIOCGRAWNAME(sizeof(name) - 1), name);
        uint16_t vendor  = (uint16_t)info.vendor;
        uint16_t product = (uint16_t)info.product;
        if (first_sighting(ctx, path, name))
            app_log_always("[HIDRAW] %s: read/write OK - \"%s\" bus=%u vendor=%04x product=%04x\n",
                           path, name, info.bustype, (unsigned)vendor, (unsigned)product);

        bool is_dualsense = vendor == DS_VENDOR_SONY &&
            (product == DS_PRODUCT_DUALSENSE || product == DS_PRODUCT_EDGE);
        // Effects reports are only built in the Bluetooth format (bus 5).
        if (!is_dualsense || info.bustype != 5) {
            close(fd);
            continue;
        }
        ds_log_descriptor(fd, path);

        int wfd = dup(fd);
        if (wfd < 0) {
            app_log_always("[DS] dup(%s) failed: %s\n", path, strerror(errno));
            close(fd);
            continue;
        }
        fcntl(wfd, F_SETFD, FD_CLOEXEC);

        DsState *ds = &ctx->ds;
        pthread_mutex_lock(&ds->mutex);
        if (ds->wfd >= 0)          // stale copy the writer hasn't closed yet
            close(ds->wfd);
        ds->fd  = fd;
        ds->wfd = wfd;
        snprintf(ds->path, sizeof(ds->path), "%s", path);
        // `disabled` deliberately survives a reconnect: the same TV would
        // drop the full reports again.
        ds->enhanced = ds->written = ds->led_setup = ds->activated = false;
        ds->vibration_v2 = true;
        ds->seq = 0;
        ds->bad_reports = ds->write_errors = ds->writes = 0;
        ds->hid_simple = ds->hid_full = ds->evdev_events = 0;
        ds->slowest_write_ms = 0;
        ds->num_kinds = 0;
        ds_drop_pending(ds);
        pthread_mutex_unlock(&ds->mutex);
        app_log_always("[DS] Using %s for rumble and adaptive triggers%s\n", path,
                       ds->disabled ? " (but effects are off for this run)" : "");
        break;
    }
    closedir(dir);
}

// ── Evdev reader thread ────────────────────────────────────────────────────────
static void *evdev_reader(void *arg)
{
    InputContext *ctx = (InputContext *)arg;

    while (ctx->running) {
        // Without inotify, fall back to polling for new controllers.  Scanning
        // opens every input device, so it's never done on a timer when
        // inotify works — a slow device would stall controller input.
        if (ctx->inotify_fd < 0 && ms_elapsed(&ctx->last_scan) >= RESCAN_MS)
            scan_gamepads(ctx);

        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = -1;
        if (ctx->inotify_fd >= 0) {
            FD_SET(ctx->inotify_fd, &rfds);
            maxfd = ctx->inotify_fd;
        }

        for (int i = 0; i < ctx->num_pads; i++) {
            if (ctx->pads[i].fd >= 0) {
                FD_SET(ctx->pads[i].fd, &rfds);
                if (ctx->pads[i].fd > maxfd)
                    maxfd = ctx->pads[i].fd;
            }
        }
        if (ctx->ds.fd >= 0) {
            FD_SET(ctx->ds.fd, &rfds);
            if (ctx->ds.fd > maxfd) maxfd = ctx->ds.fd;
        }

        if (maxfd < 0) { usleep(50000); continue; }   // no inotify and no pads

        struct timeval tv = { .tv_sec = 0, .tv_usec = 20000 }; // 20ms for chord responsiveness
        int sel = select(maxfd + 1, &rfds, NULL, NULL, &tv);

        // ── Check chord timeouts on every iteration (even if no events) ──────
        for (int i = 0; i < ctx->num_pads; i++) {
            ChordState *ch = &ctx->pads[i].chord;
            if (ch->pending_btn && ms_elapsed(&ch->pending_ts) >= CHORD_WINDOW_MS) {
                pthread_mutex_lock(&ctx->state_mutex);
                chord_flush_pending(&ctx->state, ch);
                ChiakiControllerState snap = ctx->state;
                pthread_mutex_unlock(&ctx->state_mutex);
                deliver_state(ctx, &snap);
            }
        }

        ds_watchdog(ctx);

        if (sel <= 0) continue;

        if (ctx->ds.fd >= 0 && FD_ISSET(ctx->ds.fd, &rfds))
            ds_read_input(ctx);

        if (ctx->inotify_fd >= 0 && FD_ISSET(ctx->inotify_fd, &rfds)) {
            char buf[4096];
            while (read(ctx->inotify_fd, buf, sizeof(buf)) > 0)
                ;   // contents don't matter; something in /dev/input changed
            usleep(100000);   // let udev finish setting the node up
            scan_gamepads(ctx);
        }

        for (int i = 0; i < ctx->num_pads; i++) {
            if (ctx->pads[i].fd < 0) continue;
            if (!FD_ISSET(ctx->pads[i].fd, &rfds)) continue;

            // Drain everything the controller has queued (previously only one
            // event was read per wakeup) and send the state after EVERY change.
            //
            // Sending once per hardware report instead looked tidier but made
            // sticks feel stuck: chiaki sends stick positions as unconfirmed
            // packets and only refreshes them every 200 ms, so if the single
            // "stick released" packet was lost on Wi-Fi, the PS5 kept the old
            // position.  One update per axis gives natural redundancy (the
            // same behaviour as chiaki-ng on desktop, where SDL reports each
            // axis separately).
            bool disconnected = false;
            struct input_event evs[64];
            for (;;) {
                ssize_t n = read(ctx->pads[i].fd, evs, sizeof(evs));
                if (n < 0) {
                    if (errno != EAGAIN && errno != EINTR)
                        disconnected = true;
                    break;
                }
                if (n == 0)
                    break;
                int count = (int)(n / (ssize_t)sizeof(struct input_event));
                // A DualSense in enhanced mode is read through hidraw; drop
                // anything its evdev node still produces.
                if (ctx->pads[i].vendor == SONY_VENDOR_ID) {
                    ctx->ds.evdev_events += (unsigned)count;
                    if (ctx->ds.enhanced)
                        count = 0;
                }
                for (int e = 0; e < count; e++) {
                    struct input_event *ev = &evs[e];

                    bool changed = false;
                    pthread_mutex_lock(&ctx->state_mutex);
                    if (ev->type == EV_KEY)
                        changed = apply_key_event(&ctx->state, &ctx->pads[i], ev->code, ev->value);
                    else if (ev->type == EV_ABS) {
                        apply_abs_event(&ctx->state, &ctx->pads[i], ev->code, ev->value);
                        changed = true;
                    }
                    ChiakiControllerState snap = ctx->state;
                    pthread_mutex_unlock(&ctx->state_mutex);
                    if (changed)
                        deliver_state(ctx, &snap);

                    // Deferred tap release (Select/Start chord logic): the
                    // press must reach the PS5 before the release, so send
                    // both right away instead of waiting for the report end.
                    if (ctx->pads[i].chord.tap_pending) {
                        pthread_mutex_lock(&ctx->state_mutex);
                        ChiakiControllerState pressed_snap = ctx->state;
                        ctx->state.buttons &= ~ctx->pads[i].chord.tap_pending;
                        ctx->pads[i].chord.tap_pending = 0;
                        ChiakiControllerState released_snap = ctx->state;
                        pthread_mutex_unlock(&ctx->state_mutex);
                        deliver_state(ctx, &pressed_snap);
                        deliver_state(ctx, &released_snap);
                    }
                }
                if (n < (ssize_t)sizeof(evs))
                    break;   // queue drained
            }

            if (disconnected) {
                app_log_always("[INPUT] Gamepad \"%s\" disconnected\n", ctx->pads[i].name);
                close(ctx->pads[i].fd);
                ctx->pads[i].fd = -1;
                // Release everything so no button stays "held" on the PS5.
                pthread_mutex_lock(&ctx->state_mutex);
                chiaki_controller_state_set_idle(&ctx->state);
                ChiakiControllerState idle = ctx->state;
                pthread_mutex_unlock(&ctx->state_mutex);
                ctx->prev_buttons = 0;
                if (ctx->session)
                    chiaki_session_set_controller_state(ctx->session, &idle);
            }
        }
    }

    return NULL;
}

// ── Log each input device once ────────────────────────────────────────────────
// Returns true the first time a given path+name is seen.
static bool first_sighting(InputContext *ctx, const char *path, const char *name)
{
    char key[200];
    snprintf(key, sizeof(key), "%s|%s", path, name);
    for (int i = 0; i < ctx->num_seen; i++)
        if (strcmp(ctx->seen[i], key) == 0)
            return false;
    if (ctx->num_seen < MAX_SEEN)
        snprintf(ctx->seen[ctx->num_seen++], sizeof(ctx->seen[0]), "%s", key);
    return true;
}

// ── Decide whether an evdev node is a gamepad, and which layout it uses ───────
// Always logs its reasoning (once per device) so a missing controller can be
// diagnosed from /tmp/chiaki.log at the default log level.
static bool classify_gamepad(int fd, const char *name, bool log_it,
                             PadLayout *layout, uint16_t *btn_base, uint16_t *vendor)
{
    struct input_id id;
    memset(&id, 0, sizeof(id));
    ioctl(fd, EVIOCGID, &id);
    *vendor = id.vendor;

    uint8_t keybits[(KEY_MAX + 7) / 8];
    memset(keybits, 0, sizeof(keybits));
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);

    uint8_t absbits[(ABS_MAX + 7) / 8];
    memset(absbits, 0, sizeof(absbits));
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);

    bool has_south   = EVDEV_BITS_TEST(keybits, BTN_SOUTH);
    bool has_trigger = EVDEV_BITS_TEST(keybits, BTN_TRIGGER);
    bool has_sticks  = EVDEV_BITS_TEST(absbits, ABS_X) && EVDEV_BITS_TEST(absbits, ABS_Y);
    bool has_gas     = EVDEV_BITS_TEST(absbits, 9) || EVDEV_BITS_TEST(absbits, 10);
    // BTN_C (0x132) and BTN_Z (0x135) are never produced by the dedicated
    // PlayStation drivers; seeing them on a Sony device means the generic HID
    // driver is numbering Sony's buttons from BTN_GAMEPAD in report order.
    bool has_c_or_z  = EVDEV_BITS_TEST(keybits, 0x132) || EVDEV_BITS_TEST(keybits, 0x135);
    bool is_sony     = (id.vendor == SONY_VENDOR_ID);

    if (log_it)
        app_log_always("[INPUT] Device \"%s\" vendor=%04x product=%04x "
                       "south=%d trigger=%d c/z=%d sticks=%d gas/brake=%d\n",
                       name, id.vendor, id.product,
                       has_south, has_trigger, has_c_or_z, has_sticks, has_gas);

    // Skip the virtual LGE/LG mirrored devices that webOS hidd creates.
    // These are system-managed views of the physical controller; hidd still
    // intercepts B→Back / A→OK at the protocol level for these nodes.
    if (strncmp(name, "LGE", 3) == 0 || strncmp(name, "LG ", 3) == 0) {
        if (log_it) app_log_always("[INPUT]   -> skipped: LG virtual device\n");
        return false;
    }

    // Must have analog sticks — filters out TV remotes, keypads, audio
    // devices and a DualSense's separate touchpad / motion-sensor nodes.
    if (!has_sticks) {
        if (log_it) app_log_always("[INPUT]   -> skipped: no analog sticks\n");
        return false;
    }

    *btn_base = 0;
    if (is_sony && has_south && has_c_or_z) {
        *layout   = LAYOUT_SONY_GENERIC;     // generic HID, gamepad numbering
        *btn_base = BTN_SOUTH;               // 0x130 = BTN_GAMEPAD
    } else if (is_sony && !has_south && has_trigger) {
        *layout   = LAYOUT_SONY_GENERIC;     // generic HID, joystick numbering
        *btn_base = BTN_TRIGGER;             // 0x120
    } else if (has_south) {
        *layout = has_gas ? LAYOUT_XBOX_WEBOS : LAYOUT_STANDARD;
    } else {
        if (log_it) app_log_always("[INPUT]   -> skipped: unrecognised button layout\n");
        return false;
    }

    if (log_it) app_log_always("[INPUT]   -> gamepad, layout %s\n", layout_name(*layout));
    return true;
}

static bool path_is_open(InputContext *ctx, const char *path)
{
    for (int i = 0; i < ctx->num_pads; i++)
        if (ctx->pads[i].fd >= 0 && strcmp(ctx->pads[i].path, path) == 0)
            return true;
    return false;
}

static GamepadDev *free_slot(InputContext *ctx)
{
    for (int i = 0; i < ctx->num_pads; i++)
        if (ctx->pads[i].fd < 0)
            return &ctx->pads[i];
    if (ctx->num_pads < MAX_GAMEPADS)
        return &ctx->pads[ctx->num_pads++];
    return NULL;
}

// ── Find and exclusively grab gamepads not already open ───────────────────────
// Called at startup and then every RESCAN_MS from the reader thread, so a
// controller that connects (or wakes up and reconnects) after the app has
// started is still picked up.
static void scan_gamepads(InputContext *ctx)
{
    get_monotonic(&ctx->last_scan);

    DIR *dir = opendir("/dev/input");
    if (!dir) {
        static bool logged = false;
        if (!logged) {
            app_log_always("[INPUT] opendir(/dev/input) failed: %s\n", strerror(errno));
            logged = true;
        }
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;

        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        if (path_is_open(ctx, path)) continue;

        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (first_sighting(ctx, path, "(unopenable)"))
                app_log_always("[INPUT] Cannot open %s: %s\n", path, strerror(errno));
            continue;
        }

        char devname[128] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(devname) - 1), devname);

        PadLayout layout = LAYOUT_STANDARD;
        uint16_t  btn_base = 0, vendor = 0;
        bool log_it = first_sighting(ctx, path, devname);
        if (!classify_gamepad(fd, devname, log_it, &layout, &btn_base, &vendor)) { close(fd); continue; }

        GamepadDev *pad = free_slot(ctx);
        if (!pad) {
            app_log_always("[INPUT] Already using %d gamepads - ignoring \"%s\"\n",
                           MAX_GAMEPADS, devname);
            close(fd);
            break;
        }

        memset(pad, 0, sizeof(*pad));
        pad->layout   = layout;
        pad->vendor   = vendor;
        pad->btn_base = btn_base;
        snprintf(pad->name, sizeof(pad->name), "%s", devname);

        // Read axis ranges for proper normalization
        for (int axis = 0; axis < ABS_CNT; axis++) {
            struct input_absinfo info;
            if (ioctl(fd, EVIOCGABS(axis), &info) == 0) {
                pad->abs_min[axis] = info.minimum;
                pad->abs_max[axis] = info.maximum;
            }
        }

        // EVIOCGRAB: take exclusive ownership so webOS's hidd daemon and the
        // compositor no longer see this device — B→Back, A→OK and Guide→Home
        // system interceptions are suppressed.  Only our process receives
        // events, which are routed in evdev_reader().
        if (ioctl(fd, EVIOCGRAB, 1) < 0)
            app_log_always("[INPUT] EVIOCGRAB FAILED for \"%s\" %s: %s "
                           "(system may still react to some buttons)\n",
                           devname, path, strerror(errno));

        snprintf(pad->path, sizeof(pad->path), "%s", path);
        pad->fd = fd;
        app_log_always("[INPUT] Using gamepad \"%s\" @ %s (layout %s)\n",
                       devname, path, layout_name(layout));
    }
    closedir(dir);

    ds_open_hidraw(ctx);
}

// ── Public API ─────────────────────────────────────────────────────────────────

InputContext *input_init(void)
{
    InputContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    chiaki_controller_state_set_idle(&ctx->state);
    pthread_mutex_init(&ctx->state_mutex, NULL);
    ctx->running = true;
    ctx->session = NULL;
    for (int i = 0; i < MAX_GAMEPADS; i++)
        ctx->pads[i].fd = -1;

    ctx->ds.fd = ctx->ds.wfd = -1;
    ctx->ds.test = -1;
    pthread_mutex_init(&ctx->ds.mutex, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);   // matches ds_writer's deadlines
    pthread_cond_init(&ctx->ds.cond, &ca);
    pthread_condattr_destroy(&ca);
    get_monotonic(&ctx->ds.haptic_tick);
    ctx->ds.writer_running = true;
    if (pthread_create(&ctx->ds.writer, NULL, ds_writer, ctx) != 0) {
        ctx->ds.writer_running = false;
        app_log_always("[DS] Could not start the effects thread - effects off\n");
        ctx->ds.disabled = true;
    }

    ctx->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ctx->inotify_fd >= 0 &&
        inotify_add_watch(ctx->inotify_fd, "/dev/input", IN_CREATE | IN_ATTRIB) < 0) {
        close(ctx->inotify_fd);
        ctx->inotify_fd = -1;
    }
    app_log_always("[INPUT] New-controller detection: %s\n",
                   ctx->inotify_fd >= 0 ? "on connect (inotify)"
                                        : "polling every 5 s (inotify unavailable)");

    scan_gamepads(ctx);   // also opens a DualSense's raw HID node
    if (ctx->ds.fd < 0)
        app_log_always("[DS] No Bluetooth DualSense raw HID node - rumble and adaptive triggers off\n");
    bool any = false;
    for (int i = 0; i < ctx->num_pads; i++)
        if (ctx->pads[i].fd >= 0) any = true;
    if (!any)
        app_log_always("[INPUT] No gamepad found yet - will pick it up when it connects\n");

    pthread_create(&ctx->reader_thread, NULL, evdev_reader, ctx);
    return ctx;
}

void input_set_session(InputContext *ctx, ChiakiSession *session)
{
    if (ctx) ctx->session = session;
}

unsigned input_button_presses(InputContext *ctx)
{
    return ctx ? ctx->press_count : 0;
}

bool input_take_menu_request(InputContext *ctx)
{
    if (!ctx || !ctx->menu_request)
        return false;
    ctx->menu_request = false;
    return true;
}

void input_fini(InputContext *ctx)
{
    if (!ctx) return;
    ctx->running = false;
    pthread_join(ctx->reader_thread, NULL);

    // Stop the effects thread, then leave the triggers loose and the motors
    // off for whatever uses the controller next.
    DsState *ds = &ctx->ds;
    if (ds->writer_running) {
        pthread_mutex_lock(&ds->mutex);
        ds->writer_running = false;
        pthread_mutex_unlock(&ds->mutex);
        pthread_cond_signal(&ds->cond);
        pthread_join(ds->writer, NULL);
    }
    input_ds_reset(ctx);
    pthread_mutex_lock(&ds->mutex);
    uint8_t report[DS_BT_REPORT_SIZE];
    bool send = ds->wfd >= 0 && !ds->disabled && ds->allowed && ds_take_report(ds, report);
    int wfd = ds->wfd;
    pthread_mutex_unlock(&ds->mutex);
    if (send)
        ds_write_report(ds, wfd, report);
    ds_close(ctx, "app exit");
    if (ds->wfd >= 0) close(ds->wfd);
    pthread_cond_destroy(&ds->cond);
    pthread_mutex_destroy(&ds->mutex);
    for (int i = 0; i < ctx->num_pads; i++) {
        if (ctx->pads[i].fd >= 0) {
            ioctl(ctx->pads[i].fd, EVIOCGRAB, 0);
            close(ctx->pads[i].fd);
        }
    }
    if (ctx->inotify_fd >= 0)
        close(ctx->inotify_fd);
    pthread_mutex_destroy(&ctx->state_mutex);
    free(ctx);
}

// ── DualSense effects requested by the PS5 ─────────────────────────────────────
// Called from chiaki's threads.  They only record the request; the reader
// thread writes the report, so nothing here blocks on Bluetooth.

bool input_dualsense_connected(InputContext *ctx)
{
    // Not once effects have been switched off: the PS5 then treats the pad
    // as a DualShock 4 and sends nothing that would need them.
    return ctx && ctx->ds.fd >= 0 && !ctx->ds.disabled && ctx->ds.allowed;
}

void input_ds_trigger_effects(InputContext *ctx,
                              uint8_t type_left,  const uint8_t left[10],
                              uint8_t type_right, const uint8_t right[10])
{
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    if (ds->trigger_intensity >= 0) {
        ds->trig_left[0] = type_left;
        memcpy(&ds->trig_left[1], left, 10);
        ds->trig_right[0] = type_right;
        memcpy(&ds->trig_right[1], right, 10);
        ds->trig_dirty = true;
    }
    pthread_mutex_unlock(&ds->mutex);
    ds_signal(ctx);
}

void input_ds_rumble(InputContext *ctx, uint8_t left, uint8_t right)
{
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    if (ds->rumble_intensity >= 0) {
        ds->rumble_left  = left;
        ds->rumble_right = right;
        ds->rumble_dirty = true;
    }
    pthread_mutex_unlock(&ds->mutex);
    ds_signal(ctx);
}

void input_ds_haptics_frame(InputContext *ctx, const uint8_t *buf, size_t size)
{
    if (!ctx) return;
    uint16_t strength = ds_haptics_strength(buf, size);
    DsState *ds = &ctx->ds;
    // Runs on chiaki's network thread, which also carries video: never wait
    // for the lock.  A dropped frame only means a 10 ms-coarser rumble.
    if (pthread_mutex_trylock(&ds->mutex) != 0) {
        ds->haptic_dropped++;   // racy counter, diagnostics only
        return;
    }
    bool start = false;
    if (ds->rumble_intensity >= 0 && !ds->disabled) {
        start = ds->haptic_frames == 0 && !ds->haptic_on;
        ds->haptic_sum += strength;
        ds->haptic_frames++;
    }
    pthread_mutex_unlock(&ds->mutex);
    // The writer sends haptics rumble on its own 30 ms tick; it only needs a
    // nudge when haptics start (it sleeps without a timeout otherwise).
    if (start)
        ds_signal(ctx);
}

void input_ds_led(InputContext *ctx, const uint8_t rgb[3])
{
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    memcpy(ds->led, rgb, 3);
    ds->led_dirty = true;
    pthread_mutex_unlock(&ds->mutex);
    ds_signal(ctx);
}

void input_ds_haptic_intensity(InputContext *ctx, ChiakiDualSenseEffectIntensity v)
{
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    switch (v) {
    case Off:    ds->rumble_intensity = -1;   break;
    case Strong: ds->rumble_intensity = 0x00; break;
    case Medium: ds->rumble_intensity = 0x02; break;
    case Weak:   ds->rumble_intensity = 0x03; break;
    default: break;
    }
    if (ds->rumble_intensity < 0) {   // switched off: stop the motors
        ds->rumble_left = ds->rumble_right = 0;
        ds->sent_left = ds->sent_right = 0;
        ds->rumble_dirty = true;
        ds->haptic_sum = 0;
        ds->haptic_frames = 0;
        ds->haptic_on = false;
    }
    pthread_mutex_unlock(&ds->mutex);
    app_log_always("[DS] PS5 vibration intensity: %d\n", (int)v);
    ds_signal(ctx);
}

void input_ds_trigger_intensity(InputContext *ctx, ChiakiDualSenseEffectIntensity v)
{
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    switch (v) {
    case Off:    ds->trigger_intensity = -1;   break;
    case Strong: ds->trigger_intensity = 0x00; break;
    case Medium: ds->trigger_intensity = 0x60; break;
    case Weak:   ds->trigger_intensity = 0x90; break;
    default: break;
    }
    if (ds->trigger_intensity < 0) {   // switched off: release the triggers
        memset(ds->trig_left, 0, sizeof(ds->trig_left));
        memset(ds->trig_right, 0, sizeof(ds->trig_right));
        ds->trig_left[0] = ds->trig_right[0] = DS_TRIGGER_EFFECT_OFF;
        ds->trig_dirty = true;
    }
    pthread_mutex_unlock(&ds->mutex);
    app_log_always("[DS] PS5 trigger effect intensity: %d\n", (int)v);
    ds_signal(ctx);
}

void input_ds_allow(InputContext *ctx, bool allow)
{
    if (!ctx) return;
    pthread_mutex_lock(&ctx->ds.mutex);
    ctx->ds.allowed = allow;
    if (!allow)
        ds_drop_pending(&ctx->ds);
    pthread_mutex_unlock(&ctx->ds.mutex);
    ds_signal(ctx);
}

bool input_ds_take_notice(InputContext *ctx)
{
    if (!ctx || !ctx->ds.notice)
        return false;
    ctx->ds.notice = false;
    return true;
}

void input_ds_reset(InputContext *ctx)
{
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    // Only if effects were ever sent: writing anything switches the
    // controller to enhanced mode, which isn't needed otherwise.
    if (ds->written) {
        memset(ds->trig_left, 0, sizeof(ds->trig_left));
        memset(ds->trig_right, 0, sizeof(ds->trig_right));
        ds->trig_left[0] = ds->trig_right[0] = DS_TRIGGER_EFFECT_OFF;
        ds->trig_dirty = true;
        ds->rumble_left = ds->rumble_right = 0;
        ds->sent_left = ds->sent_right = 0;
        ds->rumble_dirty = true;
    }
    ds->haptic_sum = 0;
    ds->haptic_frames = 0;
    ds->haptic_on = false;
    // A new stream starts at full intensity until the PS5 says otherwise.
    ds->trigger_intensity = 0x00;
    ds->rumble_intensity = 0x00;
    pthread_mutex_unlock(&ds->mutex);
    ds_signal(ctx);
}

// ── Rumble test API (UI thread) ───────────────────────────────────────────────

int input_ds_test_count(void)
{
    return DS_TEST_COUNT;
}

const char *input_ds_test_name(int i)
{
    return (i >= 0 && i < DS_TEST_COUNT) ? DS_TESTS[i].name : "";
}

void input_ds_test_open(InputContext *ctx, bool open)
{
    if (!ctx) return;
    ctx->ds.test_screen = open;
    if (!open)
        input_ds_test_stop(ctx);
}

void input_ds_test_start(InputContext *ctx, int i)
{
    if (!ctx || i < 0 || i >= DS_TEST_COUNT) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    ds->test = i;
    ds->test_step = 0;
    ds->test_writes = 0;
    ds->test_fail_ms = 0;
    ds->test_off = ds->test_probe = false;
    ds->test_probe_msg[0] = '\0';
    get_monotonic(&ds->test_start);
    ds->test_next = ds->test_end = ds->test_start;
    bool present = ds->fd >= 0;
    bool full = ds->enhanced;
    char path[32];
    snprintf(path, sizeof(path), "%s", ds->path);
    if (present) {
        ds->test_result = DS_TEST_RUNNING;
        ds_drop_pending(ds);
        ds->disabled = false;    // a test may write even after a cut-off
        ds->written = false;     // restarts the "full reports?" timer
        ds->recent_n = 0;
    } else {
        ds->test_result = DS_TEST_NO_PAD;
    }
    pthread_mutex_unlock(&ds->mutex);
    if (present)
        app_log_always("[RTEST] Starting \"%s\" on %s (controller in %s mode)\n",
                       DS_TESTS[i].name, path, full ? "full report" : "simple report");
    else
        app_log_always("[RTEST] \"%s\": no DualSense raw HID node open\n", DS_TESTS[i].name);
    ds_signal(ctx);
}

void input_ds_test_stop(InputContext *ctx)
{
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    bool was = ds->test >= 0 && ds->test_result == DS_TEST_RUNNING;
    unsigned writes = ds->test_writes;
    int t = ds->test;
    if (was) {
        ds->test_result = DS_TEST_STOPPED;
        get_monotonic(&ds->test_end);
        ds->test_off = true;
    }
    pthread_mutex_unlock(&ds->mutex);
    if (was) {
        app_log_always("[RTEST] Stopped \"%s\" after %u reports, controller still talking\n",
                       DS_TESTS[t].name, writes);
        ds_signal(ctx);
    }
}

void input_ds_test_status(InputContext *ctx, DsTestStatus *out)
{
    memset(out, 0, sizeof(*out));
    out->test = -1;
    out->ms_since_full = -1;
    if (!ctx) return;
    DsState *ds = &ctx->ds;
    pthread_mutex_lock(&ds->mutex);
    out->present = ds->fd >= 0;
    snprintf(out->path, sizeof(out->path), "%s", ds->path);
    out->full_mode = ds->enhanced;
    out->full = ds->hid_full;
    out->simple = ds->hid_simple;
    out->writes = ds->writes;
    out->write_errors = ds->write_errors;
    out->slowest_write_ms = ds->slowest_write_ms;
    if (ds->hid_full > 0)
        out->ms_since_full = ms_elapsed(&ds->last_full);
    out->test = ds->test;
    out->result = ds->test >= 0 ? ds->test_result : DS_TEST_IDLE;
    if (ds->test >= 0) {
        out->elapsed_ms = ds->test_result == DS_TEST_RUNNING
                        ? ms_elapsed(&ds->test_start)
                        : ms_between(&ds->test_start, &ds->test_end);
        out->test_writes = ds->test_writes;
        out->fail_ms = ds->test_fail_ms;
        snprintf(out->probe, sizeof(out->probe), "%s", ds->test_probe_msg);
    }
    pthread_mutex_unlock(&ds->mutex);

    pthread_mutex_lock(&ctx->state_mutex);
    out->buttons = ctx->state.buttons;
    out->lx = ctx->state.left_x;
    out->ly = ctx->state.left_y;
    pthread_mutex_unlock(&ctx->state_mutex);
}

// ── TV remote handler (SDL keyboard events only) ───────────────────────────────
// Gamepad events are handled entirely in evdev_reader() above.
// This function only processes SDL_KEYDOWN/KEYUP from the TV remote.
// Back is intentionally absent — main.c handles it (back to the main menu).
void input_handle_event(SDL_Event *ev, InputContext *ctx, ChiakiSession *session)
{
    if (!ctx) return;
    if (ev->type != SDL_KEYDOWN && ev->type != SDL_KEYUP) return;

    bool pressed = (ev->type == SDL_KEYDOWN);
    uint32_t btn = 0;
    SDL_Keycode key = ev->key.keysym.sym;

    if      (key == SDLK_UP    || (int)key == WEBOS_KEY_UP)    btn = CHIAKI_CONTROLLER_BUTTON_DPAD_UP;
    else if (key == SDLK_DOWN  || (int)key == WEBOS_KEY_DOWN)  btn = CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;
    else if (key == SDLK_LEFT  || (int)key == WEBOS_KEY_LEFT)  btn = CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;
    else if (key == SDLK_RIGHT || (int)key == WEBOS_KEY_RIGHT) btn = CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT;
    else if (key == SDLK_RETURN|| (int)key == WEBOS_KEY_OK)    btn = CHIAKI_CONTROLLER_BUTTON_CROSS;
    else if ((int)key == WEBOS_KEY_RED)                        btn = CHIAKI_CONTROLLER_BUTTON_BOX;
    else if ((int)key == WEBOS_KEY_GREEN)                      btn = CHIAKI_CONTROLLER_BUTTON_CROSS;
    else if ((int)key == WEBOS_KEY_BLUE)                       btn = CHIAKI_CONTROLLER_BUTTON_OPTIONS;
    else if ((int)key == WEBOS_KEY_YELLOW)                     btn = CHIAKI_CONTROLLER_BUTTON_PYRAMID;
    else return;

    pthread_mutex_lock(&ctx->state_mutex);
    if (pressed) ctx->state.buttons |= btn;
    else         ctx->state.buttons &= ~btn;
    ChiakiControllerState snap = ctx->state;
    pthread_mutex_unlock(&ctx->state_mutex);

    chiaki_session_set_controller_state(session, &snap);
}
