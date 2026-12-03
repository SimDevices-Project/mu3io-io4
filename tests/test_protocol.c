#include "../io4_protocol.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void input(void)
{
    /* First hardware frame from GT001well/ongeki-linux-pad, captures/io4-capture-2.txt. */
    uint8_t report[64] = {[0] = 1, [1] = 0x18, [2] = 0x95, [30] = 0x40, [32] = 0x80, [33] = 0x20};
    struct io4_input state;
    assert(io4_decode(report, sizeof(report), &state));
    assert(state.op == 0 && state.left == 0 && state.right == 0);
    assert(state.lever == -5401 && state.coin_count == 0);

    const struct { uint8_t byte, mask, op, left, right; } keys[] = {
        {30, 0x02, 1, 0, 0}, {29, 0x40, 2, 0, 0},
        {29, 0x01, 0, 1, 0}, {29, 0x20, 0, 2, 0}, {29, 0x10, 0, 4, 0},
        {32, 0x80, 0, 8, 0}, {32, 0x40, 0, 16, 0},
        {29, 0x02, 0, 0, 1}, {31, 0x01, 0, 0, 2}, {30, 0x80, 0, 0, 4},
        {30, 0x40, 0, 0, 8}, {30, 0x20, 0, 0, 16}
    };
    for (unsigned i = 0; i < sizeof(keys)/sizeof(keys[0]); i++) {
        report[keys[i].byte] ^= keys[i].mask;
        assert(io4_decode(report, sizeof(report), &state));
        assert(state.op == keys[i].op && state.left == keys[i].left && state.right == keys[i].right);
        report[keys[i].byte] ^= keys[i].mask;
    }
    for (unsigned adc = 0; adc <= 65535; adc++) {
        report[1] = (uint8_t)adc;
        report[2] = (uint8_t)(adc >> 8);
        assert(io4_decode(report, sizeof(report), &state));
        assert((unsigned)(0x7fff - state.lever) == adc);
    }
    report[25] = 0x03;  /* Chute condition and chute 1 must not contribute to the count. */
    report[28] = 12;
    report[26] = 255;
    assert(io4_decode(report, sizeof(report), &state) && state.coin_count == 255);
    report[26] = 0;
    assert(io4_decode(report, sizeof(report), &state) && state.coin_count == 0);
    state.lever = 345;
    assert(!io4_decode(report, 63, &state));
    report[0] = 0xaa;
    assert(!io4_decode(report, 64, &state));
    assert(!io4_decode(NULL, 64, &state));
    assert(!io4_decode(report, 64, NULL));
    assert(state.lever == 345);
}

static void output(void)
{
    uint8_t report[64], rgb[18] = {0};
    uint8_t expected[64] = {0x10, 0x04};
    /* Big-endian GPIO words decoded by the package's board-1 callback, in RGB argument order. */
    const uint32_t masks[] = {
        0x80000000u,0x10000000u,0x40000000u, 0x08000000u,0x20000000u,0x04000000u,
        0x02000000u,0x01000000u,0x00800000u, 0x00400000u,0x00200000u,0x00100000u,
        0x00080000u,0x00040000u,0x00020000u, 0x00010000u,0x00008000u,0x00004000u
    };
    for (unsigned i = 0; i < sizeof(rgb); i++) {
        rgb[i] = (uint8_t)(i + 1);
        for (unsigned j = 0; j < 4; j++)
            expected[2 + j] = (uint8_t)(masks[i] >> (24 - 8 * j));
        memset(report, 0xff, sizeof(report));
        io4_gpio_report(report, rgb);
        assert(memcmp(report, expected, sizeof(report)) == 0);
        rgb[i] = 0;
    }
    io4_gpio_report(report, rgb);
    memset(expected + 2, 0, 62);
    assert(memcmp(report, expected, sizeof(report)) == 0);

    const uint8_t startup[][2] = {
        {IO4_CLEAR_BOARD_STATUS, 0}, {IO4_SET_COMM_TIMEOUT, IO4_COMM_TIMEOUT_VALUE},
        {IO4_SET_SAMPLING_COUNT, IO4_SAMPLING_COUNT_VALUE}
    };
    const uint8_t wire[][64] = {{0x10, 3}, {0x10, 1, 0}, {0x10, 2, 6}};
    for (unsigned i = 0; i < sizeof(startup)/sizeof(startup[0]); i++) {
        memset(report, 0xff, sizeof(report));
        io4_command_report(report, startup[i][0], startup[i][1]);
        assert(memcmp(report, wire[i], sizeof(report)) == 0);
    }
}

int main(void)
{
    input();
    output();
    puts("PASS IO4 wire protocol: switches, 65536 ADC values, coin wrap, GPIO and startup");
    return 0;
}
