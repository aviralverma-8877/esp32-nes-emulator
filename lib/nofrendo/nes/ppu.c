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
** nes/ppu.c: Graphics emulation (PPU)
**
*/

#include "nes.h"

/* PPU access */
#define PPU_MEM_READ(x)      (ppu.page[(x) >> PPU_PAGESHIFT][(x)])
#define PPU_MEM_WRITE(x,v)   (ppu.page[(x) >> PPU_PAGESHIFT][(x)] = (v))

/* Background (color 0) and solid sprite pixel flags */
#define BG_TRANS             (0x80)
#define SP_PIXEL             (0x40)
#define BG_CLEAR(V)          ((V) & BG_TRANS)
#define BG_SOLID(V)          (0 == BG_CLEAR(V))
#define SP_CLEAR(V)          (0 == ((V) & SP_PIXEL))

/* Full BG color */
#define FULLBG               (ppu.palette[0] | BG_TRANS)

/* Runtime settings */
#define OPT(n)                (ppu.options[(n)])

#define INLINE static inline __attribute__((__always_inline__))
#define NOINLINE static __attribute__((__noinline__))

static const uint8 mirroring_maps[][4] = {
   [PPU_MIRROR_SCR0] = {0, 0, 0, 0},
   [PPU_MIRROR_SCR1] = {1, 1, 1, 1},
   [PPU_MIRROR_HORI] = {0, 0, 1, 1},
   [PPU_MIRROR_VERT] = {0, 1, 0, 1},
   [PPU_MIRROR_FOUR] = {0, 1, 2, 3},
};

/* The renderer works on four pixels at a time. These accesses may be unaligned,
** which the ESP32 (and x86) handle in hardware for internal RAM. */
typedef uint32 __attribute__((__may_alias__)) pixel4_t;

/* the NES PPU */
static ppu_t ppu;


#ifndef PPU_MEM_READ
INLINE uint8 PPU_MEM_READ(uint32 x)
{
   if (ppu.vreadfunc)
      return ppu.vreadfunc(x, ppu.page[x >> 10][x]);
   else
      return ppu.page[x >> 10][x];
}
#endif

void ppu_setcontext(const ppu_t *src)
{
   MESSAGE_ERROR("%s: Not implemented!\n", __func__);
}

void ppu_getcontext(ppu_t *dest)
{
   MESSAGE_ERROR("%s: Not implemented!\n", __func__);
}

IRAM_ATTR void ppu_setpage(uint32 page, uint8 *location)
{
   if (page >= PPU_PAGECOUNT || location == NULL)
   {
      MESSAGE_ERROR("Invalid PPU page #%d!\n", (int)page);
      return;
   }
   ppu.page[page] = location - (page << PPU_PAGESHIFT);

   /* The cartridge image can be memory-mapped flash, writing to it would crash */
   uint32 mask = 1u << page;
   if (page >= 8)
      mask |= 1u << (page ^ 4);
   if (location >= ppu.rom_start && location < ppu.rom_end)
      ppu.page_readonly |= mask;
   else
      ppu.page_readonly &= ~mask;

   /* Setup mirror if required (8-11 <=> 12-15) */
   if (page >= 12)
      ppu.page[page - 4] = location - ((page - 4) << PPU_PAGESHIFT);
   else if (page >= 8)
      ppu.page[page + 4] = location - ((page + 4) << PPU_PAGESHIFT);
}

uint8 *ppu_getpage(uint32 page)
{
   if (page >= PPU_PAGECOUNT || ppu.page[page] == NULL)
   {
      MESSAGE_ERROR("Invalid PPU page #%d!\n", (int)page);
      return NULL;
   }
   return ppu.page[page] + (page << PPU_PAGESHIFT);
}

void ppu_setnametable(uint8 index, uint8 table)
{
   index &= 3;
   table &= 3;
   ppu.nt_map[index] = table;
   ppu_setpage(8 + index, ppu.nametab + (table * PPU_PAGESIZE));
}

uint8 *ppu_getnametable(uint8 table)
{
   return ppu.nametab + ((table & 3) * PPU_PAGESIZE);
}

void ppu_setmirroring(ppu_mirror_t type)
{
   const uint8 *map = mirroring_maps[type % 5];
   ppu_setnametable(0, map[0]);
   ppu_setnametable(1, map[1]);
   ppu_setnametable(2, map[2]);
   ppu_setnametable(3, map[3]);
}

INLINE void ppu_oamdma(uint8 value)
{
   uint32 cpu_address = (uint32) (value << 8);

   const uint8 *src = cpu_address < 0x2000 ? mem_getpage(cpu_address >> MEM_PAGESHIFT) : NULL;

   if (src)
   {
      /* Plain RAM, no handlers involved */
      size_t head = 256 - ppu.oam_addr;
      src += cpu_address & MEM_PAGEMASK;
      memcpy(ppu.oam + ppu.oam_addr, src, head);
      memcpy(ppu.oam, src + head, 256 - head);
   }
   else
   {
      for (size_t i = 0; i < 256; ++i)
         ppu.oam[ppu.oam_addr++] = mem_getbyte(cpu_address++);
   }
   ppu.obj_dirty = true;

   // This is unlike other emulators or documented behavior. Workaround for something, maybe?
   // cpu_address -= 256;
   // if ((ppu.oam_addr >> 2) & 1) {
   //    for (oam_loc = 4; oam_loc < 8; oam_loc++)
   //       ppu.oam[oam_loc] = mem_getbyte(cpu_address++);
   //    cpu_address += 248;
   //    for (oam_loc = 0; oam_loc < 4; oam_loc++)
   //       ppu.oam[oam_loc] = mem_getbyte(cpu_address++);
   // } else {
   //    for (oam_loc = 0; oam_loc < 8; oam_loc++)
   //       ppu.oam[oam_loc] = mem_getbyte(cpu_address++);
   // }

   /* make the CPU spin for DMA cycles */
   nes6502_burn(513);
}

/* Read from $2000-$2007 */
IRAM_ATTR uint8 ppu_read(uint32 address)
{
   uint8 value;

   /* handle mirrored reads up to $3FFF */
   switch (address & 0x2007)
   {
   case PPU_STAT:
      value = (ppu.stat & 0xE0) | (ppu.latch & 0x1F);

      if (ppu.strikeflag)
      {
         if (nes6502_getcycles() >= ppu.strike_cycle)
            value |= PPU_STATF_STRIKE;
      }

      /* clear both vblank flag and vram address flipflop */
      ppu.stat &= ~PPU_STATF_VBLANK;
      ppu.flipflop = 0;
      break;

   case PPU_VDATA:
      /* buffered VRAM reads */
      value = ppu.latch = ppu.vdata_latch;

      /* VRAM only accessible during VBL */
      if ((ppu.bg_on || ppu.obj_on) && !ppu.vram_accessible)
      {
         ppu.vdata_latch = 0xFF;
         MESSAGE_DEBUG("VRAM read at $%04X, scanline %d\n",
                        ppu.vaddr, nes_getptr()->scanline);
      }
      else
      {
         /* vaddr is 15 bits (fine Y in 12-14) but the bus is only 14 bits wide */
         uint32 addr = ppu.vaddr & 0x3FFF;

         /* Palette reads aren't buffered, the latch gets the nametable underneath */
         if (addr >= 0x3F00)
            value = ppu.latch = (addr & 3) ? ppu.palette[addr & 0x1F] : ppu.palette_bg[(addr >> 2) & 3];

         if (addr >= 0x3000)
            addr -= 0x1000;
         ppu.vdata_latch = PPU_MEM_READ(addr);
      }

      ppu.vaddr += ppu.vaddr_inc;
      ppu.vaddr &= 0x3FFF;
      break;

   case PPU_OAMDATA:
      value = ppu.latch = ppu.oam[ppu.oam_addr] & ((ppu.oam_addr & 3) == 2 ? 0xE3 : 0xFF);
      break;

   case PPU_CTRL0:
   case PPU_CTRL1:
   case PPU_OAMADDR:
   case PPU_SCROLL:
   case PPU_VADDR:
   default:
      value = ppu.latch;
      break;
   }

   return value;
}

/* Write to $2000-$2007 and $4014. noclone: GCC makes a copy for the constants in ppu_reset, that
** would take IRAM too. */
__attribute__((__noinline__, __noclone__)) IRAM_ATTR void ppu_write(uint32 address, uint8 value)
{
   // Special case for the one $4000 address...
   if (address == PPU_OAMDMA) {
      ppu_oamdma(value);
      return;
   }

   /* write goes into ppu latch... */
   ppu.latch = value;

   switch (address & 0x2007)
   {
   case PPU_CTRL0:
      ppu.ctrl0 = value;

      if (ppu.obj_height != ((value & PPU_CTRL0F_OBJ16) ? 16 : 8))
      {
         ppu.obj_height = (value & PPU_CTRL0F_OBJ16) ? 16 : 8;
         ppu.obj_dirty = true;
      }
      ppu.bg_base = (value & PPU_CTRL0F_BGADDR) ? 0x1000 : 0;
      ppu.obj_base = (value & PPU_CTRL0F_OBJADDR) ? 0x1000 : 0;
      ppu.vaddr_inc = (value & PPU_CTRL0F_ADDRINC) ? 32 : 1;
      ppu.nametab_base = (value & PPU_CTRL0F_NAMETAB);

      /* Mask out bits 10 & 11 in the ppu latch */
      ppu.vaddr_latch &= ~0x0C00;
      ppu.vaddr_latch |= ((value & 3) << 10);
      break;

   case PPU_CTRL1:
      ppu.ctrl1 = value;

      ppu.obj_on = (value & PPU_CTRL1F_OBJON) ? true : false;
      ppu.bg_on = (value & PPU_CTRL1F_BGON) ? true : false;
      ppu.left_obj_on = (value & PPU_CTRL1F_OBJMASK) ? true : false;
      ppu.left_bg_on = (value & PPU_CTRL1F_BGMASK) ? true : false;
      break;

   case PPU_OAMADDR:
      ppu.oam_addr = value;
      break;

   case PPU_OAMDATA:
      ppu.oam[ppu.oam_addr++] = value;
      ppu.obj_dirty = true;
      break;

   case PPU_SCROLL:
      if (0 == ppu.flipflop)
      {
         /* Mask out bits 4 - 0 in the ppu latch */
         ppu.vaddr_latch &= ~0x001F;
         ppu.vaddr_latch |= (value >> 3);    /* Tile number */
         ppu.tile_xofs = (value & 7);  /* Tile offset (0-7 pix) */
      }
      else
      {
         /* Mask out bits 14-12 and 9-5 in the ppu latch */
         ppu.vaddr_latch &= ~0x73E0;
         ppu.vaddr_latch |= ((value & 0xF8) << 2);   /* Tile number */
         ppu.vaddr_latch |= ((value & 7) << 12);     /* Tile offset (0-7 pix) */
      }

      ppu.flipflop ^= 1;
      break;

   case PPU_VADDR:
      if (0 == ppu.flipflop)
      {
         /* Mask out bits 15-8 in ppu latch */
         ppu.vaddr_latch &= ~0xFF00;
         ppu.vaddr_latch |= ((value & 0x3F) << 8);
      }
      else
      {
         /* Mask out bits 7-0 in ppu latch */
         ppu.vaddr_latch &= ~0x00FF;
         ppu.vaddr_latch |= value;
         ppu.vaddr = ppu.vaddr_latch;
      }

      ppu.flipflop ^= 1;
      break;

   case PPU_VDATA:
   {
      /* VRAM only accessible during scanlines 241-260 */
      bool blocked = (ppu.bg_on || ppu.obj_on) && !ppu.vram_accessible;
      /* The fine Y bits (12-14) are kept while rendering, it limits the corruption */
      uint32 addr = blocked ? ppu.vaddr : (ppu.vaddr & 0x3FFF);

      if (addr < 0x3F00)
      {
         if (blocked)
         {
            MESSAGE_DEBUG("VRAM write to $%04X, scanline %d\n",
                           ppu.vaddr, nes_getptr()->scanline);
            value = 0xFF; /* corrupt */
         }

         if (!(ppu.page_readonly & (1u << (addr >> PPU_PAGESHIFT))))
            PPU_MEM_WRITE(addr, value);
      }
      else
      {
         value &= 0x3F;

         if (0 == (addr & 3))
            ppu.palette_bg[(addr >> 2) & 3] = value;

         if (0 == (addr & 0x0F))
         {
            for (int i = 0; i < 8; i ++)
               ppu.palette[i << 2] = value | BG_TRANS;
         }
         else if (addr & 3)
         {
            ppu.palette[addr & 0x1F] = value;
         }
         ppu.palette_dirty = true;
      }

      ppu.vaddr += ppu.vaddr_inc;
      ppu.vaddr &= 0x3FFF;
      break;
   }

   default:
      break;
   }
}

void ppu_setopt(ppu_option_t n, int val)
{
   // Some options need special care
   switch (n)
   {
      default:
      break;
   }

   ppu.options[n] = val;
}

int ppu_getopt(ppu_option_t n)
{
   return ppu.options[n];
}

void ppu_setlatchfunc(ppu_latchfunc_t func)
{
   ppu.latchfunc = func;
}

void ppu_setvreadfunc(ppu_vreadfunc_t func)
{
   ppu.vreadfunc = func;
}

/* rendering routines */
INLINE uint32 get_patpix(uint32 tile_addr)
{
   uint32 pat1 = PPU_MEM_READ(tile_addr);
   uint32 pat2 = PPU_MEM_READ(tile_addr + 8);
   return ((pat2 & 0xAA) << 8) | ((pat2 & 0x55) << 1)
        | ((pat1 & 0xAA) << 7) | ((pat1 & 0x55) << 0);
}

INLINE void draw_bgtile(uint8 *surface, uint32 pattern, const uint8 *colors)
{
   *surface++ = colors[(pattern >> 14) & 3];
   *surface++ = colors[(pattern >> 6) & 3];
   *surface++ = colors[(pattern >> 12) & 3];
   *surface++ = colors[(pattern >> 4) & 3];
   *surface++ = colors[(pattern >> 10) & 3];
   *surface++ = colors[(pattern >> 2) & 3];
   *surface++ = colors[(pattern >> 8) & 3];
   *surface   = colors[pattern & 3];
}

/* Each palette becomes four words so that a pixel's color can be selected with
** the two bitplanes A and B (0x00 or 0xFF per pixel):
**    c0 ^ (A & (c0^c1)) ^ (B & (c0^c2)) ^ (A & B & (c0^c1^c2^c3))
*/
NOINLINE __attribute__((optimize("O2"))) void build_palettes(void)
{
   for (int i = 0; i < 8; i++)
   {
      uint32 flags = (i < 4) ? 0 : SP_PIXEL * 0x01010101u;
      uint32 c0 = (i < 4) ? ppu.palette[i << 2] * 0x01010101u : 0;
      uint32 c1 = ppu.palette[(i << 2) + 1] * 0x01010101u | flags;
      uint32 c2 = ppu.palette[(i << 2) + 2] * 0x01010101u | flags;
      uint32 c3 = ppu.palette[(i << 2) + 3] * 0x01010101u | flags;
      ppu.colors[i][0] = c0;
      ppu.colors[i][1] = c0 ^ c1;
      ppu.colors[i][2] = c0 ^ c2;
      ppu.colors[i][3] = c0 ^ c1 ^ c2 ^ c3;
   }
   ppu.palette_dirty = false;
}

INLINE uint32 mix_colors(const uint32 *colors, uint32 a, uint32 b)
{
   return colors[0] ^ (a & colors[1]) ^ (b & colors[2]) ^ (a & b & colors[3]);
}

/* Sprites present on a line, sprite 0 in the most significant bit */
INLINE void add_sprite(uint32 *mask, int sprite_num)
{
   mask[sprite_num >> 5] |= 0x80000000u >> (sprite_num & 31);
}

NOINLINE IRAM_ATTR void build_sprite_lines(void)
{
   const ppu_obj_t *sprite = (const ppu_obj_t *)ppu.oam;

   memset(ppu.obj_lines, 0, NES_SCREEN_HEIGHT * sizeof(*ppu.obj_lines));

   for (int sprite_num = 0; sprite_num < 64; sprite_num++, sprite++)
   {
      int first = sprite->y_loc + 1;
      int last = MIN(first + ppu.obj_height, NES_SCREEN_HEIGHT);
      for (int line = first; line < last; line++)
         add_sprite(ppu.obj_lines[line], sprite_num);
   }
   ppu.obj_dirty = false;
   ppu.obj_builds++;
}

/* Sprites normally change once per frame. This avoids rebuilding all the lines
** over and over if a game keeps touching OAM during the picture. */
NOINLINE void find_sprites(int scanline, uint32 *mask)
{
   for (int sprite_num = 0; sprite_num < 64; sprite_num++)
   {
      int line = scanline - (((ppu_obj_t *)ppu.oam)[sprite_num].y_loc + 1);
      if (line >= 0 && line < ppu.obj_height)
         add_sprite(mask, sprite_num);
   }
}

/* Address of the pattern for the line of the sprite that is on this scanline */
INLINE uint32 get_sprite_addr(const ppu_obj_t *sprite, int scanline)
{
   uint32 y_offset = scanline - (sprite->y_loc + 1);

   if (sprite->attr & OAMF_VFLIP)
      y_offset = ppu.obj_height - 1 - y_offset;

   /* 8x16 even sprites use $0000, odd use $1000 */
   if (16 == ppu.obj_height)
      return ((sprite->tile & 1) << 12) + ((sprite->tile & 0xFE) << 4) + y_offset + (y_offset & 8);

   return ppu.obj_base + (sprite->tile << 4) + y_offset;
}

/* Solid pixels of a background tile on the current line, leftmost in bit 7 */
INLINE uint32 get_bg_solid(uint32 column)
{
   uint32 nametable = 0x2000 + ((ppu.vaddr & 0x0C00) ^ ((column & 0x20) << 5));
   uint32 tile_index = PPU_MEM_READ(nametable + (ppu.vaddr & 0x03E0) + (column & 0x1F));
   uint32 tile_addr = ppu.bg_base + (tile_index << 4) + ((ppu.vaddr >> 12) & 7);
   return PPU_MEM_READ(tile_addr) | PPU_MEM_READ(tile_addr + 8);
}

/* Find where the sprite 0 strike is going to occur (in terms of cpu cycles),
** using the relation that 3 pixels == 1 cpu cycle. This works from VRAM rather
** than from the picture, so that skipped frames behave like the drawn ones.
*/
NOINLINE void check_strike(const ppu_obj_t *sprite, uint32 tile_addr)
{
   uint32 x = sprite->x_loc;
   uint32 hits = PPU_MEM_READ(tile_addr) | PPU_MEM_READ(tile_addr + 8);

   if (!hits || !ppu.bg_on)
      return;

   if (sprite->attr & OAMF_HFLIP)
   {
      hits = ((hits & 0x0F) << 4) | (hits >> 4);
      hits = ((hits & 0x33) << 2) | ((hits >> 2) & 0x33);
      hits = ((hits & 0x55) << 1) | ((hits >> 1) & 0x55);
   }

   /* No strike in the masked left column, nor on the last pixel of the line */
   if (x < 8 && !(ppu.left_bg_on && ppu.left_obj_on))
      hits &= 0xFF >> (8 - x);
   if (x > 247)
      hits &= 0xFF << (x - 247);

   uint32 column = (ppu.vaddr & 0x1F) + ((x + ppu.tile_xofs) >> 3);
   uint32 solid = (get_bg_solid(column) << 8) | get_bg_solid(column + 1);
   hits &= solid >> (8 - ((x + ppu.tile_xofs) & 7));

   if (hits)
   {
      /* 3 pixels per cpu cycle */
      ppu.strike_cycle = nes6502_getcycles() + (__builtin_clz(hits) - 24) / 3;
      ppu.strikeflag = true;
   }
}

/* Draw four pixels of a sprite */
INLINE void draw_obj4(pixel4_t *surface, uint32 a, uint32 b, bool behind, const uint32 *colors)
{
   uint32 solid = a | b;
   if (!solid)
      return;

   uint32 pixels = *surface;

   if (behind)
   {
      /* Only visible over BG_TRANS, but it still hides the sprites that follow */
      uint32 trans = pixels & 0x80808080u;
      uint32 visible = solid & ((trans << 1) - (trans >> 7));
      pixels = (pixels & ~visible) | (mix_colors(colors, a, b) & visible);
      *surface = pixels | (solid & (SP_PIXEL * 0x01010101u));
   }
   else
   {
      uint32 taken = pixels & (SP_PIXEL * 0x01010101u);
      uint32 visible = solid & ~((taken << 2) - (taken >> 6));
      *surface = (pixels & ~visible) | (mix_colors(colors, a, b) & visible);
   }
}

NOINLINE IRAM_ATTR void draw_oamtile(uint8 *surface, uint32 attrib, uint32 tile_addr)
{
   const uint8 *pattern = &PPU_MEM_READ(tile_addr);
   uint32 pat1 = pattern[0];
   uint32 pat2 = pattern[8];
   const uint32 *colors = ppu.colors[4 + (attrib & 3)];
   const uint32 *planes = ppu.planes;
   pixel4_t *dest = (pixel4_t *)surface;

   /* sprite is 100% transparent */
   if (0 == (pat1 | pat2))
      return;

   uint32 left = 4, right = 0;

   if (attrib & OAMF_HFLIP)
   {
      planes = ppu.planes_flip;
      left = 0;
      right = 4;
   }

   uint32 a0 = *ELEMENT4(planes, (pat1 >> left) & 15), b0 = *ELEMENT4(planes, (pat2 >> left) & 15);
   uint32 a1 = *ELEMENT4(planes, (pat1 >> right) & 15), b1 = *ELEMENT4(planes, (pat2 >> right) & 15);

   if (attrib & OAMF_BEHIND)
   {
      draw_obj4(dest + 0, a0, b0, true, colors);
      draw_obj4(dest + 1, a1, b1, true, colors);
   }
   else
   {
      draw_obj4(dest + 0, a0, b0, false, colors);
      draw_obj4(dest + 1, a1, b1, false, colors);
   }
}

/* &p->table[index] for a table of 4-byte elements. The offset of the table goes in the load
** instruction, thus only p has to be in a register. */
#ifdef __XTENSA__
#define PPU_TABLE(p, table, index) \
   ((__typeof__(&(p)->table[0]))(ELEMENT4((const uint32 *)(p), (index)) + offsetof(ppu_t, table) / 4))
#else
#define PPU_TABLE(p, table, index) (&(p)->table[(index)])
#endif

/* Draw one tile of the background, or only run the mapper's latch if draw is false */
INLINE void draw_bgline(const ppu_t *p, pixel4_t *dest, uint32 tile_index, uint32 bg_offset,
                        uint32 c0, uint32 c1, uint32 c2, uint32 c3, bool draw, const ppu_latchfunc_t latchfunc)
{
   /* Handle $FD/$FE magic tile CHR-ROM switching (MMC2/MMC4) */
   if (latchfunc && (tile_index == 0xFD || tile_index == 0xFE))
      latchfunc(ppu.bg_base, tile_index);

   if (!draw)
      return;

   uint32 tile_addr = bg_offset + (tile_index << 4);
   const uint8 *pattern = *PPU_TABLE(p, page, tile_addr >> PPU_PAGESHIFT) + tile_addr;
   uint32 pat1 = pattern[0];
   uint32 pat2 = pattern[8];

   if (pat1 | pat2)
   {
      /* Same as mix_colors() with one operation less */
      uint32 a = *PPU_TABLE(p, planes, pat1 >> 4), b = *PPU_TABLE(p, planes, pat2 >> 4);
      dest[0] = c0 ^ (a & (c1 ^ (b & c3))) ^ (b & c2);
      a = *PPU_TABLE(p, planes, pat1 & 15), b = *PPU_TABLE(p, planes, pat2 & 15);
      dest[1] = c0 ^ (a & (c1 ^ (b & c3))) ^ (b & c2);
   }
   else
   {
      dest[0] = dest[1] = c0;
   }
}

/* Draw the background, or only run the mapper's latch if draw is false */
INLINE void renderbg(uint8 *vidbuf, bool draw, const ppu_latchfunc_t latchfunc)
{
   /* draw a line of transparent background color if bg is disabled */
   if (!ppu.bg_on)
   {
      if (draw)
         memset(vidbuf, FULLBG, NES_SCREEN_WIDTH);
      return;
   }

   /* The loop reaches every table from this one register. The compiler would load the address of
   ** each of them instead if it could see that p is constant, and it would run out of registers. */
   const ppu_t *p = &ppu;
   __asm__("" : "+r"(p));

   pixel4_t *dest = (pixel4_t *)(vidbuf - p->tile_xofs); /* scroll x */
   const pixel4_t *end = dest + 66; /* ppu fetches 33 tiles */
   uint32 x_tile = p->vaddr & 0x1F;
   uint32 refresh_vaddr = 0x2000 + (p->vaddr & 0x0FE0); /* mask out x tile */
   uint32 bg_offset = ((p->vaddr >> 12) & 7) + p->bg_base; /* offset in y tile */
   uint32 attrib_base = (refresh_vaddr & 0x2C00) + 0x3C0 + (((p->vaddr >> 5) & 0x1C) << 1);
   uint32 attrib_row = ((p->vaddr >> 5) & 2) << 1;
   const uint8 *tiles = &PPU_MEM_READ(refresh_vaddr);
   const uint8 *attribs = &PPU_MEM_READ(attrib_base);

   /* Two tiles share the same colors. There can be only one on both ends of the line. */
   while (1)
   {
      uint32 attrib = (attribs[x_tile >> 2] >> (attrib_row + (x_tile & 2))) & 3;
      const uint32 *colors = PPU_TABLE(p, colors[0], attrib * 4);
      uint32 c0 = colors[0], c1 = colors[1], c2 = colors[2], c3 = colors[3];
      const uint8 *tile = tiles + x_tile;

      if (0 == (x_tile & 1))
      {
         draw_bgline(p, dest, *tile++, bg_offset, c0, c1, c2, c3, draw, latchfunc);
         dest += 2;
         x_tile++;
         if (dest == end)
            break;
      }

      draw_bgline(p, dest, *tile, bg_offset, c0, c1, c2, c3, draw, latchfunc);
      dest += 2;
      x_tile++;
      if (dest == end)
         break;

      if (32 == x_tile)       /* check every 32 tiles */
      {
         x_tile = 0;
         refresh_vaddr ^= (1 << 10); /* switch nametable */
         attrib_base ^= (1 << 10);
         tiles = &PPU_MEM_READ(refresh_vaddr);
         attribs = &PPU_MEM_READ(attrib_base);
      }
   }

   /* Blank left hand column if need be */
   if (draw && !ppu.left_bg_on)
   {
      memset(vidbuf, FULLBG, 8);
      ppu.left_bg_counter++;
   }
}

/* This is the hottest function of the PPU, keep what isn't needed out of it */
NOINLINE IRAM_ATTR void ppu_renderbg(uint8 *vidbuf)
{
   renderbg(vidbuf, true, NULL);
}

/* MMC2/MMC4 only, called for skipped frames too */
NOINLINE void ppu_renderbg_latch(uint8 *vidbuf, bool draw)
{
   renderbg(vidbuf, draw, ppu.latchfunc);
}

/* TODO: fetch valid OAM a scanline before, like the Real Thing */
INLINE void ppu_renderoam(uint8 *vidbuf, int scanline, bool draw)
{
   const ppu_obj_t *sprites = (const ppu_obj_t *)ppu.oam;
   uint32 mask[2] = {0, 0};
   uint32 savecol[2];

   /* Sprites are evaluated if any rendering is enabled */
   if (!ppu.obj_on && !ppu.bg_on)
      return;

   if (ppu.obj_dirty && ppu.obj_builds < 4)
      build_sprite_lines();

   if (ppu.obj_dirty)
   {
      find_sprites(scanline, mask);
   }
   else
   {
      mask[0] = ppu.obj_lines[scanline][0];
      mask[1] = ppu.obj_lines[scanline][1];
   }

   if (!(mask[0] | mask[1]))
      return;

   if (ppu.obj_on && (mask[0] >> 31) && !ppu.strikeflag)
      check_strike(sprites, get_sprite_addr(sprites, scanline));

   draw = draw && ppu.obj_on;

   /* Nothing left to find out about this line */
   if (!draw && !ppu.latchfunc && (ppu.stat & PPU_STATF_MAXSPRITE))
      return;

   /* Left column masking enabled, save first 8 pixels to reapply at the end */
   if (draw && !ppu.left_obj_on)
      memcpy(savecol, vidbuf, 8);

   for (int count = 0; mask[0] | mask[1]; count++)
   {
      /* maximum of 8 sprites per scanline */
      if (count == PPU_MAXSPRITE)
      {
         ppu.stat |= PPU_STATF_MAXSPRITE;
         if (!draw || OPT(PPU_LIMIT_SPRITES))
            break;
      }

      int word = mask[0] ? 0 : 1;
      int bit = __builtin_clz(mask[word]);
      mask[word] &= ~(0x80000000u >> bit);

      const ppu_obj_t *sprite = sprites + (word << 5) + bit;

      /* Handle $FD/$FE magic tile CHR-ROM switching (MMC2/MMC4) */
      if (ppu.latchfunc && ppu.obj_on && (sprite->tile == 0xFD || sprite->tile == 0xFE))
         ppu.latchfunc(ppu.obj_base, sprite->tile);

      /* Fetch tile and draw it */
      if (draw)
         draw_oamtile(vidbuf + sprite->x_loc, sprite->attr, get_sprite_addr(sprite, scanline));
   }

   /* Mask left columns if necessary */
   if (draw && !ppu.left_obj_on)
      memcpy(vidbuf, savecol, 8);
}

IRAM_ATTR bool ppu_enabled(void)
{
   return (ppu.bg_on || ppu.obj_on);
}

IRAM_ATTR void ppu_endline(void)
{
   /* modify vram address at end of scanline */
   if (ppu.scanline < 240 && (ppu.bg_on || ppu.obj_on))
   {
      /* check for max 3 bit y tile offset */
      if (7 == (ppu.vaddr >> 12))
      {
         switch ((ppu.vaddr >> 5) & 0x1F)
         {
            case 29:
               ppu.vaddr &= ~0x73E0;   /* clear y tile and offset */
               ppu.vaddr ^= 0x0800;    /* toggle nametable */
               break;
            case 31:
               ppu.vaddr &= ~0x73E0;   /* clear y tile and offset */
               break;
            default:
               ppu.vaddr &= ~0x7000;   /* clear y tile offset */
               ppu.vaddr += 0x20;      /* increment y tile */
         }
      }
      else
      {
         ppu.vaddr += 0x1000;       /* increment tile y offset */
      }
   }
}

IRAM_ATTR void ppu_renderline(uint8 *bmp, int scanline, bool draw_flag)
{
   ppu.scanline = scanline;

   // Draw visible line
   if (scanline < 240)
   {
      /* start scanline - transfer ppu latch into vaddr */
      if (ppu.bg_on || ppu.obj_on)
      {
         if (scanline == 0)
            ppu.vaddr = ppu.vaddr_latch;
         else
            ppu.vaddr = (ppu.vaddr & ~0x041F) | (ppu.vaddr_latch & 0x041F);
      }

      uint8 *vidbuf = NES_SCREEN_GETPTR(bmp, 0, 0); /* ESP32 single row */

      if (draw_flag && ppu.palette_dirty)
         build_palettes();

      if (ppu.latchfunc)
         ppu_renderbg_latch(vidbuf, draw_flag && OPT(PPU_DRAW_BACKGROUND));
      else if (draw_flag && OPT(PPU_DRAW_BACKGROUND))
         ppu_renderbg(vidbuf);

      /* TODO: fetch obj data 1 scanline before */
      ppu_renderoam(vidbuf, scanline, draw_flag && OPT(PPU_DRAW_SPRITES));
   }
   // Vertical Blank
   else if (scanline == 241)
   {
      ppu.stat |= PPU_STATF_VBLANK;
      ppu.vram_accessible = true;
   }
   // End of frame
   else if (scanline == ppu.scanlines - 1)
   {
      ppu.stat &= ~(PPU_STATF_VBLANK | PPU_STATF_MAXSPRITE);
      ppu.obj_builds = 0;
      ppu.strikeflag = false;
      ppu.strike_cycle = (uint32) -1;
      ppu.vram_accessible = false;
      ppu.left_bg_counter = 0;
   }
}

void ppu_reset(void)
{
   memset(ppu.nametab, 0, 0x400 * 4);
   memset(ppu.oam, 0, 0x100);

   /* The cartridge is read only, see ppu_setpage */
   rom_t *cart = nes_getptr()->cart;
   ppu.rom_start = cart ? cart->data_ptr : NULL;
   ppu.rom_end = cart ? cart->data_ptr + cart->data_len : NULL;

   /* Go through the registers so that everything derived from them is set too */
   ppu_write(PPU_CTRL0, 0);
   ppu_write(PPU_CTRL1, 0);
   ppu.obj_dirty = true;
   ppu.palette_dirty = true;
   ppu.obj_builds = 0;
   ppu.strikeflag = false;
   ppu.stat = 0;
   ppu.vdata_latch = 0;
   ppu.flipflop = 0;
   ppu.vaddr = ppu.vaddr_latch = 0x2000;
   ppu.oam_addr = 0;
   ppu.tile_xofs = 0;
   ppu.latch = 0;
   ppu.vram_accessible = true;
   ppu.scanlines = nes_getptr()->scanlines_per_frame;
}

ppu_t *ppu_init(void)
{
   memset(&ppu, 0, sizeof(ppu_t));

   ppu.nametab = malloc(0x400 * 4);
   ppu.obj_lines = malloc(NES_SCREEN_HEIGHT * sizeof(*ppu.obj_lines));
   if (!ppu.nametab || !ppu.obj_lines)
      return NULL; /* nes_init calls ppu_shutdown */

   for (int i = 0; i < 8; i++)
      ppu.palette[i << 2] = BG_TRANS;

   /* Expand 4 pattern bits to 4 pixels, the leftmost pixel is the lowest byte */
   for (int i = 0; i < 16; i++)
   {
      for (int bit = 0; bit < 4; bit++)
      {
         if (i & (8 >> bit))
            ppu.planes[i] |= 0xFFu << (bit * 8);
         if (i & (1 << bit))
            ppu.planes_flip[i] |= 0xFFu << (bit * 8);
      }
   }

   ppu_setopt(PPU_DRAW_BACKGROUND, true);
   ppu_setopt(PPU_DRAW_SPRITES, true);
   ppu_setopt(PPU_LIMIT_SPRITES, true);

   return &ppu;
}

void ppu_shutdown(void)
{
   free(ppu.nametab);
   ppu.nametab = NULL;
   free(ppu.obj_lines);
   ppu.obj_lines = NULL;
}




/*************************************************/
/* TODO: all this stuff should go somewhere else */
/*************************************************/
static void draw_box(uint8 *bmp, int x, int y, int height)
{
   int i;
   uint8 *vid;

   vid = NES_SCREEN_GETPTR(bmp, x, y);

   for (i = 0; i < 10; i++)
      *vid++ = PPU_GUI_GRAY;
   vid += (NES_SCREEN_PITCH - 10);
   for (i = 0; i < height; i++)
   {
      vid[0] = vid[9] = PPU_GUI_GRAY;
      vid += NES_SCREEN_PITCH;
   }
   for (i = 0; i < 10; i++)
      *vid++ = PPU_GUI_GRAY;
}

static void draw_deadsprite(uint8 *bmp, int x, int y, int height)
{
   int i, j, index;
   uint8 *vid;
   uint8 colbuf[8] = { PPU_GUI_BLACK, PPU_GUI_BLACK, PPU_GUI_BLACK, PPU_GUI_BLACK,
                       PPU_GUI_BLACK, PPU_GUI_BLACK, PPU_GUI_BLACK, PPU_GUI_DKGRAY };

   vid = NES_SCREEN_GETPTR(bmp, x, y);

   for (i = 0; i < height; i++)
   {
      index = i;

      if (height == 16)
         index >>= 1;

      for (j = 0; j < 8; j++)
      {
         *(vid + j) = colbuf[index++];
         index &= 7;
      }

      vid += NES_SCREEN_PITCH;
   }
}

static void draw_sprite(uint8 *bmp, int x, int y, uint8 tile_num, uint8 attrib)
{
   int line, height;
   int col_high, tile_addr;
   uint8 *vid;

   vid = NES_SCREEN_GETPTR(bmp, x, y);

   /* Get upper two bits of color */
   col_high = ((attrib & 3) << 2);

   /* 8x16 even sprites use $0000, odd use $1000 */
   height = ppu.obj_height;
   if (16 == height)
      tile_addr = ((tile_num & 1) << 12) | ((tile_num & 0xFE) << 4);
   /* else just use the offset from $2000 */
   else
      tile_addr = ppu.obj_base + (tile_num << 4);

   for (line = 0; line < height; line++)
   {
      if (line == 8)
         tile_addr += 8;

      draw_bgtile(vid, get_patpix(tile_addr), ppu.palette + 16 + col_high);
      //draw_oamtile(vid, attrib, data_ptr[0], data_ptr[8], ppu.palette + 16 + col_high);

      tile_addr++;
      vid += NES_SCREEN_PITCH;
   }
}

void ppu_dumpoam(uint8 *bmp, int x_loc, int y_loc)
{
   int sprite, x_pos, y_pos, height;
   ppu_obj_t *spr_ptr;

   spr_ptr = (ppu_obj_t *) ppu.oam;
   height = ppu.obj_height;

   for (sprite = 0; sprite < 64; sprite++)
   {
      x_pos = ((sprite & 0x0F) << 3) + (sprite & 0x0F) + x_loc;
      if (height == 16)
         y_pos = (sprite & 0xF0) + (sprite >> 4) + y_loc;
      else
         y_pos = ((sprite & 0xF0) >> 1) + (sprite >> 4) + y_loc;

      draw_box(bmp, x_pos, y_pos, height);

      if (spr_ptr->y_loc && spr_ptr->y_loc < 240)
         draw_sprite(bmp, x_pos + 1, y_pos + 1, spr_ptr->tile, spr_ptr->attr);
      else
         draw_deadsprite(bmp, x_pos + 1, y_pos + 1, height);

      spr_ptr++;
   }
}

void ppu_dumpbg(uint8 *bmp, int x_loc, int y_loc)
{
   //
}
