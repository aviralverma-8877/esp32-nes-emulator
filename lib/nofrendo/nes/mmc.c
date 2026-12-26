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
** nes/mmc.c: Mapper emulation
**
*/

#include "mappers/mappers.h"
#include "nes.h"

static mapper_t mapper;
static rom_t *cart;

/* PRG-ROM/RAM bankswitching */
IRAM_ATTR void mmc_bankprg(unsigned size, unsigned address, int bank, uint8 *base)
{
   // ASSERT(size == 8 || size == 16 || size == 32);
   int banks = 16;
   bool readonly = (base == PRG_ROM);

   // if (base == PRG_ANY)
   //    base = cart->prg_rom_banks ? PRG_ROM : PRG_RAM;

   if (base == PRG_ROM)
   {
      base = cart->prg_rom;
      banks = cart->prg_rom_banks;
   }
   else if (base == PRG_RAM)
   {
      base = cart->prg_ram;
      banks = cart->prg_ram_banks;
   }

   banks /= (size / 8);

   if (bank < 0)
      bank += banks;

   if (base == NULL || banks == 0 || bank < 0) // || bank > banks)
   {
      MESSAGE_DEBUG("MMC: Bogus PRG mapping! Address: $%04X, Size: %dKB, Bank: %d, Banks: %d, Base: %p\n",
         address, size, bank, banks, base);
      return;
   }

   if (bank >= banks) // Division is slow and this can be called hundreds of times per frame
      bank %= banks;
   base += bank * (size * 1024);

   for (size_t i = 0, num = (size * 1024 / MEM_PAGESIZE); i < num; ++i)
   {
      if (readonly)
         mem_setpage_readonly((address >> MEM_PAGESHIFT) + i, &base[i * MEM_PAGESIZE]);
      else
         mem_setpage((address >> MEM_PAGESHIFT) + i, &base[i * MEM_PAGESIZE]);
   }
}

/* CHR-ROM/RAM bankswitching */
IRAM_ATTR void mmc_bankchr(unsigned size, unsigned address, int bank, uint8 *base)
{
   // ASSERT(size == 1 || size == 2 || size == 4 || size == 8);
   int banks = 128;

   if (base == CHR_ANY)
      base = cart->chr_rom_banks ? CHR_ROM : CHR_RAM;

   if (base == CHR_ROM)
   {
      base = cart->chr_rom;
      banks = cart->chr_rom_banks;
   }
   else if (base == CHR_RAM)
   {
      base = cart->chr_ram;
      banks = cart->chr_ram_banks;
   }

   banks *= (8 / size);

   if (bank < 0)
      bank += banks;

   if (base == NULL || banks == 0 || bank < 0) // || bank > banks)
   {
      MESSAGE_DEBUG("MMC: Bogus CHR mapping! Address: $%04X, Size: %dKB, Bank: %d, Banks: %d, Base: %p\n",
         address, size, bank, banks, base);
      return;
   }

   if (bank >= banks) // Division is slow and this can be called hundreds of times per frame
      bank %= banks;
   base += bank * (size * 1024);

   for (size_t i = 0; i < size; ++i)
   {
      ppu_setpage((address >> PPU_PAGESHIFT) + i, &base[i * PPU_PAGESIZE]);
   }
}

/* Mapper initialization routine */
void mmc_reset(void)
{
   /* Switch PRG-RAM into CPU space */
   if (cart->prg_ram_banks > 0)
      mmc_bankprg(8, 0x6000, 0, PRG_RAM);

   /* Switch PRG-ROM into CPU space */
   if (cart->prg_rom_banks > 1)
   {
      mmc_bankprg(16, 0x8000,  0, PRG_ROM);
      mmc_bankprg(16, 0xC000, -1, PRG_ROM);
   }
   else if (cart->prg_rom_banks == 1)
   {
      mmc_bankprg(8, 0xE000,  0, PRG_ROM);
   }

   /* Switch CHR-ROM/RAM into PPU space */
   mmc_bankchr(8, 0x0000, 0, CHR_ANY);

   /* Setup name table mirroring */
   ppu_setmirroring(cart->mirroring);

   /* Clear special callbacks */
   ppu_setlatchfunc(NULL);
   ppu_setvreadfunc(NULL);
   nes_settimer(NULL, 0);
   apu_setext(NULL);

   /* The mapper's init will undo all we've just done, oh well :) */
   if (mapper.init)
      mapper.init(cart);
}

void mmc_shutdown()
{
   //
}

static const mapintf_t *find_mapper(int number, rom_type_t type)
{
   /* Our 20 and 31 are the FDS and the NSF player, they can't work with a regular cartridge */
   if ((number == 20 && type != ROM_TYPE_FDS) || (number == 31 && type != ROM_TYPE_NSF))
      return NULL;

   for (int i = 0; mappers[i]; i++)
   {
      if (mappers[i]->number == number)
         return mappers[i];
   }
   return NULL;
}

mapper_t *mmc_init(rom_t *_cart)
{
   const mapintf_t *found = find_mapper(_cart->mapper_number, _cart->type);

   mapper.number = -1;

   /* The database knows about mappers that we don't. If it has overridden the header with one of
   ** those then the header is our best chance. */
   if (!found && _cart->type == ROM_TYPE_INES)
   {
      const inesheader_t *header = (const inesheader_t *)_cart->data_ptr;
      int number = (header->mapper_hinybble & 0xF0) | (header->rom_type >> 4);
      if (header->reserved2 != 0)
         number &= 0x0F;
      if ((found = find_mapper(number, _cart->type)))
      {
         MESSAGE_WARN("MMC: Unsupported mapper %03d, trying %03d\n", _cart->mapper_number, number);
         _cart->mapper_number = number;
      }
   }

   if (!found)
   {
      MESSAGE_ERROR("MMC: Unsupported mapper %03d\n", _cart->mapper_number);
      return NULL;
   }

   mapper = *found; // Copy
   cart = _cart;

   MESSAGE_INFO("MMC: Mapper %s (iNES %03d)\n", mapper.name, mapper.number);
   MESSAGE_INFO("MMC: PRG-ROM: %d banks\n", cart->prg_rom_banks);
   MESSAGE_INFO("MMC: PRG-RAM: %d banks\n", cart->prg_ram_banks);
   if (cart->chr_rom_banks > 0)
      MESSAGE_INFO("MMC: CHR-ROM: %d banks\n", cart->chr_rom_banks);
   else
      MESSAGE_INFO("MMC: CHR-RAM: %d banks\n", cart->chr_ram_banks);

   return &mapper;
}
