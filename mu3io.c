#include "mu3io.h"
#include "io4_hid.h"
#include "io4_protocol.h"

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

enum {
    COIN_BUTTON = 0x04,
    RECONNECT_MS = 300,
    READ_WAIT_MS = 20,
    GPIO_REFRESH_MS = 500,
    STALE_INPUT_MS = 750,
    IDLE_POLL_MS = 3000
};

/* Both game processes can initialize the DLL. Only the process polling
 * the virtual IO4 needs a connection to the physical board. */
static SRWLOCK lock = SRWLOCK_INIT;
static bool worker_running;
static ULONGLONG last_poll;
static struct io4_input latest, polled;
static unsigned pending_coins;
static uint8_t requested_gpio[IO4_REPORT_SIZE];
static bool have_gpio;

static void neutralize(void)
{
    memset(&latest, 0, sizeof(latest));
    pending_coins = 0;
}

static bool accept_input(const uint8_t *report, bool first)
{
    struct io4_input sample;
    if (!io4_decode(report, IO4_REPORT_SIZE, &sample))
        return false;
    AcquireSRWLockExclusive(&lock);
    if (!first) {
        /* Half-range serial arithmetic handles FF -> 00 and discards
         * implausibly large jumps between adjacent heartbeat reports. */
        uint8_t delta = (uint8_t)(sample.coin_count - latest.coin_count);
        if (delta < 128 && pending_coins <= UINT_MAX - delta)
            pending_coins += delta;
    }
    latest = sample;
    ReleaseSRWLockExclusive(&lock);
    return true;
}

#ifdef MU3IO_TRACE_LEDS
static void trace_gpio(const char *stage, const uint8_t *report)
{
    char line[96];
    snprintf(line, sizeof(line), "[mu3io-io4] board 1: GPIO %s %02X %02X %02X\n",
             stage, report[2], report[3], report[4]);
    OutputDebugStringA(line);
}
#endif

static bool update_gpio(io4_hid *device, uint8_t *sent, ULONGLONG *last_write)
{
    static bool logged_lit, logged_error;
    uint8_t desired[IO4_REPORT_SIZE];
    AcquireSRWLockShared(&lock);
    /* A board's startup or wake animation can overwrite a steady game color. */
    bool changed = have_gpio && (!*last_write || memcmp(sent, requested_gpio, sizeof(desired)) != 0);
    bool send = changed || (have_gpio && GetTickCount64() - *last_write >= GPIO_REFRESH_MS);
    if (send)
        memcpy(desired, requested_gpio, sizeof(desired));
    ReleaseSRWLockShared(&lock);
    if (send) {
        if (!io4_hid_write(device, desired, 100)) {
            if (!logged_error) {
                char line[96];
                snprintf(line, sizeof(line), "[mu3io-io4] board 1: GPIO write failed (Win32 %lu)\n",
                         GetLastError());
                OutputDebugStringA(line);
                logged_error = true;
            }
            return false;
        }
        logged_error = false;
#ifdef MU3IO_TRACE_LEDS
        if (changed) trace_gpio("written", desired);
#endif
        if (!logged_lit && (desired[2] || desired[3] || desired[4])) {
            OutputDebugStringA("[mu3io-io4] board 1: nonzero GPIO written\n");
            logged_lit = true;
        }
        memcpy(sent, desired, sizeof(desired));
        *last_write = GetTickCount64();
    }
    return true;
}

static DWORD WINAPI run_io(void *module)
{
    io4_hid *device = NULL;
    uint8_t report[IO4_REPORT_SIZE], sent[IO4_REPORT_SIZE];
    ULONGLONG last_report = 0;
    ULONGLONG last_write = 0;
    bool retrying = false;
    for (;;) {
        AcquireSRWLockExclusive(&lock);
        if (GetTickCount64() - last_poll >= IDLE_POLL_MS) {
            neutralize();
            ReleaseSRWLockExclusive(&lock);
            if (device) {
                io4_hid_close(device);
                device = NULL;
            }
            if (!io4_hid_idle()) {
                Sleep(READ_WAIT_MS);
                continue;
            }
            AcquireSRWLockExclusive(&lock);
            if (GetTickCount64() - last_poll >= IDLE_POLL_MS) {
                worker_running = false;
                ReleaseSRWLockExclusive(&lock);
                break;
            }
            ReleaseSRWLockExclusive(&lock);
            continue;
        }
        ReleaseSRWLockExclusive(&lock);

        bool opening = device == NULL;
        if (opening) {
            device = io4_hid_open(NULL, report);
            if (!device) {
                Sleep(RECONNECT_MS);
                continue;
            }
            last_write = 0;
            if (accept_input(report, true))
                last_report = GetTickCount64();
        }
        int result = io4_hid_read(device, report, READ_WAIT_MS);
        if (result > 0 && accept_input(report, false))
            last_report = GetTickCount64();
        if (result >= 0 && GetTickCount64() - last_report < STALE_INPUT_MS &&
            update_gpio(device, sent, &last_write)) {
            if (opening)
                OutputDebugStringA("[mu3io-io4] physical IO4 connected\n");
            retrying = false;
            continue;
        }

        AcquireSRWLockExclusive(&lock);
        neutralize();
        ReleaseSRWLockExclusive(&lock);
        io4_hid_close(device);
        device = NULL;
        if (!retrying)
            OutputDebugStringA("[mu3io-io4] physical IO4 disconnected; searching again\n");
        retrying = true;
        Sleep(RECONNECT_MS);
    }
    FreeLibraryAndExitThread((HMODULE)module, 0);
}

static HRESULT start_worker(void)
{
    /* The loader can release its own DLL reference while USB I/O is pending. */
    HMODULE module;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&lock, &module))
        return HRESULT_FROM_WIN32(GetLastError());
    HANDLE thread = CreateThread(NULL, 0, run_io, module, 0, NULL);
    if (!thread) {
        DWORD error = GetLastError();
        FreeLibrary(module);
        return HRESULT_FROM_WIN32(error);
    }
    CloseHandle(thread);
    worker_running = true;
    OutputDebugStringA("[mu3io-io4] looking for physical IO4 0CA3:0021\n");
    return S_OK;
}

uint16_t mu3_io_get_api_version(void)
{
    return 0x0101;
}

HRESULT mu3_io_init(void)
{
    static LONG logged;
    if (InterlockedExchange(&logged, 1) == 0) {
        OutputDebugStringA("[mu3io-io4] Powered by SimDevices - sim.bysb.net\n");
#ifdef MU3IO_TRACE_LEDS
        OutputDebugStringA("[mu3io-io4] board 1: GPIO trace enabled\n");
#endif
    }
    return S_OK;
}

HRESULT mu3_io_poll(void)
{
    AcquireSRWLockExclusive(&lock);
    last_poll = GetTickCount64();
    HRESULT result = worker_running ? S_OK : start_worker();
    bool last_coin = (polled.op & COIN_BUTTON) != 0;
    polled = latest;
    if (!last_coin && pending_coins != 0) {
        polled.op |= COIN_BUTTON;
        --pending_coins;
    }
    ReleaseSRWLockExclusive(&lock);
    return result;
}

void mu3_io_get_opbtns(uint8_t *buttons)
{
    AcquireSRWLockShared(&lock);
    if (buttons)
        *buttons = polled.op;
    ReleaseSRWLockShared(&lock);
}

void mu3_io_get_gamebtns(uint8_t *left, uint8_t *right)
{
    AcquireSRWLockShared(&lock);
    if (left)
        *left = polled.left;
    if (right)
        *right = polled.right;
    ReleaseSRWLockShared(&lock);
}

void mu3_io_get_lever(int16_t *lever)
{
    AcquireSRWLockShared(&lock);
    if (lever)
        *lever = polled.lever;
    ReleaseSRWLockShared(&lock);
}

HRESULT mu3_io_led_init(void)
{
    return S_OK;
}

void mu3_io_led_set_colors(uint8_t board, uint8_t *rgb)
{
    if (board != 1 || !rgb)
        return;
    uint8_t report[IO4_REPORT_SIZE];
    io4_gpio_report(report, rgb);
    AcquireSRWLockExclusive(&lock);
#ifdef MU3IO_TRACE_LEDS
    if (!have_gpio || memcmp(requested_gpio, report, sizeof(report)) != 0)
        trace_gpio("requested", report);
#endif
    memcpy(requested_gpio, report, sizeof(report));
    have_gpio = true;
    ReleaseSRWLockExclusive(&lock);
}
