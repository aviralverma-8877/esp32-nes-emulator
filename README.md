# ESP32 NES handheld

**[Flash it from your browser](https://aviralverma-8877.github.io/esp32-nes-emulator/)** with Chrome or Edge on a computer.

Target hardware is the original ESP32-WROOM-32-N4 with 4 MB flash and a 320x240 ST7789 at 40 MHz. The display setup follows esp32-ioptron_smart_eq_controller. Verify the wiring and the 3.3 V supply before powering the board.

| Signal | GPIO |
| --- | --- |
| SPI SCK / MISO / MOSI | 18 / 19 / 23 |
| TFT CS / DC / reset | 25 / 26 / 27 |
| microSD CS on display | 33 |
| Touch CS held high | 4 |
| A | 36, active low with external pull-up |
| B | 39, active low with external pull-up |
| BOOT | 0, active low |

## First run

1. Prepare a FAT32 microSD card. Make a folder named roms at its root and copy dist/ButtonTest.nes and your own compatible .nes files into it. Insert it in the TFT before boot.
2. Confirm the connected board and back up any existing firmware or data you need. Flashing replaces the application and partition table. The last 1 MiB of flash is for ROM caching.
3. Use the browser flasher linked above, or the PlatformIO upload below. In the browser, tick Erase device only the first time: it also erases gamepad pairings.
4. Hold BOOT to open the menu, move to BT gamepads with B and press BOOT. Put the gamepad in pairing mode (see its manual). When it appears, move to it with A (up) or B (down) and press BOOT to connect. The last four gamepads are remembered and reconnect when turned on. To erase them, choose Forget all gamepads in the menu and press BOOT again within 5 seconds. The board then restarts.
5. Select ButtonTest with the D-pad and press A. Release A for blue and hold it for red. Hold Select and Start for 1.5 seconds to return to the library without rebooting.

The buttons and screens follow esp32-ioptron_smart_eq_controller. A hold is 0.6 seconds, or 0.35 seconds for scrolling. In the library, keep holding to move a whole screen at a time.

| Board button | Library | Menus | Game |
| --- | --- | --- | --- |
| A | Up. Hold: scroll fast | Up. Hold: scroll fast | Pause menu |
| B | Down. Hold: scroll fast | Down. Hold: scroll fast | Pause menu |
| BOOT | Play. Hold: open menu | Select. Hold: back | Pause menu. Hold: return to library |

| BT gamepad | Library | Menus | Game |
| --- | --- | --- | --- |
| D-pad or left stick | Up/down select, left/right one page | Up/down select | Direction |
| A (bottom button) or Start | Play | Select | NES A, Start |
| B (right button) | Open menu | Back | NES B |
| Select | Open menu | Back | Select |
| X (left button) | | | Turbo A |
| Y (top button) | | | Turbo B |

Hold a turbo button to press A or B 15 times per second.

The menu has Search games, BT gamepads, PC keyboard, Order (as on the SD card, or A to Z; the choice is saved), Rescan SD card and Forget all gamepads. Search games lists the games with the typed text anywhere in the title. Type with the D-pad and A, delete with B and choose GO. Show all games, a rescan or a restart ends the search. The pause menu has Resume game, BT gamepads, PC keyboard and Exit to library. While a gamepad is connecting, any button cancels.

Gameplay requires a connected pad. The badge at the top right is green when a gamepad (BT) or the PC keyboard (PC) is connected. A disconnect pauses the game, which resumes when input returns. A game paused by hand stays paused. Gamepads found by scanning connect only when picked in the menu. A gamepad picked while another is connected takes over.

If a gamepad connects but the screen says it is in touch mode, it is imitating a phone touch screen for mobile games and sends no buttons. Turn it off and start it in its Android gamepad mode (see its manual). While a gamepad is connected, the board looks for others only on the BT gamepads screen.

## Build from the project root

Install Python 3 and PlatformIO Core. The preparation step downloads and verifies Bluepad32 4.1.0 and adapts its local package name for PlatformIO. Replace COM18 with the verified board port.

```powershell
python prepare.py
pio run
pio device list
pio run -t upload --upload-port COM18
pio device monitor --port COM18 --baud 115200
```

For the Windows host smoke test, run python tests/cartridge.py followed by tests/smoke.ps1 with PlatformIO's MinGW package installed. This runs a synthetic mapper 0 cartridge for 60 frames and checks controller input, color changes and scanline order.

For a wider regression check, compare two source trees over the Nofrendo test ROMs. They are not in this repository: copy nes-test-roms-master.zip from the docs folder of Retro-Go Nofrendo (linked under Scope) to lib/nofrendo/docs. Run the benchmark with nothing else busy.

```powershell
python tests/harness/harness.py compare <old tree> <new tree> <output folder>
python tests/harness/harness.py bench <old tree> <new tree> <output folder>
```

## Performance

Emulation runs on core 1. A task on core 0 sends the picture by SPI DMA, and only the 4-line bands that changed. A full picture takes 30.72 ms at 40 MHz, so about 32 full pictures per second is the limit.

Send these characters in the serial monitor:

| Key | Action |
| --- | --- |
| F | Print emulated (emu) and displayed (lcd) frame rates, worst frame time, late frames, LCD times and presses of A and B (taps) since the last F |
| U, D, A, B | Up, down, select (BOOT) and back (hold BOOT). In a game, B returns to the library and the others open the pause menu |
| G | Switch printing of raw gamepad reports on or off, to diagnose a gamepad. Slows games down |
| R | Switch games between normal colour and 12-bit colour, which is 25% faster to send but shifts shades slightly. Off at start |
| P | Send a screenshot. tools/tftshot.py decodes it |
| M | Switch between DMA and polled SPI for comparison |

A smooth game shows emu close to 60, lcd close to 30 or higher, every=2 or 1, and few late frames or slips. DMA is tested at boot. If the panel readback fails, the firmware uses polled SPI and prints LCD DMA=0.

To publish a new build in the browser flasher, run pio run and python scripts/release.py, then commit docs and push.

## Scope

The browser reads .nes files at the SD root and under /roms (two subfolder levels), in the order of the card or, with Order: A to Z in the menu, sorted by title. Use trusted, uncompressed iNES 1.0 images up to 1 MiB including header. Trainers, NES 2.0 and extra trailing data are rejected. Mapper support varies. NTSC timing targets 60 emulated and 30 displayed frames per second. The display rate rises to 60 when little of the picture changes and drops to 20 or 15 under sustained load. Actual speed depends on the board and ROM; see Performance. The display uses 320x240 pixels by stretching the 256x240 picture horizontally. No audio output or persistent game saves. Switching cartridges writes changed flash sectors. Returning to the library loses progress.

The emulator uses [Retro-Go Nofrendo](https://github.com/ducalex/retro-go/tree/4ced120669750ca7228fd0414211430c1d923166/retro-core/components/nofrendo). See lib/nofrendo/COPYING, CREDITS and file headers. Local edits stream a single PPU line, skip audio synthesis (NOFRENDO_NO_AUDIO in config.h), keep the common 6502 opcodes in IRAM, protect flash-mapped ROM from writes and fix several mappers. [Bluepad32](https://github.com/ricardoquesada/bluepad32) provides Bluetooth support. BTstack, included in Bluepad32, is free for non-commercial use only. Check component licenses before redistribution.



## PC keyboard controller

Hold BOOT to open the menu and select PC keyboard. Then open the [PC controller](https://aviralverma-8877.github.io/esp32-nes-emulator/controller.html) in Chrome or Edge on a computer with Bluetooth, click Connect and pick NES-PAD. Nothing needs to be installed.

Alternatively, run python controller.py on the PC. It finds the board by its Bluetooth service. Install bleak and pygame-ce first.

The controller uses an opt-in BLE service called NES-PAD. It accepts nearby writers without authentication until reset, so use it in a trusted location. While PC input is active the board pauses new gamepad discovery. Disconnect or close the controller to resume discovery.

Focus the page or window. Use arrows to navigate, X for A/open, Z for B/menu/back, Enter for Start and right Shift for Select. In a game, hold S for turbo A and A for turbo B. Hold Enter + right Shift to return to the library. Esc closes controller.py.
