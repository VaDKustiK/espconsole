#include "nes_core.h"

#include <cstdio>
#include <cstring>
#include "infones/InfoNES.h"
#include "infones/InfoNES_System.h"

static DWORD pad;
static uint8_t *target;
static uint8_t zapper_flags, aim_x, aim_y;
static unsigned light_rows;

// InfoNES stores the priority flag in bit 15 of its scanline.
WORD NesPalette[64];
const uint32_t nes_palette[64] = {
    0xff575757, 0xff681600, 0xff7b0607, 0xff75002a, 0xff590048, 0xff21004e, 0xff00004c, 0xff001138,
    0xff002920, 0xff003200, 0xff003800, 0xff063400, 0xff412d00, 0xff000000, 0xff000000, 0xff000000,
    0xffa5a5a5, 0xffbb4c18, 0xffd63738, 0xffce1f68, 0xffa61c8e, 0xff5c1d99, 0xff1e2a96, 0xff00467a,
    0xff006459, 0xff00732a, 0xff007a0e, 0xff367500, 0xff856903, 0xff000000, 0xff000000, 0xff000000,
    0xffffffff, 0xffffa36d, 0xffff8d8e, 0xffff75c0, 0xffff71e7, 0xffb372f3, 0xff7380f0, 0xff299dd3,
    0xff11bcb0, 0xff16cb80, 0xff3bd362, 0xff8cce4d, 0xffdec157, 0xff414141, 0xff000000, 0xff000000,
    0xffffffff, 0xffffdac4, 0xffffd1d2, 0xffffc7e6, 0xffffc9f8, 0xffe1c6fa, 0xffc7ccf9, 0xffa9d8ed,
    0xffa2e7e2, 0xffa1eacc, 0xffb0edc0, 0xffd1ebb7, 0xfff5e9bf, 0xffb3b3b3, 0xff000000, 0xff000000,
};

bool nes_core_load(uint8_t *rom, size_t size)
{
    if (size < 16 || std::memcmp(rom, "NES\x1a", 4)) return false;
    unsigned prg = rom[4], chr = rom[5];
    unsigned mapper = (rom[6] >> 4) | (rom[7] & 0xf0);
    const bool nes2 = (rom[7] & 12) == 8;
    const unsigned submapper = nes2 ? rom[8] >> 4 : 0;
    const unsigned timing = nes2 ? rom[12] & 3 : rom[9] & 1;
    if (!prg || (rom[7] & 3)) return false;
    if (nes2 && ((rom[8] & 15) || rom[9] || timing == 3)) return false;
    if (!nes2 && (rom[9] & 0xfe)) return false;
    if (submapper && (mapper != 2 || submapper > 2)) return false;
    const size_t offset = 16 + ((rom[6] & 4) ? 512 : 0);
    if (size != offset + prg * 16384u + chr * 8192u) return false;
    switch (mapper) {
    case 0: if (prg > 2 || chr > 1) return false; break;
    case 1: break;
    case 2: if (prg < 2 || chr > 1) return false; break;
    case 3: if (prg > 2 || !chr) return false; break;
    case 4: if (prg < 2 || !chr) return false; break;
    case 7: if (prg < 2 || (prg & 1) || chr) return false; break;
    case 66: if (prg < 2 || (prg & 1) || !chr) return false; break;
    default: return false;
    }
    ROM_PAL = timing == 1;
    ROM_BusConflicts = mapper == 2 && submapper == 2;
    InfoNES_Init();
    for (unsigned i = 0; i < 64; ++i) NesPalette[i] = i;
    std::memset(&NesHeader, 0, sizeof(NesHeader));
    std::memcpy(&NesHeader, rom, 8);  // Normalize verified simple NES 2.0 headers to iNES.
    std::memset(SRAM, 0, SRAM_SIZE);
    if (offset > 16) std::memcpy(SRAM + 0x1000, rom + 16, 512);
    ROM = rom + offset;
    VROM = chr ? ROM + prg * 16384u : nullptr;
    APU_Mute = 1;
    pad = 0;
    zapper_flags = 0;
    light_rows = 0;
    if (InfoNES_Reset() != 0) return false;
    FrameSkip = 1;
    return true;
}

unsigned nes_core_frame_period_us(void)
{
    return ROM_PAL ? 19997 : 16639;
}

void nes_core_frame(uint32_t input, uint8_t *pixels)
{
    pad = input & 255;
    uint8_t flags = input >> 8;
    uint8_t x = input >> 16;
    uint8_t y = input >> 24;
    if (!(flags & NES_ZAPPER_ONSCREEN) || x != aim_x || y != aim_y) light_rows = 0;
    zapper_flags = flags;
    aim_x = x;
    aim_y = y;
    PAD1_Latch = pad;
    target = pixels;
    InfoNES_Cycle();
}

bool ConsoleZapperScanline(unsigned line)
{
    if (light_rows) --light_rows;
    const unsigned aiming = NES_ZAPPER_ENABLED | NES_ZAPPER_ONSCREEN;
    return (zapper_flags & aiming) == aiming && line + 2 >= aim_y && line <= aim_y + 2u;
}

int ConsoleReadZapper()
{
    if (!(zapper_flags & NES_ZAPPER_ENABLED)) return -1;
    // Light is active low, trigger active high. Bit 6 is the controller bus bit.
    return 0x40 | (light_rows ? 0 : 0x08) | ((zapper_flags & NES_ZAPPER_TRIGGER) ? 0x10 : 0);
}

void ConsoleScanline(unsigned line, const WORD *pixels)
{
    const unsigned aiming = NES_ZAPPER_ENABLED | NES_ZAPPER_ONSCREEN;
    if ((zapper_flags & aiming) == aiming && line + 2 >= aim_y && line <= aim_y + 2u) {
        // Approximate the optical sensor with a small area of bright beam pixels.
        const unsigned start = aim_x > 2 ? aim_x - 2 : 0;
        for (unsigned x = start; x < NES_DISP_WIDTH && x <= aim_x + 2u; ++x) {
            uint32_t rgb = nes_palette[pixels[x] & 63];
            unsigned light = 54 * (rgb & 255) + 183 * ((rgb >> 8) & 255) + 19 * ((rgb >> 16) & 255);
            if (light >= 192 * 256) {
                light_rows = 25;
                break;
            }
        }
    }
    if (!target) return;
    for (unsigned x = 0; x < NES_DISP_WIDTH; ++x)
        target[line * NES_DISP_WIDTH + x] = pixels[x] & 63;
}

int InfoNES_Menu() { return -1; }
int InfoNES_ReadRom(const char *) { return -1; }
void InfoNES_ReleaseRom() {}
void InfoNES_LoadFrame() {}
void InfoNES_PadState(DWORD *p1, DWORD *p2, DWORD *system) { *p1 = pad; *p2 = *system = 0; }
void *InfoNES_MemoryCopy(void *dest, const void *src, int size) { return std::memcpy(dest, src, size); }
void *InfoNES_MemorySet(void *dest, int value, int size) { return std::memset(dest, value, size); }
void InfoNES_MessageBox(char *, ...) {}
