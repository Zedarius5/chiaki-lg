#include "input.h"
#include "app_log.h"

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
#define WEBOS_KEY_BACK      1073742094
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
    uint16_t  btn_base;   // LAYOUT_SONY_GENERIC: code of the first button (Square)
    int  abs_min[ABS_CNT];
    int  abs_max[ABS_CNT];
    ChordState chord;
} GamepadDev;

#define SONY_VENDOR_ID  0x054c
#define RESCAN_MS       5000   // fallback poll, only used without inotify
#define MAX_SEEN        32     // devices already reported in the log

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

    if (session)
        return;
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_UP)    push_menu_key(SDLK_UP);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN)  push_menu_key(SDLK_DOWN);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT)  push_menu_key(SDLK_LEFT);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT) push_menu_key(SDLK_RIGHT);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_CROSS)      push_menu_key(SDLK_RETURN);
    if (pressed & CHIAKI_CONTROLLER_BUTTON_MOON)       push_menu_key(SDLK_ESCAPE);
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

        if (sel <= 0) continue;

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
                             PadLayout *layout, uint16_t *btn_base)
{
    struct input_id id;
    memset(&id, 0, sizeof(id));
    ioctl(fd, EVIOCGID, &id);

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
        uint16_t  btn_base = 0;
        bool log_it = first_sighting(ctx, path, devname);
        if (!classify_gamepad(fd, devname, log_it, &layout, &btn_base)) { close(fd); continue; }

        GamepadDev *pad = free_slot(ctx);
        if (!pad) {
            app_log_always("[INPUT] Already using %d gamepads - ignoring \"%s\"\n",
                           MAX_GAMEPADS, devname);
            close(fd);
            break;
        }

        memset(pad, 0, sizeof(*pad));
        pad->layout   = layout;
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
}

// ── Raw HID access probe (diagnostic only) ─────────────────────────────────────
// DualSense trigger effects and rumble need output reports written straight
// to the controller through /dev/hidraw*.  Whether the app may open those
// nodes depends on the TV, so log what is there and whether it can be opened
// for writing.  Nothing is written to the device here.
static void log_hidraw_access(void)
{
    DIR *dir = opendir("/dev");
    if (!dir) return;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "hidraw", 6) != 0) continue;
        found++;
        char path[64];
        snprintf(path, sizeof(path), "/dev/%s", ent->d_name);

        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            int rd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            app_log_always("[HIDRAW] %s: cannot open read/write (%s)%s\n", path,
                           strerror(errno), rd >= 0 ? ", read-only OK" : "");
            if (rd >= 0) close(rd);
            continue;
        }
        struct hidraw_devinfo info;
        memset(&info, 0, sizeof(info));
        char name[128] = {0};
        ioctl(fd, HIDIOCGRAWINFO, &info);
        ioctl(fd, HIDIOCGRAWNAME(sizeof(name) - 1), name);
        app_log_always("[HIDRAW] %s: read/write OK - \"%s\" bus=%u vendor=%04x product=%04x\n",
                       path, name, info.bustype,
                       (unsigned)(uint16_t)info.vendor, (unsigned)(uint16_t)info.product);
        close(fd);
    }
    closedir(dir);
    if (!found)
        app_log_always("[HIDRAW] No /dev/hidraw* devices visible to the app\n");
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

    ctx->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ctx->inotify_fd >= 0 &&
        inotify_add_watch(ctx->inotify_fd, "/dev/input", IN_CREATE | IN_ATTRIB) < 0) {
        close(ctx->inotify_fd);
        ctx->inotify_fd = -1;
    }
    app_log_always("[INPUT] New-controller detection: %s\n",
                   ctx->inotify_fd >= 0 ? "on connect (inotify)"
                                        : "polling every 5 s (inotify unavailable)");

    scan_gamepads(ctx);
    log_hidraw_access();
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

// ── TV remote handler (SDL keyboard events only) ───────────────────────────────
// Gamepad events are handled entirely in evdev_reader() above.
// This function only processes SDL_KEYDOWN/KEYUP from the TV remote.
// WEBOS_KEY_BACK is intentionally absent — it exits the app (handled in main.c).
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
