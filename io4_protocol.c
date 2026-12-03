#include "io4_protocol.h"

#include <string.h>

static uint8_t game_buttons(uint32_t switches, const uint8_t positions[5])
{
    uint8_t result = 0;
    for (unsigned i = 0; i < 5; i++)
        result |= (uint8_t)(((switches >> positions[i]) & 1u) << i);
    return result;
}

bool io4_decode(const uint8_t *report, size_t size, struct io4_input *out)
{
    if (!report || !out || size != IO4_REPORT_SIZE || report[0] != 0x01)
        return false;

    static const uint8_t left[] = {0, 5, 4, 31, 30};
    static const uint8_t right[] = {1, 16, 15, 14, 13};
    uint32_t switches = (uint32_t)report[29] | ((uint32_t)report[30] << 8) |
                        ((uint32_t)report[31] << 16) | ((uint32_t)report[32] << 24);
    /* The two side switches are closed at rest. The MU3 API uses pressed=1. */
    switches ^= (UINT32_C(1) << 31) | (UINT32_C(1) << 14);
    int adc = report[1] | ((int)report[2] << 8);
    out->lever = (int16_t)(0x7fff - adc);
    out->left = game_buttons(switches, left);
    out->right = game_buttons(switches, right);
    out->op = (uint8_t)(((switches >> 9) & 1u) | (((switches >> 6) & 1u) << 1));
    out->coin_count = report[26];
    return true;
}

void io4_command_report(uint8_t out[IO4_REPORT_SIZE], uint8_t command, uint8_t param)
{
    memset(out, 0, IO4_REPORT_SIZE);
    out[0] = 0x10;
    out[1] = command;
    out[2] = param;
}

void io4_gpio_report(uint8_t out[IO4_REPORT_SIZE], const uint8_t rgb[18])
{
    /* IO4 numbers GPIO pins from the high bit of the first payload byte. */
    static const uint8_t pins[] = {0,3,1, 4,2,5, 6,7,8, 9,10,11, 12,13,14, 15,16,17};
    io4_command_report(out, IO4_SET_GENERAL_OUTPUT, 0);
    for (unsigned i = 0; i < sizeof(pins); i++) {
        unsigned pin = pins[i];
        if (rgb[i])
            out[2 + pin / 8] |= (uint8_t)(0x80u >> (pin % 8));
    }
}
