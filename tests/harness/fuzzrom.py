"""Synthetic cartridge that writes pseudo-random values all over $4100-$FFFF and to VRAM.

It drives every mapper's registers and IRQs with no copyrighted code. The program runs from RAM,
so bank switching cannot remove it, and every 8 KB bank carries the vectors and boot code.
"""
import random

def asm(org, items):
    labels, pc = {}, org
    for i in items:
        if isinstance(i, str): labels[i] = pc
        else: pc += len(i[0]) + (2 if i[1] == "abs" else 1) if isinstance(i, tuple) else len(i)
    out = bytearray()
    for i in items:
        if isinstance(i, str): continue
        if isinstance(i, tuple):
            out += i[0]; t = labels[i[2]]
            if i[1] == "abs": out += bytes((t & 255, t >> 8))
            else: out.append((t - (org + len(out) + 1)) & 255)
        else: out += i
    return bytes(out), labels

b = bytes.fromhex
PAYLOAD, L = asm(0x200, [
    "start", b("a9e18510a9ac8511a9008514"),
    b("a93f8d0620a9008d0620a200"), "pal", b("8a8d0720e8e020"), (b("d0"), "rel", "pal"),
    b("a9408d1740a9908d0020a91e8d012058"),
    "main", b("a5114a8511a510 6a8510".replace(" ", "")), (b("90"), "rel", "nx"), b("a51149b48511"), "nx",
    b("a5108512a5110940c940"), (b("d0"), "rel", "ok"), b("a980"), "ok", b("8513"),
    b("e614a51465104511a0009112b11245158515ad0220"),
    (b("4c"), "abs", "main"),
    "nmi", b("48a511293f8d0620a5108d06208d07208d0720a9008d06208d06208d05208d052068"),
    "irq", b("40"),
])
assert len(PAYLOAD) <= 0xB0, len(PAYLOAD)
BOOT = b("78d8a2ff9aa200") + b("bd20ff9d0002e8e0b0d0f5") + b("4c0002")
assert len(BOOT) <= 0x20

def make(mapper, chr_banks, prg16=8):
    rnd = random.Random(mapper * 2 + bool(chr_banks))
    prg = bytearray(rnd.getrandbits(8) for _ in range(prg16 * 16384))
    for k in range(prg16 * 2):
        o = k * 8192 + 0x1F00
        prg[o:o + len(BOOT)] = BOOT
        prg[o + 0x20:o + 0x20 + len(PAYLOAD)] = PAYLOAD
        prg[o + 0xFA:o + 0x100] = b"".join(v.to_bytes(2, "little") for v in (L["nmi"], 0xFF00, L["irq"]))
    head = b"NES\x1a" + bytes((prg16, chr_banks, (mapper & 15) << 4 | 1, mapper & 0xF0)) + bytes(8)
    return head + bytes(prg) + bytes(rnd.getrandbits(8) for _ in range(chr_banks * 8192))
