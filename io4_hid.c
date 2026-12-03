#include "io4_hid.h"

#include <cfgmgr32.h>
#include <hidsdi.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { IO4_INPUT_ID = 0x01, IO4_OUTPUT_ID = 0x10 };

struct io_request {
    OVERLAPPED ov;
    uint8_t *bytes;
    DWORD capacity;
    BOOL pending;
};

struct io4_hid {
    HANDLE file, stop;
    struct io_request input, output;
    struct io4_hid *next;
    WCHAR path[];
};

/* The worker owns this list. A driver can take longer than our close deadline
 * to cancel an IRP. Keep its buffers alive and try other devices meanwhile. */
static io4_hid *closing;
static WCHAR *last_connected_path;

static BOOL stopped(HANDLE event)
{
    return event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
}

static void release_device(io4_hid *d)
{
    CloseHandle(d->file);
    if (d->input.ov.hEvent) CloseHandle(d->input.ov.hEvent);
    if (d->output.ov.hEvent) CloseHandle(d->output.ov.hEvent);
    free(d);
}

static BOOL requests_finished(io4_hid *d, DWORD timeout)
{
    HANDLE events[2];
    DWORD count = 0;
    if (d->input.pending) events[count++] = d->input.ov.hEvent;
    if (d->output.pending) events[count++] = d->output.ov.hEvent;
    return !count || WaitForMultipleObjects(count, events, TRUE, timeout) == WAIT_OBJECT_0;
}

static void reap_closed(void)
{
    io4_hid **link = &closing;
    while (*link) {
        io4_hid *d = *link;
        if (requests_finished(d, 0)) {
            *link = d->next;
            release_device(d);
        } else {
            link = &d->next;
        }
    }
}

BOOL io4_hid_idle(void)
{
    reap_closed();
    if (closing) return FALSE;
    free(last_connected_path);
    last_connected_path = NULL;
    return TRUE;
}

void io4_hid_close(io4_hid *d)
{
    reap_closed();
    if (!d) return;
    if (d->input.pending || d->output.pending)
        CancelIoEx(d->file, NULL);
    if (requests_finished(d, 20)) {
        release_device(d);
    } else {
        d->next = closing;
        closing = d;
    }
}

static int transfer(io4_hid *d, BOOL write, DWORD timeout)
{
    struct io_request *req = write ? &d->output : &d->input;
    if (stopped(d->stop)) {
        SetLastError(ERROR_OPERATION_ABORTED);
        return -1;
    }

    BOOL complete = FALSE;
    if (!req->pending) {
        HANDLE event = req->ov.hEvent;
        req->ov = (OVERLAPPED){ .hEvent = event };
        ResetEvent(event);
        DWORD bytes;
        complete = write
            ? WriteFile(d->file, req->bytes, req->capacity, &bytes, &req->ov)
            : ReadFile(d->file, req->bytes, req->capacity, &bytes, &req->ov);
        if (!complete && GetLastError() != ERROR_IO_PENDING) return -1;
        req->pending = TRUE;
    }

    if (!complete) {
        HANDLE events[] = { d->stop, req->ov.hEvent };
        DWORD status = d->stop ? WaitForMultipleObjects(2, events, FALSE, timeout)
                               : WaitForSingleObject(req->ov.hEvent, timeout);
        if (status == WAIT_TIMEOUT) return 0;
        if (d->stop && status == WAIT_OBJECT_0) {
            SetLastError(ERROR_OPERATION_ABORTED);
            return -1;
        }
        if (status != WAIT_OBJECT_0 + (d->stop != NULL)) return -1;
    }

    DWORD bytes;
    BOOL done = GetOverlappedResult(d->file, &req->ov, &bytes, FALSE);
    req->pending = !done && GetLastError() == ERROR_IO_INCOMPLETE;
    if (!done || bytes == 0 || bytes > req->capacity) return -1;
    if (write) return bytes == req->capacity ? 1 : -1;
    if (req->bytes[0] == IO4_INPUT_ID && bytes < IO4_HID_REPORT_SIZE) return -1;
    return 1;
}

int io4_hid_read(io4_hid *d, uint8_t report[IO4_HID_REPORT_SIZE], DWORD timeout)
{
    if (!d || !report || timeout == INFINITE) return -1;
    if (closing) reap_closed();
    ULONGLONG start = GetTickCount64();
    DWORD left = timeout;
    for (;;) {
        int status = transfer(d, FALSE, left);
        if (status != 1) return status;
        if (d->input.bytes[0] == IO4_INPUT_ID) {
            memcpy(report, d->input.bytes, IO4_HID_REPORT_SIZE);
            return 1;
        }
        /* Some top-level collections have additional input report IDs. */
        ULONGLONG elapsed = GetTickCount64() - start;
        if (elapsed >= timeout) return 0;
        left = timeout - (DWORD)elapsed;
    }
}

BOOL io4_hid_write(io4_hid *d, const uint8_t report[IO4_HID_REPORT_SIZE], DWORD timeout)
{
    if (!d || !report || report[0] != IO4_OUTPUT_ID || timeout == INFINITE ||
        d->output.pending)
        return FALSE;
    memcpy(d->output.bytes, report, IO4_HID_REPORT_SIZE);
    return transfer(d, TRUE, timeout) == 1;
}

static BOOL has_io4_reports(HANDLE file, HIDP_CAPS *caps)
{
    HIDD_ATTRIBUTES attrs = { .Size = sizeof(attrs) };
    if (!HidD_GetAttributes(file, &attrs) || attrs.VendorID != 0x0ca3 ||
        attrs.ProductID != 0x0021)
        return FALSE;

    PHIDP_PREPARSED_DATA data;
    if (!HidD_GetPreparsedData(file, &data)) return FALSE;
    BOOL valid = FALSE;
    if (HidP_GetCaps(data, caps) == HIDP_STATUS_SUCCESS &&
        caps->InputReportByteLength >= IO4_HID_REPORT_SIZE &&
        caps->OutputReportByteLength >= IO4_HID_REPORT_SIZE) {
        /* HIDP_CAPS lengths are collection-wide maxima, including report ID. */
        size_t size = caps->InputReportByteLength > caps->OutputReportByteLength
                    ? caps->InputReportByteLength : caps->OutputReportByteLength;
        char *sample = malloc(size);
        valid = sample &&
            HidP_InitializeReportForID(HidP_Input, IO4_INPUT_ID, data, sample,
                                       caps->InputReportByteLength) == HIDP_STATUS_SUCCESS &&
            HidP_InitializeReportForID(HidP_Output, IO4_OUTPUT_ID, data, sample,
                                       caps->OutputReportByteLength) == HIDP_STATUS_SUCCESS;
        free(sample);
    }
    HidD_FreePreparsedData(data);
    return valid;
}

static BOOL probe(io4_hid *d, uint8_t *first)
{
    int result = io4_hid_read(d, first, 150);
    if (result != 0) return result == 1;

    /* The normal board streams immediately. Wake a quiet board with the
     * game's timeout and sampling settings; CLEAR would reset coin counters. */
    uint8_t command[IO4_HID_REPORT_SIZE];
    io4_command_report(command, IO4_SET_COMM_TIMEOUT, IO4_COMM_TIMEOUT_VALUE);
    if (!io4_hid_write(d, command, 80)) return FALSE;
    io4_command_report(command, IO4_SET_SAMPLING_COUNT, IO4_SAMPLING_COUNT_VALUE);
    return io4_hid_write(d, command, 80) && io4_hid_read(d, first, 250) == 1;
}

/* Skip obviously unrelated USB interfaces before opening anything. Accept
 * unfamiliar path formats and use the actual HID attributes as the authority. */
static BOOL possible_usb_id(const WCHAR *path)
{
    const WCHAR *p = wcschr(path, L'#');
    if (!p) return TRUE;
    ++p;
    for (;;) {
        size_t n = wcscspn(p, L"&#");
        if (n == 8 && wcsspn(p + 4, L"0123456789abcdefABCDEF") == 4) {
            if ((!_wcsnicmp(p, L"vid_", 4) && _wcsnicmp(p + 4, L"0ca3", 4)) ||
                (!_wcsnicmp(p, L"pid_", 4) && _wcsnicmp(p + 4, L"0021", 4)))
                return FALSE;
        }
        if (p[n] != L'&') return TRUE;
        p += n + 1;
    }
}

static io4_hid *open_candidate(const WCHAR *path, HANDLE stop, uint8_t *first)
{
    if (!possible_usb_id(path)) return NULL;
    for (io4_hid *d = closing; d; d = d->next)
        if (_wcsicmp(path, d->path) == 0) return NULL;

    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    HIDP_CAPS caps;
    if (!has_io4_reports(file, &caps)) {
        CloseHandle(file);
        return NULL;
    }
    size_t path_bytes = (wcslen(path) + 1) * sizeof(*path);
    io4_hid *d = calloc(1, sizeof(*d) + path_bytes +
                        caps.InputReportByteLength + caps.OutputReportByteLength);
    if (!d) {
        CloseHandle(file);
        return NULL;
    }
    d->file = file;
    d->stop = stop;
    memcpy(d->path, path, path_bytes);
    d->input.capacity = caps.InputReportByteLength;
    d->output.capacity = caps.OutputReportByteLength;
    d->input.bytes = (uint8_t *)d->path + path_bytes;
    d->output.bytes = d->input.bytes + d->input.capacity;
    d->input.ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    d->output.ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (d->input.ov.hEvent && d->output.ov.hEvent && probe(d, first))
        return d;
    io4_hid_close(d);
    return NULL;
}

static io4_hid *probe_paths(const WCHAR *paths, HANDLE stop, uint8_t *first)
{
    if (!*paths) return NULL;
    const WCHAR *start = paths;
    /* A candidate can produce its first frame then stall on every open.
     * Resume after it in the new snapshot, wrapping once for a lone board. */
    if (last_connected_path) {
        for (const WCHAR *p = paths; *p; p += wcslen(p) + 1) {
            if (!_wcsicmp(p, last_connected_path)) {
                const WCHAR *next = p + wcslen(p) + 1;
                if (*next) start = next;
                break;
            }
        }
    }
    const WCHAR *p = start;
    do {
        if (stopped(stop)) break;
        io4_hid *d = open_candidate(p, stop, first);
        if (d) {
            free(last_connected_path);
            last_connected_path = _wcsdup(p);
            return d;
        }
        p += wcslen(p) + 1;
        if (!*p) p = paths;
    } while (p != start);
    return NULL;
}

io4_hid *io4_hid_open(HANDLE stop, uint8_t first[IO4_HID_REPORT_SIZE])
{
    reap_closed();
    if (!first || stopped(stop)) return NULL;
    GUID guid;
    HidD_GetHidGuid(&guid);
    const ULONG flags = CM_GET_DEVICE_INTERFACE_LIST_PRESENT;
    /* A device can arrive between the size and list queries. If hotplug keeps
     * changing the size, yield to the worker's normal reconnect interval. */
    for (int attempt = 0; attempt < 3 && !stopped(stop); ++attempt) {
        ULONG chars;
        if (CM_Get_Device_Interface_List_SizeW(&chars, &guid, NULL, flags) != CR_SUCCESS ||
            !chars)
            return NULL;
        WCHAR *paths = calloc((size_t)chars + 1, sizeof(*paths));
        if (!paths) return NULL;
        CONFIGRET cr = CM_Get_Device_Interface_ListW(&guid, NULL, paths, chars, flags);
        io4_hid *result = cr == CR_SUCCESS ? probe_paths(paths, stop, first) : NULL;
        free(paths);
        if (cr != CR_BUFFER_SMALL) return result;
    }
    return NULL;
}
