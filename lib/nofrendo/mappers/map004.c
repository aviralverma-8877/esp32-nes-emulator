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
** map004.c: MMC3 mapper interface
**
*/

#include "nes/nes.h"

static struct
{
    uint8 counter;
    uint8 latch;
    uint8 enabled;
} irq;

static uint8 reg8000;
static uint8 regs[8];
static bool fourscreen;

/* Some variants have both CHR-ROM and a few KB of CHR-RAM, selected by the bank number */
static int variant;


static bool is_chr_ram(uint8 bank)
{
    switch (variant)
    {
    case 74:  return bank == 8 || bank == 9;
    case 119: return bank & 0x40;
    case 191: return bank & 0x80;
    case 192: return bank >= 8 && bank <= 11;
    case 194: return bank <= 1;
    case 195: return bank <= 3;
    default:  return false;
    }
}

static void set_chr(uint32 page, uint8 bank)
{
    if (reg8000 & 0x80)
        page ^= 4;

    if (variant && is_chr_ram(bank))
        mmc_bankchr(1, page << 10, bank & 7, CHR_RAM);
    else
        mmc_bankvrom(1, page << 10, bank);
}

static void update_bank(int reg)
{
    uint8 value = regs[reg];

    switch (reg)
    {
    case 0:
    case 1:
        set_chr(reg * 2 + 0, value & 0xFE);
        set_chr(reg * 2 + 1, value | 1);
        break;

    case 2:
    case 3:
    case 4:
    case 5:
        set_chr(reg + 2, value);
        break;

    case 6:
        mmc_bankrom(8, (reg8000 & 0x40) ? 0xC000 : 0x8000, value);
        break;

    case 7:
        mmc_bankrom(8, 0xA000, value);
        break;
    }
}

static void map_write(uint32 address, uint8 value)
{
    switch (address & 0xE001)
    {
    case 0x8000:
        {
            uint8 changed = reg8000 ^ value;
            reg8000 = value;
            // Changing a mode bit moves the banks immediately
            if (changed & 0x40)
            {
                mmc_bankrom(8, (value & 0x40) ? 0x8000 : 0xC000, -2);
                update_bank(6);
            }
            if (changed & 0x80)
            {
                for (int i = 0; i < 6; i++)
                    update_bank(i);
            }
        }
        break;

    case 0x8001:
        regs[reg8000 & 7] = value;
        update_bank(reg8000 & 7);
        break;

    case 0xA000:
        if (fourscreen)
            ppu_setmirroring(PPU_MIRROR_FOUR);
        else if (value & 1)
            ppu_setmirroring(PPU_MIRROR_HORI);
        else
            ppu_setmirroring(PPU_MIRROR_VERT);
        break;

    case 0xA001:
        /* Save RAM enable / disable */
        /* Messes up Startropics I/II if implemented -- bah */
        break;

    case 0xC000:
        irq.latch = value; //  - 1
        break;

    case 0xC001:
        irq.counter = 0; // Trigger reload
        break;

    case 0xE000:
        irq.enabled = false;
        nes6502_irq_clear(); // Also acknowledges
        break;

    case 0xE001:
        irq.enabled = true;
        break;

    default:
        MESSAGE_DEBUG("map004: unhandled write: address=%p, value=0x%x\n", (void*)address, value);
        break;
    }
}

static void map_hblank(nes_t *nes)
{
    if (nes->scanline > 240)
        return;

    if (!ppu_enabled())
        return;

    if (irq.counter == 0)
        irq.counter = irq.latch;
    else
        irq.counter--;

    if (irq.enabled && irq.counter == 0)
        nes6502_irq();
}

static void map_getstate(uint8 *state)
{
    state[0] = irq.counter;
    state[1] = irq.latch;
    state[2] = irq.enabled;
    state[3] = reg8000;
    memcpy(&state[4], regs, 8);
}

static void map_setstate(uint8 *state)
{
    irq.counter =state[0];
    irq.latch = state[1];
    irq.enabled = state[2];
    memcpy(regs, &state[4], 8);
    reg8000 = state[3];
    for (int i = 0; i < 8; i++)
        update_bank(i);
    mmc_bankrom(8, (reg8000 & 0x40) ? 0x8000 : 0xC000, -2);
}

static void map_init(rom_t *cart)
{
    static const uint8 defaults[8] = {0, 2, 4, 5, 6, 7, 0, 1};

    irq.enabled = irq.counter = irq.latch = 0;
    fourscreen = cart->fourscreen;
    variant = cart->mapper_number == 4 ? 0 : cart->mapper_number;
    reg8000 = 0;
    memcpy(regs, defaults, 8); // Same as what mmc_reset() did

    if (variant)
    {
        for (int i = 0; i < 6; i++)
            update_bank(i);
    }
}


mapintf_t map4_intf =
{
    .number     = 4,
    .name       = "MMC3",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write }
    },
};


mapintf_t map74_intf =
{
    .number     = 74,
    .name       = "MMC3-Alt",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write },
    },
};


mapintf_t map119_intf =
{
    .number     = 119,
    .name       = "MMC3-Alt",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write },
    },
};


mapintf_t map176_intf =
{
    .number     = 176,
    .name       = "MMC3-Alt",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write },
    },
};


mapintf_t map191_intf =
{
    .number     = 191,
    .name       = "MMC3-Alt",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write },
    },
};


mapintf_t map192_intf =
{
    .number     = 192,
    .name       = "MMC3-Alt",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write },
    },
};


mapintf_t map194_intf =
{
    .number     = 194,
    .name       = "MMC3-Alt",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write },
    },
};


mapintf_t map195_intf =
{
    .number     = 195,
    .name       = "MMC3-Alt",
    .init       = map_init,
    .vblank     = NULL,
    .hblank     = map_hblank,
    .get_state  = map_getstate,
    .set_state  = map_setstate,
    .mem_read   = {},
    .mem_write  = {
        { 0x8000, 0xFFFF, map_write },
    },
};
