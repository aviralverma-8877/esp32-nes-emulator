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
** nes/cpu.c: CPU emulation (2A03, 6502-like)
**
*/

#include "nes.h"

/* internal CPU context */
static nes6502_t cpu;

static __attribute__((noinline)) IRAM_ATTR void putbyte_rmw(uint32 address, uint8 value)
{
   if (address >= 0x8000)
   {
      mem_putbyte(address, mem_getbyte(address)); /* ROM still holds the old value */
      if (nes_getptr()->mapper->number == 1)
         return; /* MMC1 ignores the second of two consecutive writes */
   }
   mem_putbyte(address, value);
}

/*
** Performance notes (ESP32):
**  - The Arduino/IDF build uses -fno-jump-tables, which turns a 256-way switch into a tree of
**    compares executed for every single instruction. We use computed gotos and keep the table in
**    DRAM so that dispatching never depends on the flash cache.
**  - Only the common opcodes live in the IRAM interpreter. The undocumented ones and those that
**    games rarely execute are in execute_rare(), in flash. IRAM is shared with Bluetooth and the
**    display and there isn't enough of it for everything.
**  - `ip` points to the current instruction in host memory. Operands are ip[1] and ip[2].
*/

/* The interpreter counts against IRAM. -O3 (used for the rest) makes it bigger, not faster. */
#define EXECUTE_ATTR __attribute__((optimize("O2")))

#define ADD_CYCLES(x) \
{ \
   remaining_cycles -= (x); \
}

/*
** Check to see if an index reg addition overflowed to next page
*/
#define PAGE_CROSS_CHECK(addr, reg) \
{ \
   if ((reg) > (uint8) (addr)) \
      ADD_CYCLES(1); \
}

#define EMPTY_READ(value)  /* empty */

/*
** Memory-related macros
*/

#ifndef IS_BIG_ENDIAN
#define PTR_READWORD(ptr)          (*(const uint16 *)(ptr))
#else
#define PTR_READWORD(ptr)          ((ptr)[1] << 8 | (ptr)[0])
#endif

/* Pages in fastread are plain memory, everything else (I/O, unmapped) goes through mem_getbyte */
#define readbyte(a) ({ \
   uint32 _a = (a); \
   const uint8 *_p = *ELEMENT4(nes_mem.fastread, _a >> MEM_PAGESHIFT); \
   _p ? _p[_a] : mem_getbyte(_a); \
})
#define writebyte(a, v) { \
   uint32 _a = (a); uint8 _v = (v); \
   if (_a < 0x2000) nes_mem.ram[_a & 0x7FF] = _v; else mem_putbyte(_a, _v); \
}
/* Read-modify-write instructions write the old value first, then the new one */
#define writebyte_rmw(a, v) { \
   uint32 _a = (a); uint8 _v = (v); \
   if (_a < 0x2000) nes_mem.ram[_a & 0x7FF] = _v; else putbyte_rmw(_a, _v); \
}
#define readword(a) mem_getword(a)

/* Instruction operands */
#define OPERAND_BYTE()             (ip[1])
#define OPERAND_WORD()             PTR_READWORD(ip + 1)

/* Zero page. Pointers wrap: the high byte of ($FF) comes from $00 */
#define ZP_READBYTE(addr)          (nes_mem.ram[(uint8) (addr)])
#define ZP_WRITEBYTE(addr, value)  (nes_mem.ram[(uint8) (addr)] = (uint8) (value))
#define ZP_READWORD(addr)          (ZP_READBYTE(addr) | ZP_READBYTE((addr) + 1) << 8)

/* Stack push/pull */
#define PUSH(value)                (nes_mem.ram[0x100 + S] = (uint8) (value), S--)
#define PULL()                     (S++, nes_mem.ram[0x100 + S])

/*
** Addressing mode macros
*/

/* Immediate */
#define IMMEDIATE_BYTE(value)      { value = OPERAND_BYTE(); }

/* Absolute */
#define ABSOLUTE_ADDR(address)     { address = OPERAND_WORD(); }
#define ABSOLUTE(address, value)   { ABSOLUTE_ADDR(address); value = readbyte(address); }
#define ABSOLUTE_BYTE(value)       { ABSOLUTE(temp, value); }

/* Absolute indexed X */
#define ABS_IND_X_ADDR(address)    { address = (OPERAND_WORD() + X) & 0xFFFF; }
#define ABS_IND_X(address, value)  { ABS_IND_X_ADDR(address); value = readbyte(address); }
#define ABS_IND_X_BYTE(value)      { ABS_IND_X(temp, value); }
#define ABS_IND_X_BYTE_READ(value) { ABS_IND_X_ADDR(temp); PAGE_CROSS_CHECK(temp, X); value = readbyte(temp); }

/* Absolute indexed Y */
#define ABS_IND_Y_ADDR(address)    { address = (OPERAND_WORD() + Y) & 0xFFFF; }
#define ABS_IND_Y(address, value)  { ABS_IND_Y_ADDR(address); value = readbyte(address); }
#define ABS_IND_Y_BYTE(value)      { ABS_IND_Y(temp, value); }
#define ABS_IND_Y_BYTE_READ(value) { ABS_IND_Y_ADDR(temp); PAGE_CROSS_CHECK(temp, Y); value = readbyte(temp); }

/* Zero-page */
#define ZERO_PAGE_ADDR(address)    { address = OPERAND_BYTE(); }
#define ZERO_PAGE(address, value)  { ZERO_PAGE_ADDR(address); value = ZP_READBYTE(address); }
#define ZERO_PAGE_BYTE(value)      { value = ZP_READBYTE(OPERAND_BYTE()); }

/* Zero-page indexed X */
#define ZP_IND_X_ADDR(address)     { address = OPERAND_BYTE() + X; }
#define ZP_IND_X(address, value)   { ZP_IND_X_ADDR(address); value = ZP_READBYTE(address); }
#define ZP_IND_X_BYTE(value)       { ZP_IND_X(btemp, value); }

/* Zero-page indexed Y */
/* Not really an addressing mode, just for LDx/STx */
#define ZP_IND_Y_ADDR(address)     { address = OPERAND_BYTE() + Y; }
#define ZP_IND_Y_BYTE(value)       { ZP_IND_Y_ADDR(btemp); value = ZP_READBYTE(btemp); }

/* Indexed indirect */
#define INDIR_X_ADDR(address)      { btemp = OPERAND_BYTE() + X; address = ZP_READWORD(btemp); }
#define INDIR_X(address, value)    { INDIR_X_ADDR(address); value = readbyte(address); }
#define INDIR_X_BYTE(value)        { INDIR_X(temp, value); }

/* Indirect indexed */
#define INDIR_Y_ADDR(address)      { btemp = OPERAND_BYTE(); address = (ZP_READWORD(btemp) + Y) & 0xFFFF; }
#define INDIR_Y(address, value)    { INDIR_Y_ADDR(address); value = readbyte(address); }
#define INDIR_Y_BYTE(value)        { INDIR_Y(temp, value); }
#define INDIR_Y_BYTE_READ(value)   { INDIR_Y_ADDR(temp); PAGE_CROSS_CHECK(temp, Y); value = readbyte(temp); }

/*
** flag register helper macros
*/

/* Theory: Z and N flags are set in just about every
** instruction, so we will just store the value in nz_flag
** and mask out the irrelevant data when we need to check
** them (branches, etc).
**    Z is set when (nz_flag & 0xFF) == 0
**    N is set when (nz_flag & 0x180) != 0
** Bit 8 is only needed by BIT and PLP/RTI, where N and Z are unrelated.
** V is stored as zero/non-zero, C is stored as 0/1.
** D and I are rarely used, they stay in place in p_flags.
** B only exists on the stack.
*/

/* Scatter flags to separate variables */
#define SCATTER_FLAGS(value) \
{ \
   uint32 _p = (value); \
   nz_flag = ((_p & N_FLAG) << 1) | (~_p & Z_FLAG); \
   v_flag = _p & V_FLAG; \
   c_flag = _p & C_FLAG; \
   p_flags = _p & (D_FLAG | I_FLAG); \
}

/* Combine flags into flag register */
#define COMBINE_FLAGS() \
( \
   ((nz_flag & 0x180) ? N_FLAG : 0) \
   | (v_flag ? V_FLAG : 0) \
   | R_FLAG \
   | p_flags \
   | ((nz_flag & 0xFF) ? 0 : Z_FLAG) \
   | c_flag \
)

/* Set N and Z flags based on given 8 bit value */
#define SET_NZ_FLAGS(value)     nz_flag = (uint8) (value);

/* For BCC, BCS, BEQ, BMI, BNE, BPL, BVC, BVS. (PC already points to the next instruction) */
#define RELATIVE_BRANCH(condition) \
{ \
   if (condition) \
      goto take_branch; \
   ADD_CYCLES(2); \
}

#define JUMP(address) \
{ \
   PC = readword(address); \
}

/*
** Interrupt macros
*/
#define INT_PROC(vector) \
{ \
   PUSH(PC >> 8); \
   PUSH(PC & 0xFF); \
   PUSH(COMBINE_FLAGS()); \
   p_flags |= I_FLAG; \
   JUMP(vector); \
}

#define PENDING_IRQ_PROC() \
{ \
   if (cpu.int_pending && !(p_flags & I_FLAG) && remaining_cycles > 0) \
      goto pending_irq; \
}

/*
** Instruction macros
*/

/* Warning! NES CPU has no decimal mode, so by default this does no BCD! */
#define ADC(cycles, read_func) \
{ \
   read_func(data); \
   temp = A + data + c_flag; \
   c_flag = (temp >> 8) & 1; \
   v_flag = ((~(A ^ data)) & (A ^ temp) & 0x80); \
   A = (uint8) temp; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define ANC(cycles, read_func) \
{ \
   read_func(data); \
   A &= data; \
   c_flag = A >> 7; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

#define AND(cycles, read_func) \
{ \
   read_func(data); \
   A &= data; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define ANE(cycles, read_func) \
{ \
   read_func(data); \
   A = (A | 0xEE) & X & data; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define ARR(cycles, read_func) \
{ \
   read_func(data); \
   data &= A; \
   A = (data >> 1) | (c_flag << 7); \
   SET_NZ_FLAGS(A); \
   c_flag = (A & 0x40) >> 6; \
   v_flag = ((A >> 6) ^ (A >> 5)) & 1; \
   ADD_CYCLES(cycles); \
}

#define ASL(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   c_flag = data >> 7; \
   data <<= 1; \
   write_func(addr, data); \
   SET_NZ_FLAGS(data); \
   ADD_CYCLES(cycles); \
}

#define ASL_A() \
{ \
   c_flag = A >> 7; \
   A <<= 1; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(2); \
}

/* undocumented */
#define ASR(cycles, read_func) \
{ \
   read_func(data); \
   data &= A; \
   c_flag = data & 1; \
   A = data >> 1; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

#define BCC() \
{ \
   RELATIVE_BRANCH(0 == c_flag); \
}

#define BCS() \
{ \
   RELATIVE_BRANCH(0 != c_flag); \
}

#define BEQ() \
{ \
   RELATIVE_BRANCH(0 == (nz_flag & 0xFF)); \
}

/* bit 7/6 of data move into N/V flags */
#define BIT(cycles, read_func) \
{ \
   read_func(data); \
   v_flag = data & V_FLAG; \
   nz_flag = (data & A) | ((data & N_FLAG) << 1); \
   ADD_CYCLES(cycles); \
}

#define BMI() \
{ \
   RELATIVE_BRANCH(nz_flag & 0x180); \
}

#define BNE() \
{ \
   RELATIVE_BRANCH(0 != (nz_flag & 0xFF)); \
}

#define BPL() \
{ \
   RELATIVE_BRANCH(0 == (nz_flag & 0x180)); \
}

/* Software interrupt type thang */
#define BRK() \
{ \
   PUSH(PC >> 8); \
   PUSH(PC & 0xFF); \
   PUSH(COMBINE_FLAGS() | B_FLAG); \
   p_flags |= I_FLAG; \
   JUMP(IRQ_VECTOR); \
   ADD_CYCLES(7); \
}

#define BVC() \
{ \
   RELATIVE_BRANCH(0 == v_flag); \
}

#define BVS() \
{ \
   RELATIVE_BRANCH(0 != v_flag); \
}

#define CLC() \
{ \
   c_flag = 0; \
   ADD_CYCLES(2); \
}

#define CLD() \
{ \
   p_flags &= ~D_FLAG; \
   ADD_CYCLES(2); \
}

#define CLI() \
{ \
   p_flags &= ~I_FLAG; \
   ADD_CYCLES(2); \
   PENDING_IRQ_PROC(); \
}

#define CLV() \
{ \
   v_flag = 0; \
   ADD_CYCLES(2); \
}

/* C is clear when data > A */
#define _COMPARE(reg, value) \
{ \
   temp = (reg) - (value); \
   c_flag = ((temp & 0x100) >> 8) ^ 1; \
   SET_NZ_FLAGS((uint8) temp); \
}

#define CMP(cycles, read_func) \
{ \
   read_func(data); \
   _COMPARE(A, data); \
   ADD_CYCLES(cycles); \
}

#define CPX(cycles, read_func) \
{ \
   read_func(data); \
   _COMPARE(X, data); \
   ADD_CYCLES(cycles); \
}

#define CPY(cycles, read_func) \
{ \
   read_func(data); \
   _COMPARE(Y, data); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define DCP(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   data--; \
   write_func(addr, data); \
   CMP(cycles, EMPTY_READ); \
}

#define DEC(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   data--; \
   write_func(addr, data); \
   SET_NZ_FLAGS(data); \
   ADD_CYCLES(cycles); \
}

#define DEX() \
{ \
   X--; \
   SET_NZ_FLAGS(X); \
   ADD_CYCLES(2); \
}

#define DEY() \
{ \
   Y--; \
   SET_NZ_FLAGS(Y); \
   ADD_CYCLES(2); \
}

/* undocumented (double-NOP) */
#define DOP(cycles) \
{ \
   ADD_CYCLES(cycles); \
}

#define EOR(cycles, read_func) \
{ \
   read_func(data); \
   A ^= data; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

#define INC(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   data++; \
   write_func(addr, data); \
   SET_NZ_FLAGS(data); \
   ADD_CYCLES(cycles); \
}

#define INX() \
{ \
   X++; \
   SET_NZ_FLAGS(X); \
   ADD_CYCLES(2); \
}

#define INY() \
{ \
   Y++; \
   SET_NZ_FLAGS(Y); \
   ADD_CYCLES(2); \
}

/* undocumented */
#define ISB(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   data++; \
   write_func(addr, data); \
   SBC(cycles, EMPTY_READ); \
}

#define JAM() \
{ \
   PC--; \
   cpu.jammed = true; \
   cpu.int_pending = 0; \
   ADD_CYCLES(2); \
   remaining_cycles = 0;\
}

#define JMP_INDIRECT() \
{ \
   temp = OPERAND_WORD(); \
   /* bug in crossing page boundaries */ \
   if (0xFF == (temp & 0xFF)) \
      PC = (readbyte(temp & 0xFF00) << 8) | readbyte(temp); \
   else \
      JUMP(temp); \
   ADD_CYCLES(5); \
}

#define JMP_ABSOLUTE() \
{ \
   PC = OPERAND_WORD(); \
   ADD_CYCLES(3); \
}

#define JSR() \
{ \
   PC--; /* return address is the last byte of the instruction */ \
   PUSH(PC >> 8); \
   PUSH(PC & 0xFF); \
   PC = OPERAND_WORD(); \
   ADD_CYCLES(6); \
}

/* undocumented */
#define LAS(cycles, read_func) \
{ \
   read_func(data); \
   A = X = S = (S & data); \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define LAX(cycles, read_func) \
{ \
   read_func(A); \
   X = A; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

#define LDA(cycles, read_func) \
{ \
   read_func(A); \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

#define LDX(cycles, read_func) \
{ \
   read_func(X); \
   SET_NZ_FLAGS(X);\
   ADD_CYCLES(cycles); \
}

#define LDY(cycles, read_func) \
{ \
   read_func(Y); \
   SET_NZ_FLAGS(Y);\
   ADD_CYCLES(cycles); \
}

#define LSR(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   c_flag = data & 1; \
   data >>= 1; \
   write_func(addr, data); \
   SET_NZ_FLAGS(data); \
   ADD_CYCLES(cycles); \
}

#define LSR_A() \
{ \
   c_flag = A & 1; \
   A >>= 1; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(2); \
}

/* undocumented */
#define LXA(cycles, read_func) \
{ \
   read_func(data); \
   A = X = data; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

#define NOP() \
{ \
   ADD_CYCLES(2); \
}

#define ORA(cycles, read_func) \
{ \
   read_func(data); \
   A |= data; \
   SET_NZ_FLAGS(A);\
   ADD_CYCLES(cycles); \
}

#define PHA() \
{ \
   PUSH(A); \
   ADD_CYCLES(3); \
}

#define PHP() \
{ \
   /* B flag is pushed on stack as well */ \
   PUSH(COMBINE_FLAGS() | B_FLAG); \
   ADD_CYCLES(3); \
}

#define PLA() \
{ \
   A = PULL(); \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(4); \
}

#define PLP() \
{ \
   btemp = PULL(); \
   SCATTER_FLAGS(btemp); \
   ADD_CYCLES(4); \
}

/* undocumented */
#define RLA(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   btemp = c_flag; \
   c_flag = data >> 7; \
   data = (data << 1) | btemp; \
   write_func(addr, data); \
   A &= data; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

/* 9-bit rotation (carry flag used for rollover) */
#define ROL(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   btemp = c_flag; \
   c_flag = data >> 7; \
   data = (data << 1) | btemp; \
   write_func(addr, data); \
   SET_NZ_FLAGS(data); \
   ADD_CYCLES(cycles); \
}

#define ROL_A() \
{ \
   btemp = c_flag; \
   c_flag = A >> 7; \
   A = (A << 1) | btemp; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(2); \
}

#define ROR(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   btemp = c_flag << 7; \
   c_flag = data & 1; \
   data = (data >> 1) | btemp; \
   write_func(addr, data); \
   SET_NZ_FLAGS(data); \
   ADD_CYCLES(cycles); \
}

#define ROR_A() \
{ \
   btemp = c_flag << 7; \
   c_flag = A & 1; \
   A = (A >> 1) | btemp; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(2); \
}

/* undocumented */
#define RRA(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   btemp = c_flag << 7; \
   c_flag = data & 1; \
   data = (data >> 1) | btemp; \
   write_func(addr, data); \
   ADC(cycles, EMPTY_READ); \
}

#define RTI() \
{ \
   btemp = PULL(); \
   SCATTER_FLAGS(btemp); \
   PC = PULL(); \
   PC |= PULL() << 8; \
   ADD_CYCLES(6); \
   PENDING_IRQ_PROC(); \
}

#define RTS() \
{ \
   PC = PULL(); \
   PC = (PC | (PULL() << 8)) + 1; \
   ADD_CYCLES(6); \
}

/* undocumented */
#define SAX(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   data = A & X; \
   write_func(addr, data); \
   ADD_CYCLES(cycles); \
}

/* Warning! NES CPU has no decimal mode, so by default this does no BCD! */
#define SBC(cycles, read_func) \
{ \
   read_func(data); \
   temp = A - data - (c_flag ^ 1); \
   v_flag = (A ^ data) & (A ^ temp) & 0x80; \
   c_flag = ((temp >> 8) & 1) ^ 1; \
   A = (uint8) temp; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define SBX(cycles, read_func) \
{ \
   read_func(data); \
   temp = (A & X) - data; \
   c_flag = ((temp >> 8) & 1) ^ 1; \
   X = temp & 0xFF; \
   SET_NZ_FLAGS(X); \
   ADD_CYCLES(cycles); \
}

#define SEC() \
{ \
   c_flag = 1; \
   ADD_CYCLES(2); \
}

#define SED() \
{ \
   p_flags |= D_FLAG; \
   ADD_CYCLES(2); \
}

#define SEI() \
{ \
   p_flags |= I_FLAG; \
   ADD_CYCLES(2); \
}

/* undocumented */
#define SHA(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   data = A & X & ((uint8) ((addr >> 8) + 1)); \
   write_func(addr, data); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define SHS(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   S = A & X; \
   data = S & ((uint8) ((addr >> 8) + 1)); \
   write_func(addr, data); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define SHX(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   /* the high byte used is that of the unindexed address, and it is corrupted on a page cross */ \
   temp = (addr - Y) & 0xFFFF; \
   data = X & ((uint8) ((temp >> 8) + 1)); \
   if ((temp ^ addr) & 0xFF00) \
      addr = (data << 8) | (addr & 0xFF); \
   write_func(addr, data); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define SHY(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   /* the high byte used is that of the unindexed address, and it is corrupted on a page cross */ \
   temp = (addr - X) & 0xFFFF; \
   data = Y & ((uint8) ((temp >> 8) + 1)); \
   if ((temp ^ addr) & 0xFF00) \
      addr = (data << 8) | (addr & 0xFF); \
   write_func(addr, data); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define SLO(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   c_flag = data >> 7; \
   data <<= 1; \
   write_func(addr, data); \
   A |= data; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

/* undocumented */
#define SRE(cycles, read_func, write_func, addr) \
{ \
   read_func(addr, data); \
   c_flag = data & 1; \
   data >>= 1; \
   write_func(addr, data); \
   A ^= data; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(cycles); \
}

#define STA(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   write_func(addr, A); \
   ADD_CYCLES(cycles); \
}

#define STX(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   write_func(addr, X); \
   ADD_CYCLES(cycles); \
}

#define STY(cycles, read_func, write_func, addr) \
{ \
   read_func(addr); \
   write_func(addr, Y); \
   ADD_CYCLES(cycles); \
}

#define TAX() \
{ \
   X = A; \
   SET_NZ_FLAGS(X);\
   ADD_CYCLES(2); \
}

#define TAY() \
{ \
   Y = A; \
   SET_NZ_FLAGS(Y);\
   ADD_CYCLES(2); \
}

/* undocumented (triple-NOP) */
#define TOP() \
{ \
   ADD_CYCLES(4); \
}

#define TSX() \
{ \
   X = S; \
   SET_NZ_FLAGS(X);\
   ADD_CYCLES(2); \
}

#define TXA() \
{ \
   A = X; \
   SET_NZ_FLAGS(A);\
   ADD_CYCLES(2); \
}

#define TXS() \
{ \
   S = X; \
   ADD_CYCLES(2); \
}

#define TYA() \
{ \
   A = Y; \
   SET_NZ_FLAGS(A); \
   ADD_CYCLES(2); \
}

#define DECLARE_LOCAL_REGS() \
   uint32 PC; \
   uint8 A, X, Y, S; \
   uint32 nz_flag, v_flag, c_flag, p_flags;

#define GET_GLOBAL_REGS() \
{ \
   PC = cpu.pc_reg; \
   A = cpu.a_reg; \
   X = cpu.x_reg; \
   Y = cpu.y_reg; \
   SCATTER_FLAGS(cpu.p_reg); \
   S = cpu.s_reg; \
}

#define STORE_LOCAL_REGS() \
{ \
   cpu.pc_reg = PC; \
   cpu.a_reg = A; \
   cpu.x_reg = X; \
   cpu.y_reg = Y; \
   cpu.p_reg = COMBINE_FLAGS(); \
   cpu.s_reg = S; \
}

/* End of macros */


/* set the current context */
void nes6502_setcontext(const nes6502_t *src)
{
   MESSAGE_ERROR("%s: Not implemented!\n", __func__);
}

/* get the current context */
void nes6502_getcontext(nes6502_t *context)
{
   MESSAGE_ERROR("%s: Not implemented!\n", __func__);
}

/* get number of elapsed cycles */
IRAM_ATTR uint32 nes6502_getcycles()
{
   return cpu.total_cycles;
}

/* Fetch an instruction that isn't in plain memory or that might cross a page */
static __attribute__((noinline)) const uint8 *fetch_slow(uint32 PC)
{
   static uint8 buffer[4];
   uint32 opcode = mem_getbyte(PC & 0xFFFF);

   buffer[0] = opcode;

   /* Don't touch more than the instruction really uses, reads might have side effects */
   if ((opcode & 0x0F) == 0x08 || (opcode & 0x0F) == 0x0A || opcode == 0x40 || opcode == 0x60)
      return buffer;
   buffer[1] = mem_getbyte((PC + 1) & 0xFFFF);
   if ((opcode & 0x0F) >= 0x0C || (opcode & 0x1D) == 0x19 || opcode == 0x20)
      buffer[2] = mem_getbyte((PC + 2) & 0xFFFF);

   return buffer;
}

#define OPCODE(xx, len, x...)  case xx: PC += len; x; break;

/* Undocumented and rarely used instructions, we keep them out of IRAM.
** Registers are passed through the global context. Returns the remaining cycles. */
static __attribute__((noinline)) long execute_rare(const uint8 *ip, long remaining_cycles)
{
   uint32 temp, addr; /* for macros */
   uint8 btemp, baddr; /* for macros */
   uint8 data;

   DECLARE_LOCAL_REGS();
   GET_GLOBAL_REGS();

   switch (ip[0])
   {
      OPCODE(0x00, 2, BRK());                                 /* BRK */
      OPCODE(0x01, 2, ORA(6, INDIR_X_BYTE));                  /* ORA ($nn,X) */
      OPCODE(0x08, 1, PHP());                                 /* PHP */
      OPCODE(0x0E, 3, ASL(6, ABSOLUTE, writebyte_rmw, addr));     /* ASL $nnnn */
      OPCODE(0x11, 2, ORA(5, INDIR_Y_BYTE_READ));             /* ORA ($nn),Y */
      OPCODE(0x16, 2, ASL(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* ASL $nn,X */
      OPCODE(0x19, 3, ORA(4, ABS_IND_Y_BYTE_READ));           /* ORA $nnnn,Y */
      OPCODE(0x1D, 3, ORA(4, ABS_IND_X_BYTE_READ));           /* ORA $nnnn,X */
      OPCODE(0x1E, 3, ASL(7, ABS_IND_X, writebyte_rmw, addr));    /* ASL $nnnn,X */
      OPCODE(0x21, 2, AND(6, INDIR_X_BYTE));                  /* AND ($nn,X) */
      OPCODE(0x28, 1, PLP());                                 /* PLP */
      OPCODE(0x2E, 3, ROL(6, ABSOLUTE, writebyte_rmw, addr));     /* ROL $nnnn */
      OPCODE(0x31, 2, AND(5, INDIR_Y_BYTE_READ));             /* AND ($nn),Y */
      OPCODE(0x36, 2, ROL(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* ROL $nn,X */
      OPCODE(0x39, 3, AND(4, ABS_IND_Y_BYTE_READ));           /* AND $nnnn,Y */
      OPCODE(0x3D, 3, AND(4, ABS_IND_X_BYTE_READ));           /* AND $nnnn,X */
      OPCODE(0x3E, 3, ROL(7, ABS_IND_X, writebyte_rmw, addr));    /* ROL $nnnn,X */
      OPCODE(0x40, 1, RTI());                                 /* RTI */
      OPCODE(0x41, 2, EOR(6, INDIR_X_BYTE));                  /* EOR ($nn,X) */
      OPCODE(0x4E, 3, LSR(6, ABSOLUTE, writebyte_rmw, addr));     /* LSR $nnnn */
      OPCODE(0x51, 2, EOR(5, INDIR_Y_BYTE_READ));             /* EOR ($nn),Y */
      OPCODE(0x56, 2, LSR(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* LSR $nn,X */
      OPCODE(0x58, 1, CLI());                                 /* CLI */
      OPCODE(0x59, 3, EOR(4, ABS_IND_Y_BYTE_READ));           /* EOR $nnnn,Y */
      OPCODE(0x5D, 3, EOR(4, ABS_IND_X_BYTE_READ));           /* EOR $nnnn,X */
      OPCODE(0x5E, 3, LSR(7, ABS_IND_X, writebyte_rmw, addr));    /* LSR $nnnn,X */
      OPCODE(0x61, 2, ADC(6, INDIR_X_BYTE));                  /* ADC ($nn,X) */
      OPCODE(0x6C, 3, JMP_INDIRECT());                        /* JMP ($nnnn) */
      OPCODE(0x6E, 3, ROR(6, ABSOLUTE, writebyte_rmw, addr));     /* ROR $nnnn */
      OPCODE(0x71, 2, ADC(5, INDIR_Y_BYTE_READ));             /* ADC ($nn),Y */
      OPCODE(0x76, 2, ROR(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* ROR $nn,X */
      OPCODE(0x7E, 3, ROR(7, ABS_IND_X, writebyte_rmw, addr));    /* ROR $nnnn,X */
      OPCODE(0x81, 2, STA(6, INDIR_X_ADDR, writebyte, addr)); /* STA ($nn,X) */
      OPCODE(0x96, 2, STX(4, ZP_IND_Y_ADDR, ZP_WRITEBYTE, baddr));/* STX $nn,Y */
      OPCODE(0x9A, 1, TXS());                                 /* TXS */
      OPCODE(0xA1, 2, LDA(6, INDIR_X_BYTE));                  /* LDA ($nn,X) */
      OPCODE(0xB8, 1, CLV());                                 /* CLV */
      OPCODE(0xBA, 1, TSX());                                 /* TSX */
      OPCODE(0xBE, 3, LDX(4, ABS_IND_Y_BYTE_READ));           /* LDX $nnnn,Y */
      OPCODE(0xC1, 2, CMP(6, INDIR_X_BYTE));                  /* CMP ($nn,X) */
      OPCODE(0xCC, 3, CPY(4, ABSOLUTE_BYTE));                 /* CPY $nnnn */
      OPCODE(0xD1, 2, CMP(5, INDIR_Y_BYTE_READ));             /* CMP ($nn),Y */
      OPCODE(0xD8, 1, CLD());                                 /* CLD */
      OPCODE(0xD9, 3, CMP(4, ABS_IND_Y_BYTE_READ));           /* CMP $nnnn,Y */
      OPCODE(0xDD, 3, CMP(4, ABS_IND_X_BYTE_READ));           /* CMP $nnnn,X */
      OPCODE(0xDE, 3, DEC(7, ABS_IND_X, writebyte_rmw, addr));    /* DEC $nnnn,X */
      OPCODE(0xE1, 2, SBC(6, INDIR_X_BYTE));                  /* SBC ($nn,X) */
      OPCODE(0xEC, 3, CPX(4, ABSOLUTE_BYTE));                 /* CPX $nnnn */
      OPCODE(0xF1, 2, SBC(5, INDIR_Y_BYTE_READ));             /* SBC ($nn),Y */
      OPCODE(0xF8, 1, SED());                                 /* SED */
      OPCODE(0xFD, 3, SBC(4, ABS_IND_X_BYTE_READ));           /* SBC $nnnn,X */
      OPCODE(0xFE, 3, INC(7, ABS_IND_X, writebyte_rmw, addr));    /* INC $nnnn,X */

      /* Undocumented */
      OPCODE(0x02, 1, JAM());                                 /* JAM */
      OPCODE(0x03, 2, SLO(8, INDIR_X, writebyte_rmw, addr));      /* SLO ($nn,X) */
      OPCODE(0x04, 2, DOP(3));                                /* NOP $nn */
      OPCODE(0x07, 2, SLO(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* SLO $nn */
      OPCODE(0x0B, 2, ANC(2, IMMEDIATE_BYTE));                /* ANC #$nn */
      OPCODE(0x0C, 3, TOP());                                 /* NOP $nnnn */
      OPCODE(0x0F, 3, SLO(6, ABSOLUTE, writebyte_rmw, addr));     /* SLO $nnnn */
      OPCODE(0x12, 1, JAM());                                 /* JAM */
      OPCODE(0x13, 2, SLO(8, INDIR_Y, writebyte_rmw, addr));      /* SLO ($nn),Y */
      OPCODE(0x14, 2, DOP(4));                                /* NOP $nn,X */
      OPCODE(0x17, 2, SLO(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* SLO $nn,X */
      OPCODE(0x1A, 1, NOP());                                 /* NOP */
      OPCODE(0x1B, 3, SLO(7, ABS_IND_Y, writebyte_rmw, addr));    /* SLO $nnnn,Y */
      OPCODE(0x1C, 3, TOP());                                 /* NOP $nnnn,X */
      OPCODE(0x1F, 3, SLO(7, ABS_IND_X, writebyte_rmw, addr));    /* SLO $nnnn,X */
      OPCODE(0x22, 1, JAM());                                 /* JAM */
      OPCODE(0x23, 2, RLA(8, INDIR_X, writebyte_rmw, addr));      /* RLA ($nn,X) */
      OPCODE(0x27, 2, RLA(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* RLA $nn */
      OPCODE(0x2B, 2, ANC(2, IMMEDIATE_BYTE));                /* ANC #$nn */
      OPCODE(0x2F, 3, RLA(6, ABSOLUTE, writebyte_rmw, addr));     /* RLA $nnnn */
      OPCODE(0x32, 1, JAM());                                 /* JAM */
      OPCODE(0x33, 2, RLA(8, INDIR_Y, writebyte_rmw, addr));      /* RLA ($nn),Y */
      OPCODE(0x34, 2, DOP(4));                                /* NOP */
      OPCODE(0x37, 2, RLA(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* RLA $nn,X */
      OPCODE(0x3A, 1, NOP());                                 /* NOP */
      OPCODE(0x3B, 3, RLA(7, ABS_IND_Y, writebyte_rmw, addr));    /* RLA $nnnn,Y */
      OPCODE(0x3C, 3, TOP());                                 /* NOP $nnnn,X */
      OPCODE(0x3F, 3, RLA(7, ABS_IND_X, writebyte_rmw, addr));    /* RLA $nnnn,X */
      OPCODE(0x42, 1, JAM());                                 /* JAM */
      OPCODE(0x43, 2, SRE(8, INDIR_X, writebyte_rmw, addr));      /* SRE ($nn,X) */
      OPCODE(0x44, 2, DOP(3));                                /* NOP $nn */
      OPCODE(0x47, 2, SRE(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* SRE $nn */
      OPCODE(0x4B, 2, ASR(2, IMMEDIATE_BYTE));                /* ASR #$nn */
      OPCODE(0x4F, 3, SRE(6, ABSOLUTE, writebyte_rmw, addr));     /* SRE $nnnn */
      OPCODE(0x52, 1, JAM());                                 /* JAM */
      OPCODE(0x53, 2, SRE(8, INDIR_Y, writebyte_rmw, addr));      /* SRE ($nn),Y */
      OPCODE(0x54, 2, DOP(4));                                /* NOP $nn,X */
      OPCODE(0x57, 2, SRE(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* SRE $nn,X */
      OPCODE(0x5A, 1, NOP());                                 /* NOP */
      OPCODE(0x5B, 3, SRE(7, ABS_IND_Y, writebyte_rmw, addr));    /* SRE $nnnn,Y */
      OPCODE(0x5C, 3, TOP());                                 /* NOP $nnnn,X */
      OPCODE(0x5F, 3, SRE(7, ABS_IND_X, writebyte_rmw, addr));    /* SRE $nnnn,X */
      OPCODE(0x62, 1, JAM());                                 /* JAM */
      OPCODE(0x63, 2, RRA(8, INDIR_X, writebyte_rmw, addr));      /* RRA ($nn,X) */
      OPCODE(0x64, 2, DOP(3));                                /* NOP $nn */
      OPCODE(0x67, 2, RRA(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* RRA $nn */
      OPCODE(0x6B, 2, ARR(2, IMMEDIATE_BYTE));                /* ARR #$nn */
      OPCODE(0x6F, 3, RRA(6, ABSOLUTE, writebyte_rmw, addr));     /* RRA $nnnn */
      OPCODE(0x72, 1, JAM());                                 /* JAM */
      OPCODE(0x73, 2, RRA(8, INDIR_Y, writebyte_rmw, addr));      /* RRA ($nn),Y */
      OPCODE(0x74, 2, DOP(4));                                /* NOP $nn,X */
      OPCODE(0x77, 2, RRA(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* RRA $nn,X */
      OPCODE(0x7A, 1, NOP());                                 /* NOP */
      OPCODE(0x7B, 3, RRA(7, ABS_IND_Y, writebyte_rmw, addr));    /* RRA $nnnn,Y */
      OPCODE(0x7C, 3, TOP());                                 /* NOP $nnnn,X */
      OPCODE(0x7F, 3, RRA(7, ABS_IND_X, writebyte_rmw, addr));    /* RRA $nnnn,X */
      OPCODE(0x80, 2, DOP(2));                                /* NOP #$nn */
      OPCODE(0x82, 2, DOP(2));                                /* NOP #$nn */
      OPCODE(0x83, 2, SAX(6, INDIR_X_ADDR, writebyte, addr)); /* SAX ($nn,X) */
      OPCODE(0x87, 2, SAX(3, ZERO_PAGE_ADDR, ZP_WRITEBYTE, baddr));/* SAX $nn */
      OPCODE(0x89, 2, DOP(2));                                /* NOP #$nn */
      OPCODE(0x8B, 2, ANE(2, IMMEDIATE_BYTE));                /* ANE #$nn */
      OPCODE(0x8F, 3, SAX(4, ABSOLUTE_ADDR, writebyte, addr));/* SAX $nnnn */
      OPCODE(0x92, 1, JAM());                                 /* JAM */
      OPCODE(0x93, 2, SHA(6, INDIR_Y_ADDR, writebyte, addr)); /* SHA ($nn),Y */
      OPCODE(0x97, 2, SAX(4, ZP_IND_Y_ADDR, ZP_WRITEBYTE, baddr));/* SAX $nn,Y */
      OPCODE(0x9B, 3, SHS(5, ABS_IND_Y_ADDR, writebyte, addr));/* SHS $nnnn,Y */
      OPCODE(0x9C, 3, SHY(5, ABS_IND_X_ADDR, writebyte, addr));/* SHY $nnnn,X */
      OPCODE(0x9E, 3, SHX(5, ABS_IND_Y_ADDR, writebyte, addr));/* SHX $nnnn,Y */
      OPCODE(0x9F, 3, SHA(5, ABS_IND_Y_ADDR, writebyte, addr));/* SHA $nnnn,Y */
      OPCODE(0xA3, 2, LAX(6, INDIR_X_BYTE));                  /* LAX ($nn,X) */
      OPCODE(0xA7, 2, LAX(3, ZERO_PAGE_BYTE));                /* LAX $nn */
      OPCODE(0xAB, 2, LXA(2, IMMEDIATE_BYTE));                /* LXA #$nn */
      OPCODE(0xAF, 3, LAX(4, ABSOLUTE_BYTE));                 /* LAX $nnnn */
      OPCODE(0xB2, 1, JAM());                                 /* JAM */
      OPCODE(0xB3, 2, LAX(5, INDIR_Y_BYTE_READ));             /* LAX ($nn),Y */
      OPCODE(0xB7, 2, LAX(4, ZP_IND_Y_BYTE));                 /* LAX $nn,Y */
      OPCODE(0xBB, 3, LAS(4, ABS_IND_Y_BYTE_READ));           /* LAS $nnnn,Y */
      OPCODE(0xBF, 3, LAX(4, ABS_IND_Y_BYTE_READ));           /* LAX $nnnn,Y */
      OPCODE(0xC2, 2, DOP(2));                                /* NOP #$nn */
      OPCODE(0xC3, 2, DCP(8, INDIR_X, writebyte_rmw, addr));      /* DCP ($nn,X) */
      OPCODE(0xC7, 2, DCP(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* DCP $nn */
      OPCODE(0xCB, 2, SBX(2, IMMEDIATE_BYTE));                /* SBX #$nn */
      OPCODE(0xCF, 3, DCP(6, ABSOLUTE, writebyte_rmw, addr));     /* DCP $nnnn */
      OPCODE(0xD2, 1, JAM());                                 /* JAM */
      OPCODE(0xD3, 2, DCP(8, INDIR_Y, writebyte_rmw, addr));      /* DCP ($nn),Y */
      OPCODE(0xD4, 2, DOP(4));                                /* NOP $nn,X */
      OPCODE(0xD7, 2, DCP(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* DCP $nn,X */
      OPCODE(0xDA, 1, NOP());                                 /* NOP */
      OPCODE(0xDB, 3, DCP(7, ABS_IND_Y, writebyte_rmw, addr));    /* DCP $nnnn,Y */
      OPCODE(0xDC, 3, TOP());                                 /* NOP $nnnn,X */
      OPCODE(0xDF, 3, DCP(7, ABS_IND_X, writebyte_rmw, addr));    /* DCP $nnnn,X */
      OPCODE(0xE2, 2, DOP(2));                                /* NOP #$nn */
      OPCODE(0xE3, 2, ISB(8, INDIR_X, writebyte_rmw, addr));      /* ISB ($nn,X) */
      OPCODE(0xE7, 2, ISB(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* ISB $nn */
      OPCODE(0xEB, 2, SBC(2, IMMEDIATE_BYTE));                /* USBC #$nn */
      OPCODE(0xEF, 3, ISB(6, ABSOLUTE, writebyte_rmw, addr));     /* ISB $nnnn */
      OPCODE(0xF2, 1, JAM());                                 /* JAM */
      OPCODE(0xF3, 2, ISB(8, INDIR_Y, writebyte_rmw, addr));      /* ISB ($nn),Y */
      OPCODE(0xF4, 2, DOP(4));                                /* NOP ($nn,X) */
      OPCODE(0xF7, 2, ISB(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* ISB $nn,X */
      OPCODE(0xFA, 1, NOP());                                 /* NOP */
      OPCODE(0xFB, 3, ISB(7, ABS_IND_Y, writebyte_rmw, addr));    /* ISB $nnnn,Y */
      OPCODE(0xFC, 3, TOP());                                 /* NOP $nnnn,X */
      OPCODE(0xFF, 3, ISB(7, ABS_IND_X, writebyte_rmw, addr));    /* ISB $nnnn,X */
   }

   goto done;

pending_irq:
   cpu.int_pending = 0;
   INT_PROC(IRQ_VECTOR);
   ADD_CYCLES(INT_CYCLES);

done:
   STORE_LOCAL_REGS();

   return remaining_cycles;
}

/* "loop: JMP loop" waits for an interrupt, nothing can change until we return.
** Skip all the iterations but the last, so that we stop on the exact same cycle. */
#undef JMP_ABSOLUTE
#define JMP_ABSOLUTE() \
{ \
   temp = PC - 3; \
   PC = OPERAND_WORD(); \
   if (PC == temp) \
      ADD_CYCLES((uint32) (remaining_cycles - 1) / 3 * 3); \
   ADD_CYCLES(3); \
}

/* Shared tail for ADC and SBC, to save IRAM */
#define ADC_HOT(cycles, read_func) { read_func(data); ADD_CYCLES(cycles); goto add_with_carry; }
#define SBC_HOT(cycles, read_func) { read_func(data); ADD_CYCLES(cycles); data = ~data; goto add_with_carry; }

#undef OPCODE
#define OPCODE(xx, len, x...)  op##xx: PC += len; x; goto next;

/* Execute instructions until count expires
**
** Returns the number of cycles *actually* executed, which will be
** anywhere from zero to cycles + 6
*/
IRAM_ATTR EXECUTE_ATTR int nes6502_execute(int cycles)
{
   static const void *const opcode_table[256] DRAM_ATTR =
   {
      &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&op0x05, &&op0x06, &&rare    ,
      &&rare    , &&op0x09, &&op0x0A, &&rare    , &&rare    , &&op0x0D, &&rare    , &&rare    ,
      &&op0x10, &&rare    , &&rare    , &&rare    , &&rare    , &&op0x15, &&rare    , &&rare    ,
      &&op0x18, &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    ,
      &&op0x20, &&rare    , &&rare    , &&rare    , &&op0x24, &&op0x25, &&op0x26, &&rare    ,
      &&rare    , &&op0x29, &&op0x2A, &&rare    , &&op0x2C, &&op0x2D, &&rare    , &&rare    ,
      &&op0x30, &&rare    , &&rare    , &&rare    , &&rare    , &&op0x35, &&rare    , &&rare    ,
      &&op0x38, &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    ,
      &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&op0x45, &&op0x46, &&rare    ,
      &&op0x48, &&op0x49, &&op0x4A, &&rare    , &&op0x4C, &&op0x4D, &&rare    , &&rare    ,
      &&op0x50, &&rare    , &&rare    , &&rare    , &&rare    , &&op0x55, &&rare    , &&rare    ,
      &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    ,
      &&op0x60, &&rare    , &&rare    , &&rare    , &&rare    , &&op0x65, &&op0x66, &&rare    ,
      &&op0x68, &&op0x69, &&op0x6A, &&rare    , &&rare    , &&op0x6D, &&rare    , &&rare    ,
      &&op0x70, &&rare    , &&rare    , &&rare    , &&rare    , &&op0x75, &&rare    , &&rare    ,
      &&op0x78, &&op0x79, &&rare    , &&rare    , &&rare    , &&op0x7D, &&rare    , &&rare    ,
      &&rare    , &&rare    , &&rare    , &&rare    , &&op0x84, &&op0x85, &&op0x86, &&rare    ,
      &&op0x88, &&rare    , &&op0x8A, &&rare    , &&op0x8C, &&op0x8D, &&op0x8E, &&rare    ,
      &&op0x90, &&op0x91, &&rare    , &&rare    , &&op0x94, &&op0x95, &&rare    , &&rare    ,
      &&op0x98, &&op0x99, &&rare    , &&rare    , &&rare    , &&op0x9D, &&rare    , &&rare    ,
      &&op0xA0, &&rare    , &&op0xA2, &&rare    , &&op0xA4, &&op0xA5, &&op0xA6, &&rare    ,
      &&op0xA8, &&op0xA9, &&op0xAA, &&rare    , &&op0xAC, &&op0xAD, &&op0xAE, &&rare    ,
      &&op0xB0, &&op0xB1, &&rare    , &&rare    , &&op0xB4, &&op0xB5, &&op0xB6, &&rare    ,
      &&rare    , &&op0xB9, &&rare    , &&rare    , &&op0xBC, &&op0xBD, &&rare    , &&rare    ,
      &&op0xC0, &&rare    , &&rare    , &&rare    , &&op0xC4, &&op0xC5, &&op0xC6, &&rare    ,
      &&op0xC8, &&op0xC9, &&op0xCA, &&rare    , &&rare    , &&op0xCD, &&op0xCE, &&rare    ,
      &&op0xD0, &&rare    , &&rare    , &&rare    , &&rare    , &&op0xD5, &&op0xD6, &&rare    ,
      &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    ,
      &&op0xE0, &&rare    , &&rare    , &&rare    , &&op0xE4, &&op0xE5, &&op0xE6, &&rare    ,
      &&op0xE8, &&op0xE9, &&op0xEA, &&rare    , &&rare    , &&op0xED, &&op0xEE, &&rare    ,
      &&op0xF0, &&rare    , &&rare    , &&rare    , &&rare    , &&op0xF5, &&op0xF6, &&rare    ,
      &&rare    , &&op0xF9, &&rare    , &&rare    , &&rare    , &&rare    , &&rare    , &&rare    ,
   };

   const uint8 *ip;
   uint32 temp, addr; /* for macros */
   uint8 btemp, baddr; /* for macros */
   uint8 data;

   DECLARE_LOCAL_REGS();
   GET_GLOBAL_REGS();

   long remaining_cycles = cycles;

   /* check for DMA cycle burning */
   if (cpu.burn_cycles && remaining_cycles > 0)
   {
      int burn_for = MIN(remaining_cycles, cpu.burn_cycles);
      ADD_CYCLES(burn_for);
      cpu.burn_cycles -= burn_for;
   }

   PENDING_IRQ_PROC();

next:
   /* Continue until we run out of cycles */
   if (__builtin_expect(remaining_cycles <= 0, 0))
      goto done;

   /* Fetch and execute instruction.
   ** PC might have run past $FFFF, fastread has a guard entry for that. */
   __asm__("" : "+r"(PC)); /* or GCC adds copies of this block to save the shift, and jumps to them */
   ip = *ELEMENT4(nes_mem.fastread, PC >> MEM_PAGESHIFT);
   if (__builtin_expect((PC & MEM_PAGEMASK) > MEM_PAGESIZE - 3, 0))
      goto slow_fetch;
   __asm__("" : "+r"(ip)); /* or GCC turns the test into a value and then tests that */
   if (!ip)
      goto slow_fetch;
   ip += PC;

dispatch:
   goto **ELEMENT4(opcode_table, *ip);

slow_fetch:
   PC &= 0xFFFF;
   ip = fetch_slow(PC);
   goto dispatch;

      OPCODE(0x05, 2, ORA(3, ZERO_PAGE_BYTE));                /* ORA $nn */
      OPCODE(0x06, 2, ASL(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* ASL $nn */
      OPCODE(0x09, 2, ORA(2, IMMEDIATE_BYTE));                /* ORA #$nn */
      OPCODE(0x0A, 1, ASL_A());                               /* ASL A */
      OPCODE(0x0D, 3, ORA(4, ABSOLUTE_BYTE));                 /* ORA $nnnn */
      OPCODE(0x10, 2, BPL());                                 /* BPL $nnnn */
      OPCODE(0x15, 2, ORA(4, ZP_IND_X_BYTE));                 /* ORA $nn,X */
      OPCODE(0x18, 1, CLC());                                 /* CLC */
      OPCODE(0x20, 3, JSR());                                 /* JSR $nnnn */
      OPCODE(0x24, 2, BIT(3, ZERO_PAGE_BYTE));                /* BIT $nn */
      OPCODE(0x25, 2, AND(3, ZERO_PAGE_BYTE));                /* AND $nn */
      OPCODE(0x26, 2, ROL(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* ROL $nn */
      OPCODE(0x29, 2, AND(2, IMMEDIATE_BYTE));                /* AND #$nn */
      OPCODE(0x2A, 1, ROL_A());                               /* ROL A */
      OPCODE(0x2C, 3, BIT(4, ABSOLUTE_BYTE));                 /* BIT $nnnn */
      OPCODE(0x2D, 3, AND(4, ABSOLUTE_BYTE));                 /* AND $nnnn */
      OPCODE(0x30, 2, BMI());                                 /* BMI $nnnn */
      OPCODE(0x35, 2, AND(4, ZP_IND_X_BYTE));                 /* AND $nn,X */
      OPCODE(0x38, 1, SEC());                                 /* SEC */
      OPCODE(0x45, 2, EOR(3, ZERO_PAGE_BYTE));                /* EOR $nn */
      OPCODE(0x46, 2, LSR(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* LSR $nn */
      OPCODE(0x48, 1, PHA());                                 /* PHA */
      OPCODE(0x49, 2, EOR(2, IMMEDIATE_BYTE));                /* EOR #$nn */
      OPCODE(0x4A, 1, LSR_A());                               /* LSR A */
      OPCODE(0x4C, 3, JMP_ABSOLUTE());                        /* JMP $nnnn */
      OPCODE(0x4D, 3, EOR(4, ABSOLUTE_BYTE));                 /* EOR $nnnn */
      OPCODE(0x50, 2, BVC());                                 /* BVC $nnnn */
      OPCODE(0x55, 2, EOR(4, ZP_IND_X_BYTE));                 /* EOR $nn,X */
      OPCODE(0x60, 1, RTS());                                 /* RTS */
      OPCODE(0x65, 2, ADC_HOT(3, ZERO_PAGE_BYTE));                /* ADC $nn */
      OPCODE(0x66, 2, ROR(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* ROR $nn */
      OPCODE(0x68, 1, PLA());                                 /* PLA */
      OPCODE(0x69, 2, ADC_HOT(2, IMMEDIATE_BYTE));                /* ADC #$nn */
      OPCODE(0x6A, 1, ROR_A());                               /* ROR A */
      OPCODE(0x6D, 3, ADC_HOT(4, ABSOLUTE_BYTE));                 /* ADC $nnnn */
      OPCODE(0x70, 2, BVS());                                 /* BVS $nnnn */
      OPCODE(0x75, 2, ADC_HOT(4, ZP_IND_X_BYTE));                 /* ADC $nn,X */
      OPCODE(0x78, 1, SEI());                                 /* SEI */
      OPCODE(0x79, 3, ADC_HOT(4, ABS_IND_Y_BYTE_READ));           /* ADC $nnnn,Y */
      OPCODE(0x7D, 3, ADC_HOT(4, ABS_IND_X_BYTE_READ));           /* ADC $nnnn,X */
      OPCODE(0x84, 2, STY(3, ZERO_PAGE_ADDR, ZP_WRITEBYTE, baddr));/* STY $nn */
      OPCODE(0x85, 2, STA(3, ZERO_PAGE_ADDR, ZP_WRITEBYTE, baddr));/* STA $nn */
      OPCODE(0x86, 2, STX(3, ZERO_PAGE_ADDR, ZP_WRITEBYTE, baddr));/* STX $nn */
      OPCODE(0x88, 1, DEY());                                 /* DEY */
      OPCODE(0x8A, 1, TXA());                                 /* TXA */
      OPCODE(0x8C, 3, STY(4, ABSOLUTE_ADDR, writebyte, addr));/* STY $nnnn */
      OPCODE(0x8D, 3, STA(4, ABSOLUTE_ADDR, writebyte, addr));/* STA $nnnn */
      OPCODE(0x8E, 3, STX(4, ABSOLUTE_ADDR, writebyte, addr));/* STX $nnnn */
      OPCODE(0x90, 2, BCC());                                 /* BCC $nnnn */
      OPCODE(0x91, 2, STA(6, INDIR_Y_ADDR, writebyte, addr)); /* STA ($nn),Y */
      OPCODE(0x94, 2, STY(4, ZP_IND_X_ADDR, ZP_WRITEBYTE, baddr));/* STY $nn,X */
      OPCODE(0x95, 2, STA(4, ZP_IND_X_ADDR, ZP_WRITEBYTE, baddr));/* STA $nn,X */
      OPCODE(0x98, 1, TYA());                                 /* TYA */
      OPCODE(0x99, 3, STA(5, ABS_IND_Y_ADDR, writebyte, addr));/* STA $nnnn,Y */
      OPCODE(0x9D, 3, STA(5, ABS_IND_X_ADDR, writebyte, addr));/* STA $nnnn,X */
      OPCODE(0xA0, 2, LDY(2, IMMEDIATE_BYTE));                /* LDY #$nn */
      OPCODE(0xA2, 2, LDX(2, IMMEDIATE_BYTE));                /* LDX #$nn */
      OPCODE(0xA4, 2, LDY(3, ZERO_PAGE_BYTE));                /* LDY $nn */
      OPCODE(0xA5, 2, LDA(3, ZERO_PAGE_BYTE));                /* LDA $nn */
      OPCODE(0xA6, 2, LDX(3, ZERO_PAGE_BYTE));                /* LDX $nn */
      OPCODE(0xA8, 1, TAY());                                 /* TAY */
      OPCODE(0xA9, 2, LDA(2, IMMEDIATE_BYTE));                /* LDA #$nn */
      OPCODE(0xAA, 1, TAX());                                 /* TAX */
      OPCODE(0xAC, 3, LDY(4, ABSOLUTE_BYTE));                 /* LDY $nnnn */
      OPCODE(0xAD, 3, LDA(4, ABSOLUTE_BYTE));                 /* LDA $nnnn */
      OPCODE(0xAE, 3, LDX(4, ABSOLUTE_BYTE));                 /* LDX $nnnn */
      OPCODE(0xB0, 2, BCS());                                 /* BCS $nnnn */
      OPCODE(0xB1, 2, LDA(5, INDIR_Y_BYTE_READ));             /* LDA ($nn),Y */
      OPCODE(0xB4, 2, LDY(4, ZP_IND_X_BYTE));                 /* LDY $nn,X */
      OPCODE(0xB5, 2, LDA(4, ZP_IND_X_BYTE));                 /* LDA $nn,X */
      OPCODE(0xB6, 2, LDX(4, ZP_IND_Y_BYTE));                 /* LDX $nn,Y */
      OPCODE(0xB9, 3, LDA(4, ABS_IND_Y_BYTE_READ));           /* LDA $nnnn,Y */
      OPCODE(0xBC, 3, LDY(4, ABS_IND_X_BYTE_READ));           /* LDY $nnnn,X */
      OPCODE(0xBD, 3, LDA(4, ABS_IND_X_BYTE_READ));           /* LDA $nnnn,X */
      OPCODE(0xC0, 2, CPY(2, IMMEDIATE_BYTE));                /* CPY #$nn */
      OPCODE(0xC4, 2, CPY(3, ZERO_PAGE_BYTE));                /* CPY $nn */
      OPCODE(0xC5, 2, CMP(3, ZERO_PAGE_BYTE));                /* CMP $nn */
      OPCODE(0xC6, 2, DEC(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* DEC $nn */
      OPCODE(0xC8, 1, INY());                                 /* INY */
      OPCODE(0xC9, 2, CMP(2, IMMEDIATE_BYTE));                /* CMP #$nn */
      OPCODE(0xCA, 1, DEX());                                 /* DEX */
      OPCODE(0xCD, 3, CMP(4, ABSOLUTE_BYTE));                 /* CMP $nnnn */
      OPCODE(0xCE, 3, DEC(6, ABSOLUTE, writebyte_rmw, addr));     /* DEC $nnnn */
      OPCODE(0xD0, 2, BNE());                                 /* BNE $nnnn */
      OPCODE(0xD5, 2, CMP(4, ZP_IND_X_BYTE));                 /* CMP $nn,X */
      OPCODE(0xD6, 2, DEC(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* DEC $nn,X */
      OPCODE(0xE0, 2, CPX(2, IMMEDIATE_BYTE));                /* CPX #$nn */
      OPCODE(0xE4, 2, CPX(3, ZERO_PAGE_BYTE));                /* CPX $nn */
      OPCODE(0xE5, 2, SBC_HOT(3, ZERO_PAGE_BYTE));                /* SBC $nn */
      OPCODE(0xE6, 2, INC(5, ZERO_PAGE, ZP_WRITEBYTE, baddr));/* INC $nn */
      OPCODE(0xE8, 1, INX());                                 /* INX */
      OPCODE(0xE9, 2, SBC_HOT(2, IMMEDIATE_BYTE));                /* SBC #$nn */
      OPCODE(0xEA, 1, NOP());                                 /* NOP */
      OPCODE(0xED, 3, SBC_HOT(4, ABSOLUTE_BYTE));                 /* SBC $nnnn */
      OPCODE(0xEE, 3, INC(6, ABSOLUTE, writebyte_rmw, addr));     /* INC $nnnn */
      OPCODE(0xF0, 2, BEQ());                                 /* BEQ $nnnn */
      OPCODE(0xF5, 2, SBC_HOT(4, ZP_IND_X_BYTE));                 /* SBC $nn,X */
      OPCODE(0xF6, 2, INC(6, ZP_IND_X, ZP_WRITEBYTE, baddr)); /* INC $nn,X */
      OPCODE(0xF9, 3, SBC_HOT(4, ABS_IND_Y_BYTE_READ));           /* SBC $nnnn,Y */

add_with_carry:
   temp = A + data + c_flag;
   c_flag = temp >> 8;
   v_flag = ~(A ^ data) & (A ^ temp) & 0x80;
   A = (uint8) temp;
   SET_NZ_FLAGS(A);
   goto next;

take_branch:
   ADD_CYCLES(3);
   temp = (int8) OPERAND_BYTE();
   addr = temp + 4; /* 0 or 1 for a loop of 2 bytes and the branch */
   temp += PC;
   if ((temp ^ PC) & 0x100)
      ADD_CYCLES(1);
   PC = temp & 0xFFFF;

   /* Most games wait for the NMI by polling a variable: "loop: LDA addr; Bxx loop".
   ** Memory can't change until we return, thus if A and the flags already are what LDA would
   ** produce then each iteration is a no-op. Skip them, but let the last one run normally so
   ** that we stop on the exact same instruction and cycle. */
   if (addr < 2 && remaining_cycles > 0)
      goto check_idle;
   goto next;

check_idle:
   temp = nes_mem.fastread[PC >> MEM_PAGESHIFT] ? (PC & MEM_PAGEMASK) : MEM_PAGESIZE;
   if (temp > MEM_PAGESIZE - 5)
      goto next;
   ip = nes_mem.fastread[PC >> MEM_PAGESHIFT] + PC;
   if (ip[0] == 0xA5 && (ip[2] & 0x1F) == 0x10 && ip[3] == 0xFC) /* LDA $nn; Bxx */
   {
      addr = ip[1];
      temp = 3 + 3;
      btemp = PC + 4;
   }
   else if (ip[0] == 0xAD && (ip[3] & 0x1F) == 0x10 && ip[4] == 0xFB) /* LDA $nnnn; Bxx */
   {
      addr = OPERAND_WORD();
      temp = 4 + 3;
      btemp = PC + 5;
   }
   else
      goto next;
   if (addr < 0x2000 && A == nes_mem.ram[addr & 0x7FF] && nz_flag == A)
   {
      if (btemp < temp - 2) /* the branch crosses a page */
         temp++;
      ADD_CYCLES((uint32) (remaining_cycles - 1) / temp * temp);
   }
   goto next;

pending_irq:
   cpu.int_pending = 0;
   INT_PROC(IRQ_VECTOR);
   ADD_CYCLES(INT_CYCLES);
   goto next;

rare:
   STORE_LOCAL_REGS();
   remaining_cycles = execute_rare(ip, remaining_cycles);
   GET_GLOBAL_REGS();
   goto next;

done:
   /* store local copy of regs */
   STORE_LOCAL_REGS();

   /* Return our actual amount of executed cycles */
   cycles -= remaining_cycles; // remaining_cycles can be negative, which is fine
   cpu.total_cycles += cycles;

   return cycles;
}

/* Non-maskable interrupt */
IRAM_ATTR void nes6502_nmi(void)
{
   if (cpu.jammed)
      return;

   DECLARE_LOCAL_REGS();
   GET_GLOBAL_REGS();
   INT_PROC(NMI_VECTOR);
   STORE_LOCAL_REGS();
   cpu.burn_cycles += INT_CYCLES;
}

/* Interrupt request */
IRAM_ATTR void nes6502_irq(void)
{
   if (cpu.jammed)
      return;

   if (cpu.p_reg & I_FLAG)
   {
      cpu.int_pending = 1;
   }
   else
   {
      DECLARE_LOCAL_REGS();
      GET_GLOBAL_REGS();
      INT_PROC(IRQ_VECTOR);
      STORE_LOCAL_REGS();
      cpu.burn_cycles += INT_CYCLES;
   }
}

/* Acknowledge an interrupt request that hasn't been serviced yet */
void nes6502_irq_clear(void)
{
   cpu.int_pending = 0;
}

/* Set dead cycle period */
IRAM_ATTR void nes6502_burn(int cycles)
{
   cpu.burn_cycles += cycles;
}

/* Issue a CPU Reset */
void nes6502_reset(void)
{
   cpu.p_reg = Z_FLAG | R_FLAG | I_FLAG;  /* Reserved bit always 1 */
   cpu.pc_reg = readword(RESET_VECTOR);   /* Fetch reset vector */
   cpu.int_pending = false;               /* No pending interrupts */
   cpu.jammed = false;
   cpu.burn_cycles = RESET_CYCLES;
}

/* Create a nes6502 object */
nes6502_t *nes6502_init(uint8 **memmap)
{
   memset(&cpu, 0, sizeof(nes6502_t));
   cpu.pages = memmap;

   return &cpu;
}

/* Destroy a nes6502 object */
void nes6502_shutdown(void)
{
   //
}
