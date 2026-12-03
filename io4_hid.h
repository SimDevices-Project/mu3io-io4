#ifndef IO4_HID_H
#define IO4_HID_H

#include "io4_protocol.h"
#include <windows.h>

typedef struct io4_hid io4_hid;
enum { IO4_HID_REPORT_SIZE = IO4_REPORT_SIZE };

/* All calls belong to one worker. The optional manual-reset stop event is
 * borrowed until close. Open returns the first verified input report. */
io4_hid *io4_hid_open(HANDLE stop_event, uint8_t first[IO4_HID_REPORT_SIZE]);
/* 1 = input, 0 = timeout, -1 = stopped or disconnected. Timeouts are finite. */
int io4_hid_read(io4_hid *device, uint8_t report[IO4_HID_REPORT_SIZE],
                 DWORD timeout_ms);
/* Close the device after a failed write. */
BOOL io4_hid_write(io4_hid *device, const uint8_t report[IO4_HID_REPORT_SIZE],
                   DWORD timeout_ms);
void io4_hid_close(io4_hid *device);
/* At worker shutdown, poll after close until all cancelled I/O has drained
 * and the reconnect position has reset, before releasing the module. */
BOOL io4_hid_idle(void);

#endif
