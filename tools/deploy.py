#!/usr/bin/env python3
"""
Espressynth deploy script: builds complete merged flash images.

  python tools/deploy.py         board selected in menuconfig, built from the root sdkconfig in build/
                           (exactly what `idf.py build` builds, including local menuconfig settings)
  python tools/deploy.py --all   every board of the "Target Board" choice in main/Kconfig.projbuild
                           except the custom board (new boards there are picked up automatically).
                           A board that does not pin the ESP32-P4 chip revision in the Kconfig is sold
                           with both silicon generations and gets two images, <board>_v1 and <board>_v3.
                           Each image gets its own build dir build/boards/<image>/ with a generated sdkconfig
                           (sdkconfig.defaults + the board choice + the chip revision). The root sdkconfig
                           is NOT used: release images must not depend on local menuconfig tweaks (or carry
                           the local Wi-Fi credentials).
                           When every image succeeds, they are also published to the website
                           (JoLaBi_Homepage/static/firmware/espressynth/<board>/, or <board>/v1/ and
                           <board>/v3/: partition binaries plus an ESP Web Tools manifest.json, flashable
                           from the browser) and FIRMWARE_VERSION in main/version.h is raised by 0.01 for
                           the next release.

Each build/EspressiveSynths-<image>.bin contains:
  - bootloader (0x2000) and partition table (0x8000)
  - app firmware (first of the two firmware slots) and the data that selects it
  - coprocessor firmware (slave_fw partition, built once, shared by all boards)
  - packed web files that belong to the first slot
  - littlefs partition (seed data)

build/espressynth-<image>-<version>.update is the same firmware for the browser update
(Settings > Update): app, web files and coprocessor firmware, see
main/features/update/update_manager.hpp for the format. It is signed with the key of
tools/update_key.py if that key exists (~/.espressynth/update-signing-key.pem); without the key the
file is written unsigned, with a warning, and devices install it only for a logged in user.

build/espressynth-<image>-<version>.elf holds the debug symbols of the image, needed to evaluate a
core dump (README "After a crash"). It is not published. After a complete --all run the ELF files
are also copied to ~/.espressynth/releases/<date>_v<version>/ (ESPRESSYNTH_RELEASE_DIR names
another place), because build/ is overwritten by the next run, and the commit gets the git tag
v<version> (not pushed).
"""

import datetime

import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from decimal import Decimal
from pathlib import Path

import update_key

# Configuration
PROJECT_ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = PROJECT_ROOT / "build"
BOARDS_BUILD_DIR = BUILD_DIR / "boards"
COPROCESSOR_BUILD = PROJECT_ROOT / "coprocessor_fw" / "build"
KCONFIG = PROJECT_ROOT / "main" / "Kconfig.projbuild"
VERSION_H = PROJECT_ROOT / "main" / "version.h"
WEB_FIRMWARE_DIR = PROJECT_ROOT.parents[2] / "JoLaBi_Homepage" / "static" / "firmware" / "espressynth"
RELEASE_ARCHIVE = Path(os.environ.get("ESPRESSYNTH_RELEASE_DIR") or Path.home() / ".espressynth" / "releases")
FLASH_SIZE = 16 * 1024 * 1024  # 16 MB

# Skipped by --all: the custom board only has placeholder pins until configured in menuconfig.
NOT_IN_ALL = {"BOARD_CUSTOM_P4"}

# ESP32-P4 silicon generations ('choice APP_P4_CHIP_REV'). The bootloader of one does not even
# start on the other (different RAM layout: illegal instruction at its entry, reset loop), and
# ESP Web Tools only matches the chip family, so each generation needs its own image and manifest.
CHIP_REVS = {"v1": "APP_P4_CHIP_REV_V1", "v3": "APP_P4_CHIP_REV_V3"}

def read_partitions():
    """{name: (offset, size)} from partitions.csv, plus the two areas in front of the table."""
    partitions = {'bootloader': (0x2000, 0x6000), 'partition_table': (0x8000, 0x1000)}
    for line in (PROJECT_ROOT / "partitions.csv").read_text().splitlines():
        fields = [f.strip() for f in line.split("#")[0].split(",")]
        if len(fields) >= 5:
            partitions[fields[0]] = (int(fields[3], 0), int(fields[4], 0))
    return partitions

PARTITIONS = read_partitions()

# AppInfo in main/features/update/app_info.h: magic, version, board, chip, hosted. It follows the
# image header (24 bytes), the first segment header (8) and esp_app_desc_t (256).
APP_INFO = struct.Struct("8s16s32s8s16s")
APP_INFO_OFFSET = 24 + 8 + 256
APP_INFO_MAGIC = b"ESYNAPP1"

def run_command(cmd, description, fatal=True):
    """Run command and report progress. Returns True on success."""
    print(f"→ {description}...")
    result = subprocess.run(cmd, shell=True)
    if result.returncode != 0:
        print(f"✗ Failed: {description}")
        if fatal:
            sys.exit(1)
        return False
    print(f"✓ {description}")
    return True

def ensure_idf_env():
    """Verify ESP-IDF environment is active."""
    if not os.environ.get('IDF_PATH'):
        print("✗ IDF_PATH not set. Run: . C:\\Espressif\\tools\\Microsoft.v6.1.PowerShell_profile.ps1")
        sys.exit(1)

def ensure_build_dir(build_dir, project_dir=PROJECT_ROOT):
    """idf.py refuses to build a dir configured with another Python venv (two ESP-IDF venvs on this
    machine: EIM C:/Espressif/tools/python and ~/.espressif/python_env) or for another project path
    (the checkout was moved). Same checks as idf.py."""
    cache = build_dir / "CMakeCache.txt"
    if not cache.exists():
        return
    expected = {"PYTHON": sys.executable, "CMAKE_HOME_DIRECTORY": str(project_dir)}
    for line in cache.read_text(errors="ignore").splitlines():
        key = line.split(":", 1)[0]
        if key in expected and "=" in line:
            configured = line.split("=", 1)[1]
            if os.path.normcase(os.path.normpath(configured)) != os.path.normcase(os.path.normpath(expected[key])):
                print(f"  {build_dir} was configured with {key}={configured}")
                # Not 'idf.py fullclean': in IDF 6.1 it also wipes managed_components and aborts on
                # any hash mismatch there. Deleting the build dir is all the check needs.
                print(f"→ Removing {build_dir} ({key} changed)")
                shutil.rmtree(build_dir)
                return

def read_boards():
    """Board symbols of the 'choice BOARD_TARGET' block, in menuconfig order -> {name: symbol}."""
    text = KCONFIG.read_text(encoding="utf-8")
    block = re.search(r"^\s*choice BOARD_TARGET\b(.*?)^\s*endchoice", text, re.S | re.M)
    if not block:
        print(f"✗ 'choice BOARD_TARGET' not found in {KCONFIG}")
        sys.exit(1)
    boards = {}
    for symbol in re.findall(r"^\s*config (\w+)", block.group(1), re.M):
        name = re.sub(r"^BOARD_|_BOARD$", "", symbol).lower()
        boards[name] = symbol
    return boards

def board_label(symbol):
    """Prompt text of a board symbol in the Kconfig, e.g. 'Waveshare ESP32-P4-WIFI6-DEV-KIT'."""
    text = KCONFIG.read_text(encoding="utf-8")
    m = re.search(rf'^\s*config {symbol}\s*\n\s*bool "((?:[^"\\]|\\.)*)"', text, re.M)
    return m.group(1).replace('\\"', '"') if m else symbol

def pins_chip_rev(symbol):
    """True if the board's Kconfig entry selects the pre-v3 chip itself. Such a board gets one
    image; any other is sold with both silicon generations and gets one image per CHIP_REVS."""
    text = KCONFIG.read_text(encoding="utf-8")
    block = re.search(rf"^\s*config {symbol}\s*\n(.*?)^\s*(?:config|endchoice)\b", text, re.S | re.M)
    return bool(block and re.search(r"^\s*select ESP32P4_SELECTS_REV_LESS_V3\b", block.group(1), re.M))

VERSION_RE = re.compile(r'(#define FIRMWARE_VERSION ")([\d.]+)(")')

def read_version():
    m = VERSION_RE.search(VERSION_H.read_text(encoding="utf-8"))
    if not m:
        print(f"✗ FIRMWARE_VERSION not found in {VERSION_H}")
        sys.exit(1)
    return m.group(2)

def bump_version(version):
    """Raise FIRMWARE_VERSION by 0.01 (0.31 -> 0.32, 0.99 -> 1.00)."""
    step = Decimal("0.01")
    new = str((Decimal(version) + step).quantize(step))
    text = VERSION_H.read_text(encoding="utf-8")
    VERSION_H.write_text(VERSION_RE.sub(rf"\g<1>{new}\g<3>", text, count=1), encoding="utf-8")
    print(f"✓ FIRMWARE_VERSION {version} -> {new} ({VERSION_H.relative_to(PROJECT_ROOT)})")

def find_app_bin(build_dir):
    """The app .bin of a build dir."""
    return build_dir / json.loads((build_dir / "project_description.json").read_text())["app_bin"]

def find_app_elf(build_dir):
    """The ELF file (debug symbols) of a build dir."""
    return build_dir / json.loads((build_dir / "project_description.json").read_text())["app_elf"]

def build_coprocessor():
    """Build the ESP32-C6 coprocessor firmware (board independent) and return its app .bin."""
    os.chdir(PROJECT_ROOT / "coprocessor_fw")
    os.environ['IDF_TARGET'] = 'esp32c6'
    # set-target wipes the build dir (full ~1200 step rebuild), so only run it when needed.
    sdkconfig = PROJECT_ROOT / "coprocessor_fw" / "sdkconfig"
    if not sdkconfig.exists() or 'CONFIG_IDF_TARGET="esp32c6"' not in sdkconfig.read_text(errors="ignore"):
        run_command("idf.py set-target esp32c6", "Setting coprocessor target")
    ensure_build_dir(COPROCESSOR_BUILD, COPROCESSOR_BUILD.parent)
    run_command("idf.py build", "Building coprocessor firmware")
    os.environ['IDF_TARGET'] = 'esp32p4'
    os.chdir(PROJECT_ROOT)

    app_bin = find_app_bin(COPROCESSOR_BUILD)
    print(f"  Using: {app_bin.name} ({app_bin.stat().st_size} bytes)")
    return app_bin

def build_menuconfig_board(boards):
    """Build the root sdkconfig in build/ (the board chosen in menuconfig). Returns (name, build dir)."""
    config = (PROJECT_ROOT / "sdkconfig").read_text(encoding="utf-8", errors="ignore")
    name = next((n for n, s in boards.items() if f"\nCONFIG_{s}=y\n" in config), None)
    if name is None:
        print("✗ No board from 'choice BOARD_TARGET' is selected in sdkconfig")
        sys.exit(1)
    ensure_build_dir(BUILD_DIR)
    run_command("idf.py build littlefs_www_0_bin littlefs_littlefs_bin",
                f"Building {name} from sdkconfig (firmware, www, littlefs)")
    return name, BUILD_DIR

def build_board(name, symbol, rev=None):
    """Build app, www and littlefs images for one board, for the chip revision `rev` of CHIP_REVS
    (None: the one the board pins). Returns its build dir, or None on failure."""
    build_dir = BOARDS_BUILD_DIR / name
    ensure_build_dir(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)

    # Fresh sdkconfig whenever its inputs changed: an existing one would keep stale values
    # (sdkconfig.defaults only seeds symbols missing from it), and board-seeded prompted values
    # (ESP-Hosted SDIO pins, ...) are only applied to a new config. Unchanged inputs keep it, which
    # saves the CMake re-run of app and bootloader; the build itself is incremental either way.
    board_defaults = build_dir / "board.defaults"
    board_defaults.write_text(f"CONFIG_{symbol}=y\n" + (f"CONFIG_{CHIP_REVS[rev]}=y\n" if rev else ""))
    sdkconfig = build_dir / "sdkconfig"
    stamp = build_dir / "sdkconfig.inputs"
    inputs = sdkconfig_inputs_hash(board_defaults)
    if not stamp.exists() or stamp.read_text() != inputs:
        sdkconfig.unlink(missing_ok=True)
        stamp.unlink(missing_ok=True)

    defaults = f"{(PROJECT_ROOT / 'sdkconfig.defaults').as_posix()};{board_defaults.as_posix()}"
    cmd = (f'idf.py -B "{build_dir}" -DSDKCONFIG="{sdkconfig.as_posix()}" '
           f'-DSDKCONFIG_DEFAULTS="{defaults}" build littlefs_www_0_bin littlefs_littlefs_bin')
    if not run_command(cmd, f"Building {name} (firmware, www, littlefs)", fatal=False):
        return None
    stamp.write_text(inputs)  # only after success: a failed run regenerates the config next time
    return build_dir

def sdkconfig_inputs_hash(board_defaults):
    """Hash of everything a generated board sdkconfig depends on: both defaults files, every
    Kconfig of the project and its components, and the ESP-IDF checkout."""
    files = [PROJECT_ROOT / "sdkconfig.defaults", board_defaults]
    for pattern in ("main/Kconfig*", "components/**/Kconfig*", "managed_components/**/Kconfig*"):
        files += sorted(p for p in PROJECT_ROOT.glob(pattern) if p.is_file())
    h = hashlib.sha256(os.environ.get("IDF_PATH", "").encode())
    for f in files:
        h.update(f.as_posix().encode())
        h.update(f.read_bytes())
    return h.hexdigest()

def place(merged, name, path):
    """Copy a binary into its partition slot of the merged image."""
    data = path.read_bytes()
    offset, size = PARTITIONS[name]
    if len(data) > size:
        raise ValueError(f"{name} ({len(data)} bytes) exceeds its slot ({size} bytes)")
    merged[offset:offset+len(data)] = data
    print(f"  ✓ {name} at 0x{offset:06x} ({len(data)} bytes)")

def board_parts(build_dir, coprocessor_bin):
    """(partition, binary) pairs of one board's flash image."""
    # Bootloader and partition table: without them the image does not boot. The bootloader differs
    # per board (chip revision selection), so it always comes from the board's build dir.
    return [
        ('bootloader', build_dir / "bootloader" / "bootloader.bin"),
        ('partition_table', build_dir / "partition_table" / "partition-table.bin"),
        ('ota_0', find_app_bin(build_dir)),
        ('otadata', build_dir / "ota_data_initial.bin"),
        ('slave_fw', coprocessor_bin),
        ('www_0', build_dir / "www_0.bin"),
        ('littlefs', build_dir / "littlefs.bin"),
    ]

def merge_binaries(parts, output):
    """Merge all binaries of one board into a single 16 MB flash image."""
    print(f"→ Merging binaries into {output.name}...")
    merged = bytearray([0xFF] * FLASH_SIZE)
    for name, path in parts:
        place(merged, name, path)
    output.write_bytes(merged)
    print(f"✓ {output.name} ({len(merged) / (1024 * 1024):.1f} MB)")

SIGNATURE_MEMBER = b',"sig":"'
SIGNATURE_LENGTH = 64  # ECDSA P-256: r | s

def signed_header(packed, signature):
    """The header with its signature, see main/features/update/update_signature.h: the header
    without its closing brace, then the member "sig" with the signature as hex digits."""
    if not packed.endswith(b"}") or len(signature) != SIGNATURE_LENGTH:
        raise ValueError("cannot sign this header")
    return packed[:-1] + SIGNATURE_MEMBER + signature.hex().encode() + b'"}'

def split_signed_header(header):
    """(the bytes that were signed, the signature) of a header from a file; (header, None) if it has none."""
    suffix = len(SIGNATURE_MEMBER) + 2 * SIGNATURE_LENGTH + 2
    member = header[-suffix:]
    if (len(header) <= suffix or not header.startswith(b"{") or not member.startswith(SIGNATURE_MEMBER)
            or not member.endswith(b'"}') or not re.fullmatch(rb"[0-9a-f]+", member[len(SIGNATURE_MEMBER):-2])):
        return header, None
    return header[:-suffix] + b"}", bytes.fromhex(member[len(SIGNATURE_MEMBER):-2].decode())

def load_signing_key():
    """The private key that update files are signed with; None, with a warning nobody overlooks,
    if there is none. A key that does not belong to the header file the firmware is built from stops
    the run: devices with that firmware would refuse every file signed with it."""
    path = update_key.key_path()
    try:
        in_header = update_key.header_point()
        if not path.exists():
            bar = "!" * 60
            print(f"\n{bar}\n  NO SIGNING KEY ({path})\n  The update files of this run are NOT SIGNED.\n"
                  "  Devices install them only for a user logged in with the device password.\n"
                  "  Create the key once: python tools/update_key.py")
            if in_header:
                print(f"  {update_key.KEY_HEADER.name} holds a public key: its private key is missing on this machine.")
            print(f"{bar}\n")
            return None
        key = update_key.load_private_key(path)
        if update_key.public_point(key) != in_header:
            print(f"✗ The signing key {path} does not belong to {update_key.KEY_HEADER}\n"
                  "  (python tools/update_key.py --show). Firmware built from this header would refuse the files.\n"
                  "  Write the header from the key with: python tools/update_key.py --header")
            sys.exit(1)
        print(f"✓ Update files are signed with {path}")
        return key
    except ImportError:
        print("✗ The Python package 'cryptography' is missing, the signing key cannot be used")
    except (OSError, ValueError) as e:
        print(f"✗ Signing key: {e}")
    sys.exit(1)

def write_update(parts, image, board, signing_key):
    """Write the update file for the browser, signed if there is a key. Returns (path, header)."""
    files = dict(parts)
    app = files['ota_0'].read_bytes()
    info = [f.split(b"\0")[0].decode() for f in APP_INFO.unpack_from(app, APP_INFO_OFFSET)]
    if info[0] != APP_INFO_MAGIC.decode():
        raise ValueError(f"{files['ota_0'].name} has no AppInfo block (main/features/update/app_info.h)")
    _, version, app_board, chip, hosted = info
    if app_board != board:
        raise ValueError(f"CONFIG_APP_BOARD_ID is '{app_board}', expected '{board}' (main/Kconfig.projbuild)")
    contents = [
        ('app', app, 'ota_0'),
        ('www', files['www_0'].read_bytes().rstrip(b"\xff"), 'www_0'),  # the device erases the rest
        ('c6', files['slave_fw'].read_bytes(), 'slave_fw'),
    ]
    for name, data, partition in contents:
        if len(data) > PARTITIONS[partition][1]:
            raise ValueError(f"{name} ({len(data)} bytes) exceeds its slot ({PARTITIONS[partition][1]} bytes)")
    header = {
        "board": board, "chip": chip, "version": version, "hosted": hosted,
        "parts": [{"name": n, "size": len(d), "sha256": hashlib.sha256(d).hexdigest()} for n, d, _ in contents],
    }
    packed = json.dumps(header).encode()
    if signing_key is not None:
        packed = signed_header(packed, update_key.sign(signing_key, packed))
    output = BUILD_DIR / f"espressynth-{image}-{version}.update"
    output.write_bytes(b"ESYNUPD1" + struct.pack("<I", len(packed)) + packed + b"".join(d for _, d, _ in contents))
    print(f"✓ {output.name} ({output.stat().st_size / (1024 * 1024):.1f} MB, "
          f"{'signed' if signing_key is not None else 'NOT SIGNED'})")
    return output, header

def publish_web(published, version):
    """Replace the website's firmware dir with the partition binaries of every image plus one ESP Web
    Tools manifest each: <board>/, or <board>/<rev>/ for a board with one image per chip revision
    (the flash page offers the revisions it finds there). Separate parts instead of the merged image:
    the 16 MB image is mostly 0xFF padding the browser would have to download and flash.
    updates.json lists the update files for "Check jolabi.de" in the web editor."""
    print(f"→ Publishing {version} to {WEB_FIRMWARE_DIR}...")
    if WEB_FIRMWARE_DIR.exists():
        shutil.rmtree(WEB_FIRMWARE_DIR)  # boards removed from the Kconfig disappear from the site
    updates = []
    for name, (board, symbol, rev, parts, (update, header)) in published.items():
        board_dir = WEB_FIRMWARE_DIR / board / (rev or "")
        board_dir.mkdir(parents=True)
        for part, path in parts:
            shutil.copyfile(path, board_dir / f"{part}.bin")
        shutil.copyfile(update, board_dir / update.name)
        updates.append({key: header[key] for key in ("board", "chip", "version", "hosted")} |
                       {"file": (board_dir / update.name).relative_to(WEB_FIRMWARE_DIR).as_posix()})
        manifest = {
            "name": f"Espressynth – {board_label(symbol)}" + (f" · ESP32-P4 {rev}.x" if rev else ""),
            "version": version,
            "new_install_prompt_erase": True,
            "builds": [{
                "chipFamily": "ESP32-P4",
                "parts": [{"path": f"{part}.bin", "offset": PARTITIONS[part][0]} for part, _ in parts],
            }],
        }
        (board_dir / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
                                                 encoding="utf-8")
        print(f"  ✓ {name}")
    (WEB_FIRMWARE_DIR / "updates.json").write_text(json.dumps(updates, indent=2) + "\n", encoding="utf-8")

def archive_symbols(published, version):
    """Copy the ELF files of a published release to a dated folder outside build/. A core dump from
    a device in the field can only be read with the ELF of exactly its firmware, and build/ keeps
    only the last run. The website must not get them: they hold the whole program with all names."""
    target = RELEASE_ARCHIVE / f"{datetime.date.today().isoformat()}_v{version}"
    if WEB_FIRMWARE_DIR.parents[2] in target.resolve().parents:
        print(f"✗ {target} is inside the website, the ELF files are not copied there")
        return
    target.mkdir(parents=True, exist_ok=True)
    for _, _, _, _, (update, _) in published.values():
        elf = update.with_suffix(".elf")
        shutil.copyfile(elf, target / elf.name)
    print(f"✓ Debug symbols of {len(published)} images kept in {target}")

def tag_release(version):
    """Mark the commit of a published release as v<version>. An existing tag stays where it is,
    nothing is pushed. A failure is only reported: the release is out already."""
    tag = f"v{version}"
    def git(*args):
        return subprocess.run(["git", "-C", str(PROJECT_ROOT), *args], capture_output=True, text=True)
    if git("rev-parse", "-q", "--verify", f"refs/tags/{tag}").returncode == 0:
        print(f"  ! Git tag {tag} exists already and stays where it is")
        return
    result = git("tag", "-a", tag, "-m", f"Espressynth {version}")
    if result.returncode != 0:
        print(f"  ! Git tag {tag} could not be created: {result.stderr.strip()}")
        return
    print(f"✓ Git tag {tag} (not pushed: git push origin {tag})")
    if git("status", "--porcelain").stdout.strip():
        print("  ! The release was built with changes that are not committed: the tag marks the last commit, not them")

def main():
    sys.stdout.reconfigure(line_buffering=True)  # keep our lines in order with idf.py output when piped
    print("━" * 60)
    print("Espressynth Merged Binary Builder")
    print("━" * 60)

    ensure_idf_env()
    args = sys.argv[1:]
    if args not in ([], ["--all"]):
        print("Usage: python tools/deploy.py [--all]")
        sys.exit(1)
    build_all = args == ["--all"]
    boards = read_boards()
    version = read_version()
    if build_all and not WEB_FIRMWARE_DIR.parent.is_dir():
        print(f"✗ Website not found: {WEB_FIRMWARE_DIR.parent}")
        sys.exit(1)
    signing_key = load_signing_key()  # before the long builds: a wrong key stops the run here

    coprocessor_bin = build_coprocessor()

    builds = []  # (image name, board, chip rev or None, build dir or None)
    if build_all:
        for board, symbol in boards.items():
            if symbol in NOT_IN_ALL:
                continue
            for rev in [None] if pins_chip_rev(symbol) else CHIP_REVS:
                name = f"{board}_{rev}" if rev else board
                print(f"\n{'━' * 20} {name} ({symbol}) {'━' * 20}")
                builds.append((name, board, rev, build_board(name, symbol, rev)))
    else:
        name, build_dir = build_menuconfig_board(boards)
        builds.append((name, name, None, build_dir))

    results = {}
    published = {}  # image name -> (board, symbol, chip rev or None, parts, update file)
    for name, board, rev, build_dir in builds:
        if build_dir is None:
            results[name] = None
            continue
        output = BUILD_DIR / f"EspressiveSynths-{name}.bin"
        try:
            parts = board_parts(build_dir, coprocessor_bin)
            merge_binaries(parts, output)
            update = write_update(parts, name, board, signing_key)
            shutil.copyfile(find_app_elf(build_dir), update[0].with_suffix(".elf"))
            results[name] = output
            published[name] = (board, boards[board], rev, parts, update)
        except (OSError, ValueError, struct.error) as e:
            print(f"✗ Merging {name} failed: {e}")
            results[name] = None

    print(f"\n{'━' * 60}")
    for name, output in results.items():
        status = output.relative_to(PROJECT_ROOT) if output else "FAILED"
        print(f"  {'✓' if output else '✗'} {name:<28} {status}")
    print("\n  Flash one image (all partitions at once):")
    print("  python -m esptool --chip esp32p4 -p <COM-Port> write-flash 0x0 build\\EspressiveSynths-<image>.bin")
    if not all(results.values()):
        sys.exit(1)

    if build_all:
        print()
        publish_web(published, version)
        archive_symbols(published, version)
        tag_release(version)
        bump_version(version)

if __name__ == '__main__':
    main()
