/* Exercise the production discovery/probe loop with Windows events and fake devices. */
#include "io4_hid.h"
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

enum behavior { WRONG_PID, WRONG_REPORT_ID, ACCESS_DENIED, SILENT, WAKE_ON_SAMPLE, ONE_FRAME, STREAMING };
struct candidate {
    const WCHAR *path;
    enum behavior behavior;
    USHORT input_size, output_size;
    unsigned opens, reads, writes, cancels;
};
static struct candidate candidates[] = {
    {L"\\\\?\\hid#vid_0ca3&pid_ffff#1", WRONG_PID, 64, 64, 0, 0, 0, 0},
    {L"opaque-alias", WRONG_PID, 64, 64, 0, 0, 0, 0},
    {L"\\\\?\\hid#vid_0ca3&pid_0021&mi_04&col02#3", WRONG_REPORT_ID, 64, 64, 0, 0, 0, 0},
    {L"\\\\?\\hid#vid_0ca3&pid_0021&mi_04&col01#4", SILENT, 64, 64, 0, 0, 0, 0},
    {L"\\\\?\\hid#vid_0CA3&pid_0021#5", WAKE_ON_SAMPLE, 64, 64, 0, 0, 0, 0},
    {L"\\\\?\\hid#vid_0ca3&pid_0021&mi_0d&col09#6", STREAMING, 96, 80, 0, 0, 0, 0}
};
static size_t first_candidate;
static struct candidate *current;
static struct candidate *unnamed_output;
static UCHAR value_report_id = 0x10;
static NTSTATUS value_status = HIDP_STATUS_SUCCESS;
static HANDLE file;
static BOOL first_read;
static OVERLAPPED *pending;
static uint8_t *pending_buffer;
static unsigned summaries;
static char last_summary[1024];

static void capture_debug_line(const char *line)
{
    if (!strstr(line, "[mu3io-io4] discovery:")) return;
    size_t length = strcspn(line, "\r\n");
    CHECK(length < sizeof(last_summary) && strspn(line + length, "\r\n") == strlen(line + length));
    memcpy(last_summary, line, length);
    last_summary[length] = 0;
    ++summaries;
}

static ULONG path_chars(void)
{
    ULONG chars = 1;
    for (size_t i = first_candidate; i < ARRAYSIZE(candidates); ++i)
        chars += (ULONG)wcslen(candidates[i].path) + 1;
    return chars;
}

static CONFIGRET list_size(ULONG *chars) { *chars = path_chars(); return CR_SUCCESS; }

static CONFIGRET list_paths(WCHAR *out, ULONG chars)
{
    CHECK(chars >= path_chars());
    for (size_t i = first_candidate; i < ARRAYSIZE(candidates); ++i) {
        size_t count = wcslen(candidates[i].path) + 1;
        memcpy(out, candidates[i].path, count * sizeof(*out));
        out += count;
    }
    *out = 0;
    return CR_SUCCESS;
}

static HANDLE open_path(const WCHAR *path)
{
    CHECK(!pending);
    for (size_t i = first_candidate; i < ARRAYSIZE(candidates); ++i) {
        if (!wcscmp(path, candidates[i].path)) {
            current = &candidates[i];
            ++current->opens;
            if (current->behavior == ACCESS_DENIED) {
                SetLastError(ERROR_ACCESS_DENIED);
                return INVALID_HANDLE_VALUE;
            }
            first_read = TRUE;
            file = CreateEventW(NULL, TRUE, FALSE, NULL);
            CHECK(file);
            return file;
        }
    }
    return INVALID_HANDLE_VALUE;
}

static BOOL attributes(HANDLE h, HIDD_ATTRIBUTES *attrs)
{
    CHECK(h == file && attrs->Size == sizeof(*attrs));
    attrs->VendorID = 0x0ca3;
    attrs->ProductID = current->behavior == WRONG_PID ? 0xffff : 0x0021;
    return TRUE;
}

static NTSTATUS capabilities(HIDP_CAPS *caps)
{
    memset(caps, 0, sizeof(*caps));
    caps->InputReportByteLength = current->input_size;
    caps->OutputReportByteLength = current->output_size;
    caps->NumberOutputValueCaps = current == unnamed_output ? 1 : 0;
    return HIDP_STATUS_SUCCESS;
}

static NTSTATUS initialize_report(HIDP_REPORT_TYPE type, UCHAR id, PHIDP_PREPARSED_DATA data,
                                  PCHAR buffer, ULONG length)
{
    CHECK(data == (PHIDP_PREPARSED_DATA)current && buffer);
    CHECK(type == HidP_Input ? (id == 1 && length == current->input_size) :
          (type == HidP_Output && id == 0x10 && length == current->output_size));
    if (type == HidP_Output && current == unnamed_output)
        return HIDP_STATUS_REPORT_DOES_NOT_EXIST;
    return current->behavior == WRONG_REPORT_ID && type == HidP_Output
        ? HIDP_STATUS_INCOMPATIBLE_REPORT_ID : HIDP_STATUS_SUCCESS;
}

static NTSTATUS output_values(HIDP_REPORT_TYPE type, PHIDP_VALUE_CAPS caps,
                              PUSHORT count, PHIDP_PREPARSED_DATA data)
{
    CHECK(type == HidP_Output && data == (PHIDP_PREPARSED_DATA)unnamed_output && *count >= 1);
    if (value_status != HIDP_STATUS_SUCCESS) return value_status;
    memset(caps, 0, sizeof(*caps));
    caps->ReportID = value_report_id;
    caps->BitSize = 8;
    caps->ReportCount = 63;
    *count = 1;
    return HIDP_STATUS_SUCCESS;
}

static void fill_input(uint8_t *buffer)
{
    memset(buffer, 0, current->input_size);
    buffer[0] = 1;
    buffer[1] = (uint8_t)(current - candidates); /* Identifies the selected board. */
}

static BOOL read_report(HANDLE h, uint8_t *buffer, DWORD size, DWORD *bytes, OVERLAPPED *ov)
{
    CHECK(h == file && size == current->input_size && !pending);
    ++current->reads;
    if (current->behavior == STREAMING || (current->behavior == ONE_FRAME && first_read)) {
        first_read = FALSE;
        fill_input(buffer);
        ov->InternalHigh = *bytes = size;
        return TRUE;
    }
    pending = ov;
    pending_buffer = buffer;
    SetLastError(ERROR_IO_PENDING);
    return FALSE;
}

static BOOL write_report(HANDLE h, const uint8_t *buffer, DWORD size, DWORD *bytes, OVERLAPPED *ov)
{
    CHECK(h == file && size == current->output_size);
    if (current->behavior == STREAMING) {
        CHECK(buffer[0] == 0x10 && buffer[1] == 4 && buffer[63] == 0x51);
        for (DWORD i = 64; i < size; ++i) CHECK(buffer[i] == 0);
        ++current->writes;
        ov->InternalHigh = *bytes = size;
        return TRUE;
    }
    CHECK(pending);
    CHECK(buffer[0] == 0x10 && buffer[1] == current->writes + 1);
    CHECK(current->writes < 2 && buffer[2] == (current->writes ? 6 : 0));
    for (DWORD i = 3; i < size; ++i) CHECK(buffer[i] == 0);
    ++current->writes;
    if (current->behavior == WAKE_ON_SAMPLE && current->writes == 2) {
        fill_input(pending_buffer);
        pending->InternalHigh = current->input_size;
        CHECK(SetEvent(pending->hEvent));
        pending = NULL;
    }
    ov->InternalHigh = *bytes = size;
    return TRUE;
}

static BOOL cancel_pending(HANDLE h)
{
    CHECK(h == file && pending);
    ++current->cancels;
    CHECK(SetEvent(pending->hEvent));
    pending = NULL;
    return TRUE;
}

/* Keep actual event creation, timeouts and close behavior. Only the enumeration,
 * HID descriptors and file transfers use the fixtures above. */
#define HidD_GetHidGuid(guid) memset((guid), 0, sizeof(*(guid)))
#define CM_Get_Device_Interface_List_SizeW(chars, guid, device, flags) ((void)(flags), list_size(chars))
#define CM_Get_Device_Interface_ListW(guid, device, out, chars, flags) list_paths(out, chars)
#define CreateFileW(path, access, share, sa, mode, flags, template) open_path(path)
#define HidD_GetAttributes attributes
#define HidD_GetPreparsedData(handle, data) ((handle) == file && (*(data) = (PHIDP_PREPARSED_DATA)current) != NULL)
#define HidP_GetCaps(data, caps) capabilities(caps)
#define HidP_InitializeReportForID initialize_report
#define HidP_GetValueCaps output_values
#define HidD_FreePreparsedData(data) ((void)(data))
#define ReadFile read_report
#define WriteFile write_report
#define GetOverlappedResult(handle, ov, bytes, wait) ((*(bytes) = (DWORD)(ov)->InternalHigh), TRUE)
#define CancelIoEx(handle, ov) cancel_pending(handle)
#define OutputDebugStringA capture_debug_line
#include "../io4_hid.c"

/* The worker closes a stalled device and calls open again without going idle. */
static void check_reconnect_selection(void)
{
    uint8_t frame[64];
    first_candidate = 3;
    candidates[3].behavior = candidates[4].behavior = ONE_FRAME;
    for (unsigned expected = 3; expected <= 4; ++expected) {
        io4_hid *d = io4_hid_open(NULL, frame);
        CHECK(d && frame[0] == 1 && frame[1] == expected);
        CHECK(io4_hid_read(d, frame, 10) == 0);
        io4_hid_close(d);
    }

    first_candidate = 4; /* The first stalled path vanished from the snapshot. */
    io4_hid *d = io4_hid_open(NULL, frame);
    CHECK(d && frame[1] == 5);
    CHECK(io4_hid_read(d, frame, 10) == 1 && frame[1] == 5);
    io4_hid_close(d);

    first_candidate = 5;
    candidates[5].behavior = ONE_FRAME;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        d = io4_hid_open(NULL, frame);
        CHECK(d && frame[1] == 5); /* A lone board remains eligible on every reconnect. */
        CHECK(io4_hid_read(d, frame, 10) == 0);
        io4_hid_close(d);
    }
    CHECK(io4_hid_idle());
}

static void expect_failed_scan(const char *stage, const char *detail)
{
    uint8_t frame[64];
    unsigned before = summaries;
    CHECK(io4_hid_open(NULL, frame) == NULL);
    CHECK(summaries == before + 1);
    CHECK(strstr(last_summary, stage) && strstr(last_summary, detail));
}

static void check_discovery_logs(void)
{
    uint8_t frame[64];
    first_candidate = ARRAYSIZE(candidates);
    expect_failed_scan("stage=no matching VID/PID", "hid=0");
    CHECK(strstr(last_summary, "vidpid=0"));

    first_candidate = ARRAYSIZE(candidates) - 1;
    struct candidate *only = &candidates[first_candidate];
    const WCHAR *target_path = only->path;
    only->path = candidates[0].path; /* Windows sees HID, but its PID differs. */
    expect_failed_scan("stage=no matching VID/PID", "hid=1");
    CHECK(strstr(last_summary, "vidpid=0"));

    only->path = target_path;
    only->behavior = ACCESS_DENIED;
    expect_failed_scan("stage=open", "open_error=5");
    unsigned before = summaries;
    CHECK(io4_hid_open(NULL, frame) == NULL && summaries == before);
    only->behavior = STREAMING;
    io4_hid *d = io4_hid_open(NULL, frame);
    CHECK(d);
    io4_hid_close(d);
    only->behavior = ACCESS_DENIED;
    expect_failed_scan("stage=open", "open_error=5"); /* Success reset the deduplication. */

    only->behavior = WRONG_REPORT_ID;
    expect_failed_scan("stage=report", "vidpid=1");
    first_candidate--; /* A sibling collection denies access during the same scan. */
    candidates[first_candidate].behavior = ACCESS_DENIED;
    only->behavior = SILENT;
    only->writes = 0;
    expect_failed_scan("stage=first input timeout", "open_error=5");
    CHECK(only->writes == 2 && io4_hid_idle());
}

static void check_unnamed_output(void)
{
    uint8_t first[64];
    first_candidate = 4;
    unnamed_output = &candidates[4];
    unnamed_output->behavior = candidates[5].behavior = STREAMING;
    unsigned writes = unnamed_output->writes;
    unsigned other_opens = candidates[5].opens;
    io4_hid *d = io4_hid_open(NULL, first);
    CHECK(d && first[0] == 1 && first[1] == 4);
    CHECK(unnamed_output->writes == writes && candidates[5].opens == other_opens);
    io4_hid_close(d);
    CHECK(io4_hid_idle());

    unsigned reads = unnamed_output->reads;
    value_report_id = 0x11;
    d = io4_hid_open(NULL, first);
    CHECK(d && first[0] == 1 && first[1] == 5);
    CHECK(unnamed_output->reads == reads && unnamed_output->writes == writes);
    io4_hid_close(d);
    CHECK(io4_hid_idle());

    value_report_id = 0x10;
    value_status = HIDP_STATUS_INVALID_PREPARSED_DATA;
    d = io4_hid_open(NULL, first);
    CHECK(d && first[0] == 1 && first[1] == 5);
    CHECK(unnamed_output->reads == reads && unnamed_output->writes == writes);
    io4_hid_close(d);
    CHECK(io4_hid_idle());

    value_status = HIDP_STATUS_SUCCESS;
    unnamed_output->behavior = WAKE_ON_SAMPLE;
    unnamed_output->writes = 0;
    d = io4_hid_open(NULL, first);
    CHECK(d && first[0] == 1 && first[1] == 4);
    CHECK(unnamed_output->writes == 2); /* Only the normal wake commands reach the board. */
    io4_hid_close(d);
    CHECK(io4_hid_idle());
    unnamed_output = NULL;
}

int main(void)
{
    uint8_t first[64];
    io4_hid *d = io4_hid_open(NULL, first);
    CHECK(d && first[0] == 1 && first[1] == 4);
    CHECK(candidates[0].opens == 0);
    CHECK(candidates[1].opens == 1 && candidates[1].reads == 0);
    CHECK(candidates[2].opens == 1 && candidates[2].reads == 0 && candidates[2].writes == 0);
    CHECK(candidates[3].writes == 2 && candidates[3].cancels == 1);
    CHECK(candidates[4].writes == 2 && candidates[5].opens == 0);
    io4_hid_close(d);
    CHECK(io4_hid_idle());

    first_candidate = 5;
    d = io4_hid_open(NULL, first);
    CHECK(d && first[0] == 1 && first[1] == 5 && candidates[5].writes == 0);
    uint8_t gpio[64] = {0x10, 4};
    gpio[63] = 0x51;
    CHECK(io4_hid_write(d, gpio, 100) && candidates[5].writes == 1);
    io4_hid_close(d);
    CHECK(io4_hid_idle());
    check_reconnect_selection();
    check_discovery_logs();
    check_unnamed_output();
    puts("PASS discovery filters, wakeup, report sizes, reconnect rotation and failure diagnostics");
    return 0;
}
