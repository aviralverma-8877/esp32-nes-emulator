/*
** Nofrendo (c) 1998-2000 Matthew Conte (matt@conte.com)
**
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of version 2 of the GNU Library General
** Public License as published by the Free Software Foundation.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
** Library General Public License for more details.  To obtain a
** copy of the GNU Library General Public License, write to the Free
** Software Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
**
** Any permitted reproduction of these routines, in whole or in part,
** must bear this legend.
**
**
** map065.c: Irem H-3001 mapper interface
**
*/

#include "nes/nes.h"

static struct
{
    int counter;
    uint8 low, high;
    bool enabled;
} irq;


static void map_hblank(nes_t *nes)
{
    if (irq.enabled && irq.counter)
    {
        irq.counter -= MIN(irq.counter, nes->cycles_per_scanline);
        if (irq.counter == 0)
            nes6502_irq();
    }
}

static void map_write(uint32 address, uint8 value)
{
    int range = address & 0xF000;
    int reg = address & 7;

    switch (range)
    {
    case 0x8000:
    case 0xA000:
    case 0xC000:
        mmc_bankrom(8, range, value);
        break;

    case 0xB000:
        mmc_bankvrom(1, reg << 10, value);
        break;

    case 0x9000:
        switch (reg)
        {
        case 1:
            ppu_setmirroring((value & 0x80) ? PPU_MIRROR_HORI : PPU_MIRROR_VERT);
            break;

        case 3:
            irq.enabled = value >> 7;
            nes6502_irq_clear();
            break;

        case 4:
            irq.counter = (irq.high << 8) | irq.low;
            nes6502_irq_clear();
            break;

        case 5:
            irq.high = value;
            break;

        case 6:
            irq.low = value;
            break;

        default:
            break;
        }
        break;

    default:
        break;
    }
}

static void map_init(rom_t *cart)
{
    irq.counter = 0;
    irq.enabled = false;
    irq.low = irq.high = 0;
}


mapintf_t map65_intf =
{
    .number     = 65,
    .name       = "Irem H-3001",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = NULL,
    .set_state  = NULL,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write }
    },
};
