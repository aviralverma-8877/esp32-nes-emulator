# Original NROM diagnostic. Cross changes the universal background color.
from pathlib import Path
rom = bytearray(b"NES\x1a\x01\x01" + bytes(10+16384+8192))
code = bytes.fromhex("""
78 d8 a2 ff 9a a9 00 8d 00 20 8d 01 20
2c 02 20 10 fb
a9 01 8d 16 40 a9 00 8d 16 40 ad 16 40 29 01
f0 04 a2 16 d0 02 a2 21
a9 3f 8d 06 20 a9 00 8d 06 20 8e 07 20
a9 00 8d 06 20 8d 06 20 4c 0d 80
""")
rom[16:16+len(code)] = code
rom[16+16384-6:16+16384] = b"\x00\x80"*3
Path("dist/ButtonTest.nes").write_bytes(rom)
