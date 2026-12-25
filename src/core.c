#include <nofrendo.h>
static uint8_t row[NES_SCREEN_PITCH];
uint16_t *start_nes(const void *image, size_t len) {
    if (!nes_init(SYS_NES_NTSC, 22050, false, NULL)) return NULL;
    if (nes_insertcart(rom_loadmem((uint8_t *)image, len)) < 0) return NULL;
    nes_setvidbuf(row);
    input_connect(0, NES_JOYPAD);
    uint16_t *palette = nofrendo_buildpalette(NES_PALETTE_NESCLASSIC, 16);
    if (!palette) nes_shutdown();
    return palette;
}
void run_frame(uint8_t buttons, bool draw) {
    input_update(0, buttons);
    nes_emulate(draw);
}

