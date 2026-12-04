#include "io4_hid.h"

#include <cfgmgr32.h>
#include <hidsdi.h>
#include <stdio.h>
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

/* Several HID collections can share one VID/PID. Report the furthest stage
 * reached, along with open errors from sibling collections, once per change. */
enum scan_stage {
    NO_MATCH, ENUM_FAILED, OPEN_FAILED, ATTR_FAILED, PREPARSED_FAILED,
    CAPS_FAILED, SHORT_REPORT, INPUT_ID_FAILED, OUTPUT_ID_FAILED,
    RESOURCE_FAILED, READ_FAILED, WAKE_FAILED, FIRST_TIMEOUT
};
struct scan_result {
    unsigned hid, vidpid;
    DWORD open_error, code;
    enum scan_stage stage;
    USHORT in_size, out_size;
};
static char previous_scan[256];

static void failed(struct scan_result *s, enum scan_stage stage, DWORD code,
                   const HIDP_CAPS *caps)
{
    if (stage < s->stage) return;
    s->stage = stage;
    s->code = code;
    s->in_size = caps ? caps->InputReportByteLength : 0;
    s->out_size = caps ? caps->OutputReportByteLength : 0;
}

static void log_scan(const struct scan_result *s)
{
    static const char *const stages[] = {
        "no matching VID/PID", "enumeration", "open", "attributes", "preparsed data",
        "report caps", "report lengths", "report ID 01", "report ID 10",
        "resource allocation", "first input read", "wake write", "first input timeout"
    };
    char line[sizeof(previous_scan)];
    snprintf(line, sizeof(line), "[mu3io-io4] discovery: hid=%u vidpid=%u open_error=%lu "
             "stage=%s code=0x%08lX in=%u out=%u\n", s->hid, s->vidpid, s->open_error,
             stages[s->stage], s->code, (unsigned)s->in_size, (unsigned)s->out_size);
    if (strcmp(line, previous_scan)) {
        strcpy(previous_scan, line);
        OutputDebugStringA(line);
    }
}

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
    previous_scan[0] = '\0';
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
        if (status == WAIT_TIMEOUT) {
            SetLastError(ERROR_TIMEOUT);
            return 0;
        }
        if (d->stop && status == WAIT_OBJECT_0) {
            SetLastError(ERROR_OPERATION_ABORTED);
            return -1;
        }
        if (status != WAIT_OBJECT_0 + (d->stop != NULL)) return -1;
    }

    DWORD bytes;
    BOOL done = GetOverlappedResult(d->file, &req->ov, &bytes, FALSE);
    req->pending = !done && GetLastError() == ERROR_IO_INCOMPLETE;
    if (!done) return -1;
    if (!bytes || bytes > req->capacity || (write && bytes != req->capacity) ||
        (!write && req->bytes[0] == IO4_INPUT_ID && bytes < IO4_HID_REPORT_SIZE)) {
        SetLastError(ERROR_INVALID_DATA);
        return -1;
    }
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

static NTSTATUS check_output_id(PHIDP_PREPARSED_DATA data, const HIDP_CAPS *caps, char *sample)
{
    NTSTATUS status = HidP_InitializeReportForID(HidP_Output, IO4_OUTPUT_ID, data, sample,
                                                 caps->OutputReportByteLength);
    USHORT count = caps->NumberOutputValueCaps;
    if (status != HIDP_STATUS_REPORT_DOES_NOT_EXIST || !count) return status;

    /* Windows exposes SimGEKI's 63-byte vendor output in its value caps
     * even when InitializeReportForID says the same report does not exist. */
    HIDP_VALUE_CAPS *values = malloc(count * sizeof(*values));
    if (!values) return HIDP_STATUS_INTERNAL_ERROR;
    status = HidP_GetValueCaps(HidP_Output, values, &count, data);
    if (status == HIDP_STATUS_SUCCESS) {
        status = HIDP_STATUS_REPORT_DOES_NOT_EXIST;
        for (USHORT i = 0; i < count; ++i) {
            if (values[i].ReportID == IO4_OUTPUT_ID) {
                status = HIDP_STATUS_SUCCESS;
                break;
            }
        }
    }
    free(values);
    return status;
}

static BOOL has_io4_reports(HANDLE file, HIDP_CAPS *caps, struct scan_result *scan)
{
    PHIDP_PREPARSED_DATA data;
    if (!HidD_GetPreparsedData(file, &data)) {
        failed(scan, PREPARSED_FAILED, GetLastError(), NULL);
        return FALSE;
    }
    BOOL valid = FALSE;
    NTSTATUS status = HidP_GetCaps(data, caps);
    if (status != HIDP_STATUS_SUCCESS) {
        failed(scan, CAPS_FAILED, (DWORD)status, NULL);
    } else if (caps->InputReportByteLength < IO4_HID_REPORT_SIZE ||
               caps->OutputReportByteLength < IO4_HID_REPORT_SIZE) {
        failed(scan, SHORT_REPORT, 0, caps);
    } else {
        /* HIDP_CAPS lengths are collection-wide maxima, including report ID. */
        size_t size = caps->InputReportByteLength > caps->OutputReportByteLength
                    ? caps->InputReportByteLength : caps->OutputReportByteLength;
        char *sample = malloc(size);
        if (!sample) {
            failed(scan, RESOURCE_FAILED, ERROR_OUTOFMEMORY, caps);
        } else {
            status = HidP_InitializeReportForID(HidP_Input, IO4_INPUT_ID, data, sample,
                                                caps->InputReportByteLength);
            if (status != HIDP_STATUS_SUCCESS) {
                failed(scan, INPUT_ID_FAILED, (DWORD)status, caps);
            } else {
                status = check_output_id(data, caps, sample);
                valid = status == HIDP_STATUS_SUCCESS;
                if (!valid) failed(scan, OUTPUT_ID_FAILED, (DWORD)status, caps);
            }
        }
        free(sample);
    }
    HidD_FreePreparsedData(data);
    return valid;
}

static BOOL probe(io4_hid *d, uint8_t *first, struct scan_result *scan,
                  const HIDP_CAPS *caps)
{
    int result = io4_hid_read(d, first, 150);
    if (result < 0) {
        failed(scan, READ_FAILED, GetLastError(), caps);
        return FALSE;
    }
    if (result == 1) return TRUE;

    /* Wake a quiet board with the game's timeout and sampling settings. */
    uint8_t command[IO4_HID_REPORT_SIZE];
    io4_command_report(command, IO4_SET_COMM_TIMEOUT, IO4_COMM_TIMEOUT_VALUE);
    if (!io4_hid_write(d, command, 80)) {
        failed(scan, WAKE_FAILED, GetLastError(), caps);
        return FALSE;
    }
    io4_command_report(command, IO4_SET_SAMPLING_COUNT, IO4_SAMPLING_COUNT_VALUE);
    if (!io4_hid_write(d, command, 80)) {
        failed(scan, WAKE_FAILED, GetLastError(), caps);
        return FALSE;
    }
    result = io4_hid_read(d, first, 250);
    if (result != 1)
        failed(scan, result == 0 ? FIRST_TIMEOUT : READ_FAILED,
               result == 0 ? ERROR_TIMEOUT : GetLastError(), caps);
    return result == 1;
}

/* Skip obviously unrelated USB interfaces before opening anything. Accept
 * unfamiliar path formats and use the actual HID attributes as the authority. */
enum id_hint { UNRELATED, UNKNOWN_ID, MATCHING_ID };
static enum id_hint usb_id_hint(const WCHAR *path)
{
    const WCHAR *p = wcschr(path, L'#');
    if (!p) return UNKNOWN_ID;
    BOOL vid = FALSE, pid = FALSE;
    ++p;
    for (;;) {
        size_t n = wcscspn(p, L"&#");
        if (n == 8 && wcsspn(p + 4, L"0123456789abcdefABCDEF") == 4) {
            if (!_wcsnicmp(p, L"vid_", 4)) {
                if (_wcsnicmp(p + 4, L"0ca3", 4)) return UNRELATED;
                vid = TRUE;
            } else if (!_wcsnicmp(p, L"pid_", 4)) {
                if (_wcsnicmp(p + 4, L"0021", 4)) return UNRELATED;
                pid = TRUE;
            }
        }
        if (p[n] != L'&') return vid && pid ? MATCHING_ID : UNKNOWN_ID;
        p += n + 1;
    }
}

static io4_hid *open_candidate(const WCHAR *path, HANDLE stop, uint8_t *first,
                               struct scan_result *scan)
{
    ++scan->hid;
    enum id_hint hint = usb_id_hint(path);
    if (hint == UNRELATED) return NULL;
    if (hint == MATCHING_ID) ++scan->vidpid;
    for (io4_hid *d = closing; d; d = d->next)
        if (_wcsicmp(path, d->path) == 0) {
            failed(scan, OPEN_FAILED, ERROR_IO_PENDING, NULL);
            return NULL;
        }

    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        if (hint == MATCHING_ID) {
            scan->open_error = GetLastError();
            failed(scan, OPEN_FAILED, scan->open_error, NULL);
        }
        return NULL;
    }
    HIDD_ATTRIBUTES attrs = { .Size = sizeof(attrs) };
    BOOL got_attrs = HidD_GetAttributes(file, &attrs);
    if (!got_attrs || attrs.VendorID != 0x0ca3 || attrs.ProductID != 0x0021) {
        if (hint == MATCHING_ID)
            failed(scan, ATTR_FAILED, got_attrs ? ERROR_INVALID_DATA : GetLastError(), NULL);
        CloseHandle(file);
        return NULL;
    }
    if (hint != MATCHING_ID) ++scan->vidpid;
    HIDP_CAPS caps;
    if (!has_io4_reports(file, &caps, scan)) {
        CloseHandle(file);
        return NULL;
    }
    size_t path_bytes = (wcslen(path) + 1) * sizeof(*path);
    io4_hid *d = calloc(1, sizeof(*d) + path_bytes +
                        caps.InputReportByteLength + caps.OutputReportByteLength);
    if (!d) {
        failed(scan, RESOURCE_FAILED, ERROR_OUTOFMEMORY, &caps);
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
    if (!d->input.ov.hEvent || !d->output.ov.hEvent)
        failed(scan, RESOURCE_FAILED, GetLastError(), &caps);
    else if (probe(d, first, scan, &caps))
        return d;
    io4_hid_close(d);
    return NULL;
}

static io4_hid *probe_paths(const WCHAR *paths, HANDLE stop, uint8_t *first,
                            struct scan_result *scan)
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
        io4_hid *d = open_candidate(p, stop, first, scan);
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
    struct scan_result scan = {0};
    /* A device can arrive between the size and list queries. If hotplug keeps
     * changing the size, yield to the worker's normal reconnect interval. */
    for (int attempt = 0; attempt < 3 && !stopped(stop); ++attempt) {
        ULONG chars;
        CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(&chars, &guid, NULL, flags);
        if (cr != CR_SUCCESS || !chars) {
            if (cr != CR_SUCCESS) failed(&scan, ENUM_FAILED, cr, NULL);
            break;
        }
        WCHAR *paths = calloc((size_t)chars + 1, sizeof(*paths));
        if (!paths) {
            failed(&scan, RESOURCE_FAILED, ERROR_OUTOFMEMORY, NULL);
            break;
        }
        cr = CM_Get_Device_Interface_ListW(&guid, NULL, paths, chars, flags);
        io4_hid *result = cr == CR_SUCCESS ? probe_paths(paths, stop, first, &scan) : NULL;
        free(paths);
        if (result) {
            previous_scan[0] = '\0';
            return result;
        }
        if (cr == CR_SUCCESS) break;
        if (cr != CR_BUFFER_SMALL || attempt == 2) {
            failed(&scan, ENUM_FAILED, cr, NULL);
            break;
        }
    }
    if (!stopped(stop)) log_scan(&scan);
    return NULL;
}
