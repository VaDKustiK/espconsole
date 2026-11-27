#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool nes_core_load(uint8_t *rom, size_t size);
unsigned nes_core_frame_period_us(void);
enum { NES_ZAPPER_ENABLED = 1, NES_ZAPPER_ONSCREEN = 2, NES_ZAPPER_TRIGGER = 4 };
/* Input bytes, least significant first: pad, Zapper flags, aim X, aim Y. */
void nes_core_frame(uint32_t input, uint8_t *pixels);
extern const uint32_t nes_palette[64];

#ifdef __cplusplus
}
#endif
