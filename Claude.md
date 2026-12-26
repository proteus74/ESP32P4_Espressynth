If you want to compile the source code, use these lines:
. C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1
idf.py build

Do not use `C:\esp\v6.1\esp-idf\export.ps1`: it activates a different Python venv than the EIM profile,
and `idf.py` then refuses to build in `build/`, which was configured with the other venv.

Flashing: idf.py -p <COM-Port> flash

There is only one configuration: the `sdkconfig` in the project directory, edited with `idf.py menuconfig`.
Always build from it - no `-B <other build folder>`, no `-D SDKCONFIG=...`, no
board-specific `SDKCONFIG_DEFAULTS`. The board is selected in menuconfig (Espressynth -> Board
Configuration) and derives its fixed pins/capabilities itself (main/Kconfig.projbuild, see README
"Configuration model"). Add-on hardware (external audio chip: I2S DAC, WM8960 or ES8388; PDM mic, I2C1, ADS1115, GP8413, WS2812, GPIO) is not in the
Kconfig at all: its drivers are always built and it is set up at runtime in the web UI (NVS, main/features/io/hardware_settings.hpp).

Only exception: `python tools/deploy.py --all` builds release images for all boards except Custom, each in
`build/boards/<image>/` with a generated sdkconfig (`sdkconfig.defaults` + board choice + chip revision). Boards that do
not pin the ESP32-P4 chip revision in the Kconfig (JC8012P4A1, JC1060P470C) get two images, `<board>_v1` and `<board>_v3`:
a v3 bootloader does not start on a v1.x chip and vice versa. Only
tools/deploy.py does this, never by hand. `python tools/deploy.py` without `--all` builds the board selected in menuconfig from the
root `sdkconfig` into `build/`. Result in each case: `build/EspressiveSynths-<image>.bin`.

Only if `--all` succeeds for all images: deploy.py replaces `../../../JoLaBi_Homepage/static/firmware/espressynth/`
(per image partition binaries + ESP Web Tools `manifest.json` in `<board>/` or `<board>/v1/` and `<board>/v3/`, flashable via `/de/projekte/espressynth/flashen` on jolabi.de) and
then increments `FIRMWARE_VERSION` in `main/version.h` by 0.01. Do not increment `main/version.h` by hand.
