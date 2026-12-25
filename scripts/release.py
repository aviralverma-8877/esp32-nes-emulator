"""Copy the finished build into docs/ for the browser flasher. Run after: pio run"""
from datetime import datetime
from pathlib import Path
import json, shutil

root = Path(__file__).resolve().parents[1]
build = root / ".pio/build/esp32"
out = root / "docs/firmware"
framework = root / ".deps/esp32-bluepad32-4.1.0"
# Separate parts leave NVS (0x9000) alone, so an update keeps gamepad pairings.
parts = [
    (0x1000, build / "bootloader.bin"),
    (0x8000, build / "partitions.bin"),
    (0xE000, framework / "tools/partitions/boot_app0.bin"),
    (0x10000, build / "firmware.bin"),
]
out.mkdir(parents=True, exist_ok=True)
for _, path in parts:
    shutil.copyfile(path, out / path.name)
manifest = {
    "name": "ESP32 NES Handheld",
    "version": datetime.fromtimestamp((build / "firmware.bin").stat().st_mtime).strftime("%Y.%m.%d-%H%M"),
    "new_install_prompt_erase": True,
    "builds": [{"chipFamily": "ESP32", "parts": [
        {"path": f"firmware/{path.name}", "offset": offset} for offset, path in parts]}],
}
(root / "docs/manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
print("docs/ holds version", manifest["version"])
