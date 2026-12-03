/* From the project root, using x64 MinGW:
 * gcc -std=c11 -Wall -Wextra -Werror -I. tests/test_bridge.c mu3io.c io4_protocol.c -o test_bridge.exe
 * .\test_bridge.exe [absolute path to the release DLL]
 */
#include "io4_hid.h"
#include "mu3io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

enum connection { OFFLINE, ONLINE, STALLED };
struct io4_hid { int unused; };
static struct io4_hid board;
static SRWLOCK bus = SRWLOCK_INIT;
static enum connection connection;
static uint8_t input[64], output[64];
static LONG opens, writes;

static void physical(enum connection state, uint16_t adc, uint8_t coins)
{
    AcquireSRWLockExclusive(&bus);
    connection = state;
    input[0] = 0x01;
    input[1] = (uint8_t)adc;
    input[2] = (uint8_t)(adc >> 8);
    input[26] = input[28] = coins; /* SimGEKI mirrors the two counters. */
    input[29] = 0x01; /* L-A */
    input[30] = 0x42; /* test pressed, right side released */
    input[31] = 0x01; /* R-B */
    input[32] = 0x80; /* left side released */
    input[33] = 0x30;
    ReleaseSRWLockExclusive(&bus);
}

io4_hid *io4_hid_open(HANDLE stop, uint8_t first[64])
{
    (void)stop;
    InterlockedIncrement(&opens);
    AcquireSRWLockShared(&bus);
    int present = connection == ONLINE;
    if (present) memcpy(first, input, 64);
    ReleaseSRWLockShared(&bus);
    return present ? &board : NULL;
}

int io4_hid_read(io4_hid *device, uint8_t report[64], DWORD timeout_ms)
{
    CHECK(device == &board);
    Sleep(timeout_ms < 5 ? timeout_ms : 5);
    AcquireSRWLockShared(&bus);
    int result = connection == ONLINE ? 1 : connection == OFFLINE ? -1 : 0;
    if (result == 1) memcpy(report, input, 64);
    ReleaseSRWLockShared(&bus);
    return result;
}

BOOL io4_hid_write(io4_hid *device, const uint8_t report[64], DWORD timeout_ms)
{
    (void)timeout_ms;
    CHECK(device == &board);
    AcquireSRWLockExclusive(&bus);
    memcpy(output, report, 64);
    InterlockedIncrement(&writes);
    ReleaseSRWLockExclusive(&bus);
    return TRUE;
}

void io4_hid_close(io4_hid *device) { CHECK(device == &board); }
BOOL io4_hid_idle(void) { return TRUE; }

static void await_lever(int16_t expected)
{
    ULONGLONG end = GetTickCount64() + 2500;
    do {
        int16_t actual;
        CHECK(mu3_io_poll() == S_OK);
        mu3_io_get_lever(&actual);
        if (actual == expected) return;
        Sleep(5);
    } while (GetTickCount64() < end);
    fprintf(stderr, "timed out waiting for lever %d\n", expected);
    exit(1);
}

static void buttons(uint8_t op, uint8_t left, uint8_t right)
{
    uint8_t o, l, r;
    mu3_io_get_opbtns(&o);
    mu3_io_get_gamebtns(&l, &r);
    CHECK(o == op && l == left && r == right);
}

static void check_exports(const char *path)
{
    const char *names[] = {"mu3_io_get_api_version", "mu3_io_init", "mu3_io_poll",
        "mu3_io_get_opbtns", "mu3_io_get_gamebtns", "mu3_io_get_lever",
        "mu3_io_led_init", "mu3_io_led_set_colors"};
    HMODULE lib = LoadLibraryA(path);
    CHECK(lib);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        CHECK(GetProcAddress(lib, names[i]));
    CHECK(FreeLibrary(lib));
}

int main(int argc, char **argv)
{
    if (argc == 2) check_exports(argv[1]);
    CHECK(argc <= 2);
    CHECK(mu3_io_get_api_version() == 0x0101);
    CHECK(mu3_io_init() == S_OK && mu3_io_led_init() == S_OK);
    uint8_t colors[61 * 3];
    memset(colors, 0xff, sizeof(colors));
    mu3_io_led_set_colors(0, colors);
    CHECK(InterlockedCompareExchange(&opens, 0, 0) == 0);
    await_lever(0);
    buttons(0, 0, 0);

    physical(ONLINE, 0x0001, 0xfe);
    await_lever(32766);
    buttons(1, 1, 2); /* First report establishes the coin baseline. */
    CHECK(InterlockedCompareExchange(&writes, 0, 0) == 0);
    mu3_io_led_set_colors(1, colors);
    ULONGLONG end = GetTickCount64() + 1000;
    while (!InterlockedCompareExchange(&writes, 0, 0) && GetTickCount64() < end) Sleep(5);
    const uint8_t all_buttons_lit[64] = {0x10, 4, 0xff, 0xff, 0xc0};
    AcquireSRWLockShared(&bus);
    CHECK(!memcmp(output, all_buttons_lit, sizeof(output)));
    ReleaseSRWLockShared(&bus);

    physical(ONLINE, 0xfffe, 0x00); /* Two coins across counter wrap. */
    await_lever(-32767);
    buttons(5, 1, 2);
    buttons(5, 1, 2); /* Repeated reads share one poll snapshot. */
    CHECK(mu3_io_poll() == S_OK); buttons(1, 1, 2);
    CHECK(mu3_io_poll() == S_OK); buttons(5, 1, 2);
    CHECK(mu3_io_poll() == S_OK); buttons(1, 1, 2);
    CHECK(mu3_io_poll() == S_OK); buttons(1, 1, 2);

    physical(OFFLINE, 0, 0);
    await_lever(0);
    buttons(0, 0, 0);
    physical(ONLINE, 0, 13);
    await_lever(32767);
    buttons(1, 1, 2);
    physical(STALLED, 0, 0); /* Open handle stops producing reports. */
    await_lever(0);
    buttons(0, 0, 0);
    puts("PASS bridge ABI, coin pulses, LEDs, disconnect, reconnect and stale input");
    return 0;
}
