#include "dualsense.h"

#include <string.h>

uint32_t ds_crc32(uint8_t seed, const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i <= len; i++) {
        crc ^= (i == 0) ? seed : data[i - 1];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void ds_build_bt_output(uint8_t out[DS_BT_REPORT_SIZE], uint8_t seq,
                        const uint8_t fx[DS_COMMON_SIZE])
{
    memset(out, 0, DS_BT_REPORT_SIZE);
    out[0] = DS_BT_REPORT_ID;
    out[1] = (uint8_t)((seq & 0x0F) << 4);   // sequence number, tag 0
    out[2] = 0x10;                           // required tag
    memcpy(&out[3], fx, DS_COMMON_SIZE);
    put_le32(&out[DS_BT_REPORT_SIZE - 4],
             ds_crc32(0xA2, out, DS_BT_REPORT_SIZE - 4));
}

static int16_t stick(uint8_t v)
{
    // Same scaling as the evdev path (0..255 → -32767..32767).
    return (int16_t)((((int32_t)v) * 65534) / 255 - 32767);
}

bool ds_parse_bt_input(const uint8_t *buf, size_t len, ChiakiControllerState *out)
{
    if (!buf || len < DS_BT_REPORT_SIZE || buf[0] != DS_BT_REPORT_ID)
        return false;
    if (ds_crc32(0xA1, buf, DS_BT_REPORT_SIZE - 4) != get_le32(&buf[DS_BT_REPORT_SIZE - 4]))
        return false;

    const uint8_t *r = &buf[2];   // after report id and one header byte
    out->left_x   = stick(r[0]);
    out->left_y   = stick(r[1]);
    out->right_x  = stick(r[2]);
    out->right_y  = stick(r[3]);
    out->l2_state = r[4];
    out->r2_state = r[5];

    const uint8_t b0 = r[7], b1 = r[8], b2 = r[9];
    uint32_t btn = 0;

    // Hat: 0 = up, then clockwise in 45° steps; 8 (or more) = released.
    static const uint32_t HAT[8] = {
        CHIAKI_CONTROLLER_BUTTON_DPAD_UP,
        CHIAKI_CONTROLLER_BUTTON_DPAD_UP   | CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN | CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN,
        CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN | CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT,
        CHIAKI_CONTROLLER_BUTTON_DPAD_UP   | CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT,
    };
    if ((b0 & 0x0F) < 8)
        btn |= HAT[b0 & 0x0F];

    if (b0 & 0x10) btn |= CHIAKI_CONTROLLER_BUTTON_BOX;       // Square
    if (b0 & 0x20) btn |= CHIAKI_CONTROLLER_BUTTON_CROSS;
    if (b0 & 0x40) btn |= CHIAKI_CONTROLLER_BUTTON_MOON;      // Circle
    if (b0 & 0x80) btn |= CHIAKI_CONTROLLER_BUTTON_PYRAMID;   // Triangle
    if (b1 & 0x01) btn |= CHIAKI_CONTROLLER_BUTTON_L1;
    if (b1 & 0x02) btn |= CHIAKI_CONTROLLER_BUTTON_R1;
    // b1 & 0x04 / 0x08 are digital L2 / R2; the analog values above are used.
    if (b1 & 0x10) btn |= CHIAKI_CONTROLLER_BUTTON_SHARE;     // Create
    if (b1 & 0x20) btn |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
    if (b1 & 0x40) btn |= CHIAKI_CONTROLLER_BUTTON_L3;
    if (b1 & 0x80) btn |= CHIAKI_CONTROLLER_BUTTON_R3;
    if (b2 & 0x01) btn |= CHIAKI_CONTROLLER_BUTTON_PS;
    if (b2 & 0x02) btn |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
    // b2 & 0x04 is the mute button, which isn't sent to the PS5.

    out->buttons = (out->buttons & ~(uint32_t)DS_OWNED_BUTTONS) | btn;
    return true;
}

#define HAPTIC_MIN_STRENGTH   100
#define HAPTIC_FLOOR          (1u << 9)

uint16_t ds_haptics_strength(const uint8_t *buf, size_t size)
{
    const size_t frame = 2 * sizeof(int16_t);   // one stereo sample
    if (!buf || size < frame || size % frame != 0)
        return 0;

    size_t count = size / frame;
    uint64_t sum_l = 0, sum_r = 0;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *p = buf + i * frame;
        int16_t l = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
        int16_t r = (int16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
        sum_l += (uint32_t)(l < 0 ? -(int32_t)l : l) * 2u;
        sum_r += (uint32_t)(r < 0 ? -(int32_t)r : r) * 2u;
    }
    uint64_t avg_l = sum_l / count, avg_r = sum_r / count;
    if (avg_l <= HAPTIC_MIN_STRENGTH) avg_l = 0;
    if (avg_r <= HAPTIC_MIN_STRENGTH) avg_r = 0;

    uint64_t s = avg_l > avg_r ? avg_l : avg_r;
    if (s == 0)
        return 0;
    if (s < HAPTIC_FLOOR) s = HAPTIC_FLOOR;
    if (s > 0xFFFF)       s = 0xFFFF;
    return (uint16_t)s;
}
