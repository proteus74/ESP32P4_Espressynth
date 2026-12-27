# Espressynth

A modular synthesizer that runs on the ESP32-P4. You build a patch in a browser: place nodes, draw cables between them, and the ESP32-P4 renders the resulting audio graph in real time. Sound comes out of the board's codec, over USB audio, or through a CV/gate interface. A touch display on the board gives you hands-on control, including a keyboard and pads to play notes without any MIDI device.

Built with ESP-IDF 6.1 · [Apache License 2.0](LICENSE)

![Sound Generation page with a supersaw pad patch](documentation/images/patch-example.png)

*Sound Generation page: MIDI-In drives a supersaw oscillator, an LFO modulates its detune, a filter envelope sweeps the low-pass filter, and an amp envelope opens the VCA before the signal goes to the master bus.*

![Touch display with faders for oscillators and filter and two envelopes](documentation/images/display/sound.png)

*A pad patch on the touch display: faders for oscillators and filter, with the envelopes below. More pictures under [The touch display](#the-touch-display).*

## Highlights

- **Browser patch editor**, served by the device itself. Nothing to install; open `http://espressynth.local` in Chrome or Edge.
- **More than 80 node types**: oscillators, an FM8 (DX7-compatible) engine, sample and SoundFont players, envelopes, sequencers, filters, effects, math and logic, meters and I/O. See [Nodes](#nodes).
- **Low latency**: about 11 ms from MIDI note-on to sound with the default settings (calculated, no underruns measured). See [Audio and latency](#audio-and-latency).
- **Polyphony** through the Midi-In node, with MIDI key filtering: up to 16 voices in the ready-made images, 32 in your own build. How many a patch can really play depends on its nodes, see [How many voices](#how-many-voices).
- **MIDI in and out** with USB devices (host), BLE MIDI, and a computer over USB (switchable in the settings). A Midi-Out node lets the patch play other instruments.
- **Program Change** selects presets, by numbers that you assign.
- **MIDI clock**: follow a DAW or drum machine, or send the clock yourself.
- **Audio out** through ES8311, WM8960 and ES8388 codecs, I2S DACs and amps (NS4168, PCM5102, MAX98357A) or USB Audio Class 2.0 (option in menuconfig), plus **CV and gate** through external modules.
- **Build patches with an AI assistant** over [MCP](documentation/MCP.md): "build me a bass, then play a scale".
- **Safe start**: a bad preset or a lost network cannot lock you out of the device.
- **Browser preview**: the editor also renders the patch in the browser with a port of the firmware's engine.

## Supported boards

| Board | Display | Audio on board | Notes |
| --- | --- | --- | --- |
| JC8012P4A1 | 10.1" 1280x800 MIPI DSI, touch | ES8311 | ESP32-P4 v1.x or v3.x (separate images), ESP32-C6 co-processor |
| JC1060P470C | 7" 1024x600 MIPI DSI, touch | ES8311 | ESP32-P4 v1.x or v3.x (separate images), ESP32-C6 co-processor, Ethernet |
| Waveshare ESP32-P4-WIFI6-DEV-KIT | none | ES8311 | ESP32-P4 v1.x, Ethernet; WM8960 Audio HAT supported ([wiring](documentation/Boards/Waveshare_ESP32-P4-WIFI6_mit_WM8960_HAT.md)) |
| Waveshare ESP32-P4-Nano | optional MIPI DSI | ES8311 + mono speaker amp, microphone | ESP32-P4 v1.x, Ethernet, one USB-A port; pin layout like the dev kit ([notes](documentation/Boards/Waveshare_ESP32-P4-Nano.md), not yet run on hardware) |
| Elecrow CrowPanel Advanced 5" | 5" 800x480 parallel RGB, touch | NS4168 amp, PDM mic | ESP32-P4 v1.x |
| Custom ESP32-P4 board | configurable | configurable | all pins set in menuconfig |

Board data sheets and schematics are in [documentation/Boards](documentation/Boards). On the CrowPanel the speaker-output ferrites need to be removed for clean sound.

Add-on hardware is not tied to a board or a build: every image contains all drivers. Switch it on and choose its pins in the web UI under **Settings > Hardware**; audio, I2C and WS2812 changes take effect after a restart.

- One external audio chip: I2S DAC or amp (PCM5102, MAX98357A, NS4168), WM8960 codec or ES8388 codec (not yet run on hardware)
- PDM microphone
- DFRobot ADS1115 (CV in, 0-10 V) and GP8413 (CV out, 2 channels, 15 bit)
- WS2812 LEDs and GPIO in/out nodes
- Up to 16 rotary encoders, buttons and pots as hands-on controls, wired to free pins or to a plain ADS1115 (see [Controls](documentation/WebEditor.md#controls-encoders-buttons-and-pots)). **Pots go to 3.3 V, never to 5 V.**

The SD card slot is part of the board and stays a menuconfig option.

## Getting started

### Option A: flash a ready-made image

Release images for every board (merged bootloader, firmware, co-processor firmware, web editor and seed data) can be flashed from the browser with ESP Web Tools: [jolabi.de, Espressynth flashen](https://jolabi.de/en/projects/espressynth/flash). With `esptool`:

```powershell
python -m esptool --chip esp32p4 -p <COM-Port> write-flash 0x0 EspressiveSynths-<board>.bin
```

### Option B: build from source

Install ESP-IDF 6.1, open its environment, then:

```powershell
idf.py menuconfig      # Espressynth -> Board Configuration -> Target Board
idf.py build
idf.py -p <COM-Port> flash
idf.py monitor
```

`python flash_all.py [<COM-Port>]` builds and writes everything in one go: P4 firmware, C6 co-processor firmware, web editor and the LittleFS data (presets, FM8 banks) from `littlefs_data/`. **Presets, samples and SoundFonts saved on the board are replaced**; settings (NVS) are kept. To update a board without touching its data, use `idf.py flash` and `python flashweb.py`.

A board flashed with version 0.44 or older has another memory layout. `python tools/migrate_partitions.py [<COM-Port>]` moves it to the current one and keeps presets, samples and settings; it first saves the whole flash to a backup folder.

`python tools/deploy.py` builds the same merged image as in option A for the board chosen in menuconfig (`build/EspressiveSynths-<board>.bin`). `python tools/deploy.py --all` builds release images for all boards except Custom; the JC boards exist with both ESP32-P4 silicon generations and get one image each (`<board>_v1`, `<board>_v3`), because an image built for v3.x does not boot on a v1.x chip and vice versa.

On boards with an ESP32-C6 co-processor, the C6 firmware is built from `coprocessor_fw` and pushed from the P4 over the ESP-Hosted link. See [Co-processor firmware](#co-processor-firmware).


### First start

1. Without stored Wi-Fi credentials (or if the network is not reachable) the board opens an access point named **ESPRESSYNTH by Jolabi** with a captive portal (the name comes from `WIFI_CAPTIVE_PORTAL_SSID`). Join it; a gateway page such as `http://192.168.4.1/` opens.
2. Enter your home network under **File > Settings**. The access point switches off once the board is connected.
3. Open `http://espressynth.local/`. If your network does not resolve that name, find the board's IP address in your router, the serial monitor, or the `wifi` CLI command, and open `http://<ip>/`.
4. The default template is a playable voice. Plug in a MIDI keyboard and play.

The project website, [espressynth.jolabi.de](https://espressynth.jolabi.de/), has a guide with all features and the browser flasher.

## The web editor

![FX & Masteroutput page with delay, reverb and hardware outputs](documentation/images/fx-chain.png)

*FX & Masteroutput page: the voice buses run through delay and reverb into the hardware outputs and the in-browser preview.*

Each preset has at least two pages. **Sound Generation** holds the per-voice graph and ends in a *To Master* node with 8 audio buses. **FX & Masteroutput** is the shared master section that carries those buses through the effect chain to the outputs. The status bar shows master volume, BPM, the active MIDI device, free memory, load per core and audio underruns.

![Add Node picker](documentation/images/add-node.png)

*Right-click on empty canvas to open the node picker.*

The [web editor guide](documentation/WebEditor.md) covers menus, canvas controls, settings and the file explorer. Every node also has a help page inside the editor.

### Nodes

| Group | Nodes |
| --- | --- |
| MIDI | Midi-In, Midi-Filter, Midi-Out |
| Generators | Oscillator (with supersaw, FM and feedback), FM8 (DX7 voices, SysEx import, Dexed-style editor), Wave Player, Sampler (with editor), Hammond, SoundFont Player |
| Modulators | ADSR, DX Envelope, LFO, Random, Chaos, Wavetable (with editor), DeTune, Clock, Step Arpeggiator, Drum Sequencer, Monoflop, Sample & Hold, Slew, Burst Generator |
| Filters | Filter, Curtis Filter, Comb Filter, ESP-EQ, Graphic EQ |
| Control | Knob, Button, Up/Down Button, Switch, Multiplexer, Output Switch, Output Multiplexer, Const, Master Volume |
| Math and logic | Adder, Multiplier, Divide, Frequency Divider, Counter, Abs, Value Mapper, Quantizer, Logic AND/OR/XOR/NOT |
| Effects | Reverb Light, Chorus, Delay, Bitcrusher, Wave Folder, Overdrive, Envelope Follower, Pan |
| Mixing and output | Gain, Mixer, Linked Input/Output (1, 4 or 8 channels) |
| External audio | Audio-Out, USB-Out, ES8311-Out, Speaker-Out (CrowPanel), External I2S-Out, External I2S-In, Mic-In |
| Meters and misc | Annotation, Debug, Voltmeter, VU Meter, Oscilloscope, Spectrum |
| External hardware | CV-In, CV-Out, Digital-In, Digital-Out, RGB LED |

### Build patches with an AI assistant (MCP)

The editor can be driven by Claude Code, Claude Desktop or any other MCP client. The assistant adds nodes, draws cables, sets parameters, plays notes and saves presets. MCP is off by default and protected by a token. See [documentation/MCP.md](documentation/MCP.md) for setup and the safety rules.

## The touch display

On boards with a touch display you play and control the synthesizer right on the device. The layout editor (**Edit > Edit UI Layout**) decides which faders, sliders, pads, envelopes and sequencers a page holds; without a layout the controls are arranged automatically. The pictures were taken on the JC1060P470C (7", 1024x600), without the status line at the bottom.

<table>
<tr>
<td width="50%"><img src="documentation/images/display/effects.png" alt="Nine sliders for chorus, delay and reverb and a VU meter"><br><em>Effects: chorus, delay and reverb with a VU meter</em></td>
<td width="50%"><img src="documentation/images/display/live.png" alt="Six faders, 16 drum pads and a keyboard"><br><em>A page of your own with faders, drum pads and keyboard</em></td>
</tr>
<tr>
<td width="50%"><img src="documentation/images/display/keyboard.png" alt="Keyboard with strips for pitch bend and modulation"><br><em>Play page, part of every preset</em></td>
<td width="50%"><img src="documentation/images/display/sequencer.png" alt="Grid of the drum sequencer"><br><em>Drum sequencer: tap steps, drag their level</em></td>
</tr>
</table>

## Audio and latency

Audio runs at a fixed 44.1 kHz. Output latency is the sum of two stages, both set in menuconfig under **Application Features > Audio Subsystem**:

| Stage | Setting | Default | Time |
| --- | --- | --- | --- |
| I2S DMA ring | `AUDIO_I2S_DMA_DESC_NUM` x `AUDIO_I2S_DMA_FRAME_NUM` | 3 x 128 frames | 8.7 ms |
| Synth render block | `AUDIO_SYNTH_BLOCK_SIZE` | 128 samples | 2.9 ms |

That gives roughly 11 ms from a USB-MIDI note-on to sound (calculated). The render task keeps to its time budget per block; the status bar's *Underruns* counter should stay at 0. How the defaults were chosen and measured: [documentation/audio-latency.md](documentation/audio-latency.md). RAM use and PSRAM placement: [documentation/memory.md](documentation/memory.md).

### How many voices

The synth engine has one CPU core almost to itself and runs there with a higher priority than display, network and web editor, which live on the other core. Nodes without a signal rest until something reaches them. Measured on the JC1060P470C (ESP32-P4 v1.3, 360 MHz), share of the time budget per block:

| Patch | Load | Highest number of voices |
| --- | --- | --- |
| *In The Air*, nothing playing | 7 % | |
| *In The Air*, pattern sequencer + 12 voices | 42 % | |
| 3 oscillators, 2 envelopes, Curtis filter and chorus per voice, plus delay and reverb | 67 % with 12 voices | 16 without dropouts (91 %) |
| 2 FM oscillators and a wavetable per voice, same filter and effects | 80 % with 12 voices | 14 without dropouts (94 %) |
| 2 Hammonds with all 9 drawbars per voice, same filter and effects | 78 % with 10 voices | 12 without dropouts (92 %) |

Put effects such as chorus, delay and reverb on the FX page: there they run once, on the Sound Generation page once per voice. Details: [documentation/audio-latency.md](documentation/audio-latency.md#cpu-load-of-the-engine).

A WM8960 or ES8388 is adjusted under **Codec controls** in **Settings > Hardware > Audio & I2C**: input, input gain, mic boost and bias (WM8960), ADC volume, headphone and speaker level. Changes work at once and are kept on the device, not in the preset. **Scan I2C** in the same dialog lists every address that answers, which quickly shows a wiring fault.

## Reliability

- **Safe start.** When the Wi-Fi co-processor cannot be reached with the boot preset, two starts in a row do not finish, or a finger rests on the touch screen at boot, the device starts without any preset and stays reachable. Nothing in your presets is changed. Details in `main/features/synth/SafeStart.h`.
- **Parameter journal.** Changes made on the device (knobs and buttons on the touch screen, with no browser open) are kept in a journal next to the preset. The editor applies them and writes them into the preset when autosave is on.
- **Deferred preset writes** (`PresetWriteCache`): saves from the browser are parked in PSRAM and written once the audio output has been silent for a moment, because flash writes cause dropouts while playing. A power loss during an uninterrupted performance loses the pending save.

### After a crash

If the firmware crashes, hangs or restarts because the supply voltage is too low, the display and the editor say so after the restart. The last report stays under **Settings > Last crash**, where the editor also downloads the core dump. Evaluate it in the ESP-IDF environment with the ELF file of exactly that build:

```powershell
python -m esp_coredump --chip esp32p4 info_corefile -t raw -c espressynth-coredump.bin build/ESP32P4_Espressynth.elf
```

`tools/deploy.py` keeps the ELF of every image as `build/espressynth-<image>-<version>.elf`. The dump holds parts of the memory, possibly including the Wi-Fi password: do not post it publicly.

## Configuration

There is exactly one configuration: the `sdkconfig` in the project root, edited with `idf.py menuconfig`. Always build with plain `idf.py build`: no `-B` build folders, no alternative `SDKCONFIG` files, no per-board `SDKCONFIG_DEFAULTS`. `sdkconfig.defaults` only seeds a fresh `sdkconfig`.

The board is picked under **Espressynth > Board Configuration > Target Board**, and the board derives everything its hardware fixes (see `main/Kconfig.projbuild`):

- Fixed pins have no input field on the built-in boards, so switching boards cannot leave the previous board's pins behind. Only the Custom board exposes all of them.
- Hardware a board lacks disappears from the menus (for example Ethernet on boards without a PHY).
- Fixed panels only offer their own display type and resolution.
- Add-on hardware is not in menuconfig. Its pins and switches are set in the web UI, checked against the pins the board, USB, I2C0, the console, the GPIO table and the LED string use, and stored in NVS (`main/features/io/hardware_settings.hpp`). They survive firmware, web UI and LittleFS updates, but not a full flash erase or flashing the merged image. I2S ports are assigned automatically. A safe start leaves the add-on hardware off for that boot and keeps the values.
- Features stay switchable on every board: audio, SD card, Wi-Fi/BLE, web server, USB host/device classes, I2C.
- Pins owned by other components (ESP-Hosted SDIO, console channel) are checked at compile time with `static_assert`, so a wrong leftover value fails the build with a pointer to the menuconfig entry.

### Co-processor firmware

Wi-Fi and BLE run on an ESP32-C6 attached over SDIO (ESP-Hosted). Build its firmware and stage it on the P4:

```powershell
cd coprocessor_fw
idf.py set-target esp32c6
idf.py build
build_and_stage.bat <COM-Port>
```

The image is written to the P4's `slave_fw` partition. At boot, the P4 compares versions and pushes the image to the C6 if needed. More in [coprocessor_fw/README.md](coprocessor_fw/README.md).

## Command line

A console (`esp_console`) is available over UART, USB Serial/JTAG or USB CDC. Commands include `top`/`htop`, `mem`, `uptime`, `version`, `chipinfo`, `wifi`, `eth`, `ble`, `usb`, `audio` (volume, mute, `tone` test generator), `i2c-scan`, `backlight`, `lvgl`, `df`, `fs`, `ping`, `coprocessor` and `reset`. Type `help` for the full list.

## Project layout

```text
ESP32P4_Espressynth/
├── main/
│   ├── audio/engine/    node-graph synth engine (nodes/, ports, graph builder, presets)
│   ├── boards/          board definitions: pins, panels, peripherals
│   ├── features/        audio, ble, display, ethernet, filesystem, hosted, io,
│   │                    sd_card, synth (manager, web API, presets), usb, web, wifi
│   ├── cli/             console commands
│   └── Kconfig.projbuild
├── components/          msfa (DX7 core), tiny_soundfont, crow_rgb_lcd, tinyusb, ...
├── data/                web editor (index.html, static/js, help pages), packed and flashed to the www partitions
├── littlefs_data/       seed data: presets, FM8 banks, samples, soundfonts
├── coprocessor_fw/      ESP32-C6 co-processor firmware
├── eezstudio/           former EEZ Studio layout of the touch UI (reference only, not compiled)
├── tools/               deploy.py, latency test, run_tests.mjs with all tests
├── documentation/       guides, board data sheets, website
└── partitions.csv       16 MB flash: two app slots with their web files, slave_fw, littlefs
```

The firmware is split by feature. Time-critical audio and USB data paths run on `AUDIO_CORE`, everything else (network, HID, display, CLI) on `MAIN_CORE`. The web editor lives in its own partitions, so you can update it without rebuilding the firmware. `flashweb.py` writes it.

## Tests

```powershell
npm install --prefix tools
npx --prefix tools playwright install chromium
node tools/run_tests.mjs            # everything
node tools/run_tests.mjs native     # only the files with "native" in their name
```

The tests are in `tools/audio_engine_parity`:

- `run.mjs` checks the browser preview engine against the firmware's node formulas. It renders offline in headless Chromium, so it needs no speakers.
- `*-native.test.mjs` compile parts of the firmware for the PC and run them. They need a C++ compiler (Visual Studio Build Tools on Windows, `c++` elsewhere).
- `*-ui.test.mjs` open the web editor in headless Chromium against a simulated device.

## Documentation

- [Web editor guide](documentation/WebEditor.md)
- [MCP: build patches with an AI assistant](documentation/MCP.md)
- [Audio latency](documentation/audio-latency.md)
- [Memory budget of the audio engine](documentation/memory.md)
- [Boards and Audio HAT wiring](documentation/Boards)
- [Build Your Own Synthesizer](documentation/Espressynth-Build-Your-Own-Synthesizer.md): script for the project video
- [Project website](https://espressynth.jolabi.de/): features, flashing and custom firmware (German and English)

## What's new

Recent changes (full list in [ChangeLog.MD](ChangeLog.MD), written in German):

- Much faster synth engine: the *In The Air* preset with sequencer and 10 voices needs 39 % of the audio core instead of 91 %, and 7 % when nothing plays. Drawing on MIPI displays no longer disturbs the sound.
- MIDI clock in and out, Midi-Out node, USB MIDI to a computer, Program Change for presets.
- Keyboard and pads on the touch display, layout editor for the display pages.
- Rotary encoders, buttons and pots as hands-on controls.
- New nodes: Quantizer, Random, Chaos and Slew.
- MCP server: AI assistants can build and play patches through the editor.
- Parameter journal for knobs and buttons changed on the device.
- Add-on hardware (WM8960 and ES8388 codecs with live codec controls, I2S DACs and amps, PDM microphone, second I2C bus, CV modules) is set up in the web UI instead of menuconfig and works with the ready-made images.
- Lower audio latency (about 11 ms note-on to sound) and no boot underruns.
- New Midi-In node with key filtering, FM8 (DX7) widget with a Dexed-style editor, drum sequencer, multi-pattern step arpeggiator and more modulators.
- Support for the Elecrow CrowPanel Advanced 5" and a WS2812 RGB LED node.
- Browser preview brought in line with the firmware, with a parity test suite.
- Release images and web flashing through `tools/deploy.py`.
- The MDA Piano node was removed.
- The project now carries a license (Apache-2.0).

## License

Espressynth is licensed under the [Apache License 2.0](LICENSE); see also [NOTICE](NOTICE).

Third-party components (msfa, TinySoundFont, LVGL, littlefs, WM8960 driver and others) keep their own licenses, listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). That file also names the source of the bundled DX7 voice banks: they are not covered by Apache-2.0, and all rights remain with Yamaha and the original authors.
