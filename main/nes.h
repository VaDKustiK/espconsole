#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define NES_WIDTH 256
#define NES_HEIGHT 240
#define NES_PIXELS (NES_WIDTH * NES_HEIGHT)

esp_err_t nes_init(void);
size_t nes_count(void);
const char *nes_title(size_t index);
void nes_select(int index);
void nes_set_input(uint32_t input);
uint32_t nes_frame_count(void);
int nes_active(void);

// Copies the latest finished frame as little-endian LZ4 block or raw indices.
size_t nes_copy_frame(uint8_t *out, size_t capacity, uint32_t *sequence);
