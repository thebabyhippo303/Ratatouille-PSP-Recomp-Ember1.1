/* Optional SDL3 desktop device feeding Nimbus's PSP input engine. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct OrGamepad OrGamepad;
typedef struct OrButtons {
  uint32_t buttons;
  uint8_t lx, ly;
} OrButtons;
OrGamepad* or_pad_open(void);
OrButtons or_pad_poll(OrGamepad* pad, int focused);
const char* or_pad_name(OrGamepad* pad);
void or_pad_close(OrGamepad* pad);
#ifdef __cplusplus
}
#endif
