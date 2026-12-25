"""Keyboard controller for the NES-PAD BLE service. Keys work in this window only."""
import asyncio
import sys
from pathlib import Path

sys.path.insert(0,str(Path(__file__).resolve().parent / ".deps" / "ble"))
import pygame as pg
from bleak import BleakClient, BleakScanner

REPORT = "d36161a1-17e8-457a-94d2-b601eec11a40"
SERVICE = "d36161a0-17e8-457a-94d2-b601eec11a40"
KEYS = (pg.K_x, pg.K_z, pg.K_RSHIFT, pg.K_RETURN,
        pg.K_UP, pg.K_DOWN, pg.K_LEFT, pg.K_RIGHT)

TURBO = (pg.K_s, pg.K_a) # turbo A, turbo B

async def main():
    device = await BleakScanner.find_device_by_filter(
        lambda d, adv: SERVICE in adv.service_uuids, timeout=8)
    if not device:
        raise RuntimeError("NES-PAD unavailable. Hold BOOT, select PC keyboard and retry.")
    async with BleakClient(device,timeout=10) as client:
        pg.init()
        window = pg.display.set_mode((540,334))
        pg.display.set_caption("NES  |  Bluetooth controller")
        font = pg.font.Font(None, 26)
        def render(status, mask=0):
            window.fill("#101729")
            for i,text in enumerate((status,"Arrows      Move / browse     Left + Right page",
                    "X   A / open          Z   B / menu / back", "Enter   Start          Right Shift   Select",
                    "S   Turbo A           A   Turbo B",
                    "Hold Enter + Right Shift to exit game", "Esc   Disconnect",
                    "Pressed   " + " ".join(pg.key.name(k) for i,k in enumerate(KEYS+TURBO) if mask & 1<<i))):
                window.blit(font.render(text,True,"#56e8cc" if i in (0,7) else "#ebf3ff"), (22,20+38*i))
            pg.display.flip()
    
        previous=-1
        sent=0
        while client.is_connected:
            for event in pg.event.get():
                if event.type==pg.QUIT or (event.type==pg.KEYDOWN and event.key==pg.K_ESCAPE):
                    await client.write_gatt_char(REPORT,b'\0',response=False)
                    return
            held=pg.key.get_pressed()
            mask=sum(1<<i for i,key in enumerate(KEYS) if held[key]) if pg.key.get_focused() else 0
            turbo=sum(1<<i for i,key in enumerate(TURBO) if held[key]) if pg.key.get_focused() else 0
            mask|=turbo<<8
            now=pg.time.get_ticks()
            if mask!=previous or now-sent>=100:
                await client.write_gatt_char(REPORT,mask.to_bytes(2,"little"),response=False)
                render("Connected     /     NES-PAD",mask)
                previous,sent=mask,now
            await asyncio.sleep(.01)

if __name__=="__main__":
    try:
        asyncio.run(main())
    finally:
        pg.quit()
