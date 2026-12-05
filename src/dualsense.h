#pragma once

// DualSense (PS5 controller) over Bluetooth: building effect reports and
// reading the full input report.  Pure byte handling with no I/O, so it can be
// unit-tested off the TV.
//
// Layouts follow the Linux driver (drivers/hid/hid-playstation.c) and SDL3's
// SDL_hidapi_ps5.c.  A controller paired over Bluetooth starts in "simple"
// mode (input report 0x01, which the TV's generic HID driver understands).
// The first effects report written to it switches it to "enhanced" mode for
// the rest of the connection: it then only sends input report 0x31, which the
// generic driver can't parse, so input has to be read from hidraw too.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <chiaki/controller.h>

#define DS_VENDOR_SONY        0x054c
#define DS_PRODUCT_DUALSENSE  0x0ce6
#define DS_PRODUCT_EDGE       0x0df2

#define DS_BT_REPORT_ID       0x31   // input and output, enhanced mode
#define DS_BT_REPORT_SIZE     78
#define DS_COMMON_SIZE        47     // the effects block inside an output report

// Offsets inside the 47-byte effects block (same as SDL's DS5EffectsState_t).
enum {
    DS_FX_FLAG0          = 0,   // 0x01 rumble (old firmware), 0x02 haptics select,
                                // 0x04 right trigger, 0x08 left trigger
    DS_FX_FLAG1          = 1,   // 0x04 lightbar, 0x40 effect intensity
    DS_FX_MOTOR_RIGHT    = 2,   // high-frequency motor
    DS_FX_MOTOR_LEFT     = 3,   // low-frequency motor
    DS_FX_RIGHT_TRIGGER  = 10,  // type + 10 parameter bytes
    DS_FX_LEFT_TRIGGER   = 21,  // type + 10 parameter bytes
    DS_FX_INTENSITY      = 36,  // trigger (high nibble) | rumble (low nibble)
    DS_FX_FLAG2          = 38,  // 0x04 rumble ("compatible vibration v2")
    DS_FX_LED_RED        = 44,
    DS_FX_LED_GREEN      = 45,
    DS_FX_LED_BLUE       = 46,
};

#define DS_TRIGGER_EFFECT_OFF 0x05   // trigger type that releases any resistance

// Standard CRC-32 (as zlib) over one seed byte followed by `len` bytes.
// Bluetooth reports use seed 0xA1 for input, 0xA2 for output.
uint32_t ds_crc32(uint8_t seed, const uint8_t *data, size_t len);

// Wrap an effects block into a 78-byte Bluetooth output report (report id,
// sequence number, tag, block, padding, CRC).  `seq` only uses its low 4 bits.
void ds_build_bt_output(uint8_t out[DS_BT_REPORT_SIZE], uint8_t seq,
                        const uint8_t fx[DS_COMMON_SIZE]);

// Parse a Bluetooth input report.  Returns false (leaving `out` untouched) if
// it is not a valid enhanced report — wrong id, too short, or bad CRC.
// On success sets the sticks, analog triggers and every button bit that the
// controller owns (D-pad, face buttons, shoulders, Create, Options, L3, R3,
// PS, touchpad click); other fields of `out` are left alone.
bool ds_parse_bt_input(const uint8_t *buf, size_t len, ChiakiControllerState *out);

// Every DualSense button bit ds_parse_bt_input() writes.
#define DS_OWNED_BUTTONS ( \
    CHIAKI_CONTROLLER_BUTTON_CROSS | CHIAKI_CONTROLLER_BUTTON_MOON | \
    CHIAKI_CONTROLLER_BUTTON_BOX | CHIAKI_CONTROLLER_BUTTON_PYRAMID | \
    CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT | CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT | \
    CHIAKI_CONTROLLER_BUTTON_DPAD_UP | CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN | \
    CHIAKI_CONTROLLER_BUTTON_L1 | CHIAKI_CONTROLLER_BUTTON_R1 | \
    CHIAKI_CONTROLLER_BUTTON_L3 | CHIAKI_CONTROLLER_BUTTON_R3 | \
    CHIAKI_CONTROLLER_BUTTON_OPTIONS | CHIAKI_CONTROLLER_BUTTON_SHARE | \
    CHIAKI_CONTROLLER_BUTTON_TOUCHPAD | CHIAKI_CONTROLLER_BUTTON_PS)

// Rumble strength (0..65535) for one frame of the PS5's haptics stream
// (interleaved stereo int16), the way chiaki-ng drives rumble from haptics
// when it can't play them as audio: mean |sample|*2 per channel, quiet
// channels (<= 100) count as zero, the louder channel wins, and anything
// non-zero is at least 512 so weak effects are still felt.
uint16_t ds_haptics_strength(const uint8_t *buf, size_t size);
