from pathlib import Path
import hashlib, json, urllib.request, zipfile

root = Path(__file__).resolve().parent / ".deps"
root.mkdir(exist_ok=True)
name = "esp32-bluepad32-4.1.0"
archive = root / "bp.zip"
manifest = root / name / "package.json"
if not manifest.exists():
    if not archive.exists():
        urllib.request.urlretrieve(
            "https://github.com/ricardoquesada/esp32-arduino-lib-builder/releases/download/4.1.0/" + name + ".zip",
            archive)
    with archive.open("rb") as stream:
        h = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1048576), b""):
            h.update(chunk)
    if h.hexdigest() != "2b4916baba6c8d4e40b0330e12dd6a21ca7b95540337e6c2d2713831ccf3c394":
        raise SystemExit("Incorrect Bluepad32 archive. Remove .deps/bp.zip and retry.")
    with zipfile.ZipFile(archive) as z:
        # Extract aside, so an interrupted run is not mistaken for a finished one.
        partial = root / "extracting"
        z.extractall(partial)
    if (root / name).exists():
        raise SystemExit(f"{root / name} is incomplete. Remove it and retry.")
    (partial / name).rename(root / name)
    partial.rmdir()
package = json.loads(manifest.read_text())
if package["name"] != "framework-arduinoespressif32":
    package["name"] = "framework-arduinoespressif32"
    manifest.write_text(json.dumps(package, indent=2))
print("Bluepad32 ready. Run pio run")
