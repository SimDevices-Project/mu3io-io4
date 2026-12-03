#ifndef IO4_PROTOCOL_H
#define IO4_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    IO4_REPORT_SIZE = 64,
    IO4_SET_COMM_TIMEOUT = 0x01,
    IO4_SET_SAMPLING_COUNT = 0x02,
    IO4_CLEAR_BOARD_STATUS = 0x03,
    IO4_SET_GENERAL_OUTPUT = 0x04,
    IO4_COMM_TIMEOUT_VALUE = 0,
    IO4_SAMPLING_COUNT_VALUE = 6
};

struct io4_input {
    int16_t lever;
    uint8_t op, left, right;
    uint8_t coin_count;  /* Chute 0 counter wraps modulo 256; the condition is a separate byte. */
};

bool io4_decode(const uint8_t *report, size_t size, struct io4_input *out);
void io4_command_report(uint8_t out[IO4_REPORT_SIZE], uint8_t command, uint8_t param);
/* Board 1 RGB triplets in L1,L2,L3,R1,R2,R3 order. */
void io4_gpio_report(uint8_t out[IO4_REPORT_SIZE], const uint8_t rgb[18]);

#endif
