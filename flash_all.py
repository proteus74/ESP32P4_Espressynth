#!/usr/bin/env python3
"""
Build everything and write it to the board with one command:
P4 firmware (board from the root sdkconfig), ESP32-C6 co-processor firmware, web editor and the
LittleFS data (presets, FM8 banks) from littlefs_data/.

  python flash_all.py          the only connected serial port
  python flash_all.py COM29    explicit port

WARNING: this REPLACES the whole LittleFS partition. Presets, samples and SoundFonts saved on the
board are lost unless they are also in littlefs_data/. Settings (NVS) are kept. To update a board
without touching its data, use `idf.py flash` and flashweb.py. A board with an older partition table
needs tools/migrate_partitions.py once.

The C6 is not connected to the PC: its image is written to the P4's "slave_fw" partition and the P4
pushes it over SDIO. At boot it only does so if the ESP-Hosted versions differ, so if the image
changed since the last push to this board, the script runs `coprocessor-update force` on the console.
"""

import argparse
import hashlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent / "tools"))
import deploy  # tools/deploy.py
from flashweb import IDF_PROFILE

C6_TIMEOUT = 180  # seconds for boot, transfer over SDIO and activation
CURSOR_QUERY = "\x1b[6n"


def find_port(wanted):
    """(port, board id). The id is the USB serial number (the MAC on USB Serial/JTAG)."""
    from serial.tools import list_ports
    ports = [p for p in list_ports.comports() if p.vid is not None]
    if wanted:
        ports = [p for p in ports if p.device.lower() == wanted.lower()]
    if len(ports) != 1:
        found = ", ".join(p.device for p in ports) or "none"
        sys.exit(f"✗ Port {wanted} not found" if wanted else
                 f"✗ Need exactly one USB serial port, found: {found}. Pass one, e.g. python flash_all.py COM29")
    return ports[0].device, "".join(c for c in ports[0].serial_number or ports[0].device if c.isalnum())


def write_flash(port, parts, after, force=False):
    """Write (offset, path) pairs with the flash settings of the build."""
    flasher = json.loads((deploy.BUILD_DIR / "flasher_args.json").read_text())
    tool, flash = flasher["extra_esptool_args"], flasher["flash_settings"]
    cmd = [sys.executable, "-m", "esptool", "--chip", tool["chip"], "-p", port,
           "-b", os.environ.get("ESPBAUD", "921600"), f"--before={tool['before']}", f"--after={after}",
           "write-flash", "--flash-mode", flash["flash_mode"], "--flash-freq", flash["flash_freq"],
           "--flash-size", flash["flash_size"]]
    if force:
        cmd.append("--force")
    for offset, path in parts:
        cmd += [hex(offset), str(path)]
    if subprocess.run(cmd).returncode:
        sys.exit("✗ Flashing failed")


def push_c6(port, force):
    """Follow the boot log until the P4 has updated the C6 or found it current. After a push
    the board restarts; only its next check, with the new C6 firmware running, counts as success."""
    import serial
    print("→ Waiting for the P4 to update the C6 (do not unplug the board)...")
    link = serial.Serial(baudrate=115200, timeout=0.5)
    link.port = port
    link.dtr = link.rts = False  # do not reset the board when opening the port
    log = ""
    current = False  # the boot-time check is over and found the same ESP-Hosted version
    next_send = 0.0
    deadline = time.monotonic() + C6_TIMEOUT
    while time.monotonic() < deadline:
        try:
            if not link.is_open:
                link.open()
            log = (log + link.read(link.in_waiting or 1).decode(errors="ignore"))[-4000:]
            # The console asks for the cursor position before each prompt and swallows input until
            # it gets an answer, so answer like a terminal would.
            while CURSOR_QUERY in log:
                link.write(b"\x1b[1;1R")
                log = log.replace(CURSOR_QUERY, "<cursor>", 1)
            if "Co-processor OTA transfer complete" in log:
                print("  C6 image transferred, waiting for the restart...")
                log = log.split("Co-processor OTA transfer complete", 1)[1]
                current = force = False
            for error in ("Co-processor OTA check skipped", "Co-processor update failed",
                          "Failed to activate new co-processor firmware"):
                if error in log:
                    print(f"✗ {log[log.index(error):].splitlines()[0]}")
                    return False
            if not current and "Co-processor already on ESP-Hosted" in log:
                if not force:
                    print("✓ C6 is running the current firmware")
                    return True
                current, log = True, ""
            if current and "Co-processor image staged" not in log:
                if "<cursor>" in log and ">" in log.rsplit("<cursor>", 1)[1]:
                    link.write(b"coprocessor-update force\r")
                    log = ""
                    next_send = time.monotonic() + 5
                elif time.monotonic() >= next_send:
                    # Ends a query sent before the port was open and requests a new prompt.
                    link.write(b"R\r")
                    next_send = time.monotonic() + 5
        except (serial.SerialException, OSError):
            link.close()  # the USB port disappears for a moment while the board resets
            time.sleep(0.5)
    print(f"✗ No result from the P4 within {C6_TIMEOUT} s")
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("port", nargs="?", help="serial port, e.g. COM29")
    args = parser.parse_args()

    if not os.environ.get("IDF_PATH"):
        # Re-run inside the EIM environment (its Python venv is the one build/ is configured with).
        argv = " ".join(f"'{a}'" for a in sys.argv[1:])
        cmd = f". '{IDF_PROFILE}'; python '{os.path.abspath(__file__)}' {argv}; exit $LASTEXITCODE"
        sys.exit(subprocess.run(["pwsh", "-NoProfile", "-Command", cmd]).returncode)

    port, board_id = find_port(args.port)  # before the build: fail early
    flash_board(port, board_id, build())


def build():
    """Build everything. Returns (build dir, C6 image)."""
    c6_bin = deploy.build_coprocessor()
    _, build_dir = deploy.build_menuconfig_board(deploy.read_boards())
    return build_dir, c6_bin


def flash_board(port, board_id, built, littlefs=None):
    """Write everything to the board; `littlefs` replaces the image made from littlefs_data/."""
    build_dir, c6_bin = built
    flash_files = json.loads((build_dir / "flasher_args.json").read_text())["flash_files"]
    parts = [(int(offset, 16), build_dir / name) for offset, name in flash_files.items()]
    for www in ("www_0", "www_1"):
        parts.append((deploy.PARTITIONS[www][0], build_dir / "www_0.bin"))
    parts.append((deploy.PARTITIONS["littlefs"][0], littlefs or build_dir / "littlefs.bin"))
    c6_offset, c6_size = deploy.PARTITIONS["slave_fw"]
    if c6_bin.stat().st_size > c6_size:
        sys.exit(f"✗ {c6_bin.name} does not fit slave_fw ({c6_size} bytes)")

    # Separate run: the C6 image needs --force (wrong chip for esptool), which would also disable the
    # chip revision check for the P4 images. No reset in between, or the old app would start the push.
    print(f"\n→ Writing C6 image to slave_fw on {port}")
    write_flash(port, [(c6_offset, c6_bin)], after="no-reset", force=True)
    print(f"\n→ Writing P4 firmware, web editor and LittleFS data on {port}")
    write_flash(port, parts, after="hard-reset")

    config = (deploy.PROJECT_ROOT / "sdkconfig").read_text(encoding="utf-8", errors="ignore")
    if "\nCONFIG_APP_ENABLE_COPROCESSOR_OTA=y\n" in config:
        stamp = build_dir / f"c6_pushed_{board_id}.sha256"
        digest = hashlib.sha256(c6_bin.read_bytes()).hexdigest()
        changed = not stamp.exists() or stamp.read_text() != digest
        if not push_c6(port, force=changed):
            sys.exit("✗ P4, web editor and LittleFS data are written, the C6 update is not confirmed. "
                     "Run `coprocessor-update force` on the board's console.")
        stamp.write_text(digest)
    else:
        print("  C6 image only staged: CONFIG_APP_ENABLE_COPROCESSOR_OTA is off")
    print("\n✓ Done")


if __name__ == "__main__":
    main()
