#!/usr/bin/env python3
"""
Move a board with an older partition table to the current one (partitions.csv) and keep its data.
Needed once per board, afterwards updates also work from the browser (Settings > Update).

  python tools/migrate_partitions.py          the only connected serial port
  python tools/migrate_partitions.py COM29    explicit port

1. Builds firmware, web files and C6 firmware (board from the root sdkconfig).
2. Reads the whole flash into espressynth-backup-<time>/flash.bin (about 90 s) and takes the user
   data (presets, samples, SoundFonts, settings) out of it into files/.
3. Packs those files for the new, smaller data partition and checks the result file by file.
4. Writes everything. Wi-Fi and hardware settings (NVS) stay where they are.

Nothing is written before step 4, and the backup folder is kept. To go back to the old state:
  python -m esptool --chip esp32p4 -p <COM-Port> write-flash 0 <folder>/flash.bin

Stop playing a few seconds before you start: the device saves changes in the next pause.
"""

import filecmp
import os
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
import flash_all  # noqa: E402
from flash_all import deploy  # noqa: E402

BLOCK = 4096
NAME_MAX = 64  # CONFIG_LITTLEFS_OBJ_NAME_LEN


def device_partitions(flash):
    """{name: (offset, size)} of the partition table in a flash image."""
    table = {}
    for entry in range(deploy.PARTITIONS["partition_table"][0], 0x9000, 32):
        magic, _, _, offset, size, name = struct.unpack_from("<HBBII16s", flash, entry)
        if magic != 0x50AA:
            break
        table[name.rstrip(b"\0").decode()] = (offset, size)
    return table


def littlefs(*args):
    tool = deploy.BUILD_DIR / "littlefs_py_venv" / "Scripts" / "littlefs-python"  # made by the build
    if subprocess.run([str(tool), *map(str, args), f"--name-max={NAME_MAX}", f"--block-size={BLOCK}"]).returncode:
        sys.exit("✗ LittleFS step failed, nothing was written to the board")


def files_below(folder):
    return sorted(p.relative_to(folder) for p in folder.rglob("*") if p.is_file())


def main():
    if len(sys.argv) > 2 or sys.argv[1:2] in (["-h"], ["--help"]):
        sys.exit(__doc__)
    if not os.environ.get("IDF_PATH"):
        # Re-run inside the EIM environment, like flash_all.py.
        argv = " ".join(f"'{a}'" for a in sys.argv[1:])
        cmd = f". '{flash_all.IDF_PROFILE}'; python '{os.path.abspath(__file__)}' {argv}; exit $LASTEXITCODE"
        sys.exit(subprocess.run(["pwsh", "-NoProfile", "-Command", cmd]).returncode)
    sys.stdout.reconfigure(line_buffering=True, encoding="utf-8")

    port, board_id = flash_all.find_port(sys.argv[1] if len(sys.argv) > 1 else None)
    built = flash_all.build()

    backup = ROOT / time.strftime("espressynth-backup-%Y%m%d-%H%M%S")
    backup.mkdir()
    image = backup / "flash.bin"
    print(f"\n→ Reading the whole flash of {port} into {backup}")
    if subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32p4", "-p", port, "-b", "921600",
                       "read-flash", "0", hex(deploy.FLASH_SIZE), str(image)]).returncode:
        sys.exit("✗ Reading failed, nothing was written to the board")

    flash = image.read_bytes()
    table = device_partitions(flash)
    if len(flash) != deploy.FLASH_SIZE or "littlefs" not in table:
        sys.exit("✗ No Espressynth data partition found, nothing was written. A new board is set up with flash_all.py")
    if table["littlefs"] == deploy.PARTITIONS["littlefs"]:
        sys.exit("✓ The board already has the current partition table. Use `idf.py flash` or the browser update.")
    if any(table.get(name) != deploy.PARTITIONS[name] for name in ("nvs", "phy_init")):
        print("  Note: this board keeps its settings elsewhere, Wi-Fi and hardware have to be set up again.")

    offset, size = table["littlefs"]
    old_image, new_image = backup / "littlefs-old.bin", backup / "littlefs-new.bin"
    files, check = backup / "files", backup / "check"
    old_image.write_bytes(flash[offset:offset + size])
    files.mkdir()
    littlefs("extract", old_image, files)
    names = files_below(files)
    total = sum((files / name).stat().st_size for name in names)
    room = deploy.PARTITIONS["littlefs"][1]
    print(f"  {len(names)} files, {total / 1e6:.2f} MB of {room / 1e6:.2f} MB")
    if total > 0.95 * room:
        sys.exit("✗ That is too much for the new data partition. Move samples or SoundFonts to the SD card "
                 "or delete some, then start again. Nothing was written to the board.")

    littlefs("create", files, new_image, f"--fs-size={room}")
    check.mkdir()
    littlefs("extract", new_image, check)
    _, mismatch, errors = filecmp.cmpfiles(files, check, names, shallow=False)
    if mismatch or errors or files_below(check) != names:
        sys.exit(f"✗ The new data image differs from the board's files: {mismatch + errors}. Nothing was written.")
    print(f"✓ All {len(names)} files are in the new image")

    flash_all.flash_board(port, board_id, built, littlefs=new_image)
    print(f"  Backup of the old state: {backup}")


if __name__ == "__main__":
    main()
