#ifndef MU3IO_H
#define MU3IO_H

#include <stdint.h>
#include <windows.h>

__declspec(dllexport) uint16_t mu3_io_get_api_version(void);
__declspec(dllexport) HRESULT mu3_io_init(void);
__declspec(dllexport) HRESULT mu3_io_poll(void);
__declspec(dllexport) void mu3_io_get_opbtns(uint8_t *buttons);
__declspec(dllexport) void mu3_io_get_gamebtns(uint8_t *left, uint8_t *right);
__declspec(dllexport) void mu3_io_get_lever(int16_t *lever);
__declspec(dllexport) HRESULT mu3_io_led_init(void);
__declspec(dllexport) void mu3_io_led_set_colors(uint8_t board, uint8_t *rgb);

#endif
