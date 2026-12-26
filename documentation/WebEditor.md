# Web Editor Guide

The ESP32-P4 serves the patch editor from its web partition. Open `http://espressynth.local` or the device's IP address in a browser (Chrome or Edge recommended). Every change you patch in the browser is sent to the device, which rebuilds its audio graph.

Screenshots in this guide were taken on a Waveshare ESP32-P4 Wi-Fi 6 Dev Kit with WM8960 Audio HAT.

## Screen layout

![Default template on the Sound Generation page](images/help/template-sound-generation.png)

- **Menu bar** (top left): File, Edit, View and the **Preset** selector. "New / unsaved" means the current patch has no preset name yet.
- **Status bar** (top right):
  - **VOL**: master volume.
  - **Play/Stop**: starts and stops everything that follows the **Run** output of a Clock node.
  - **BPM**: master clock tempo, used by Clock, arpeggiator and sequencer nodes. With an external clock it shows the received tempo and is locked; "no clock" means that none arrives.
  - **MIDI device**: the active USB MIDI device and its connection LED.
  - **PS**: free PSRAM.
  - **Sys**: free internal heap.
  - **CPU C0 / C1**: load per core.
  - **Underruns**: audio buffer underruns. This should stay at 0.
  - **Panic**: sends all-notes-off and reloads the preset.
- **Page tabs**: each preset has at least two pages:
  - **Sound Generation**: the per-voice graph. It ends in **To Master**, which has 8 audio buses.
  - **FX & Masteroutput**: the shared master section. **Audio Outputs** delivers the 8 buses from the voice pages, and the effect chain feeds the hardware outputs.
- **Zoom indicator** (bottom right): current canvas zoom.

![Default template on the FX & Masteroutput page](images/help/template-fx-masteroutput.png)

The output nodes on the FX page depend on the board configuration:

- **ES8311-Out** and **Speaker-Out**: the audio output built into the board.
- **External I2S-Out**: the DAC, amplifier or codec selected under Settings > Hardware > Audio & I²C.
- **USB-Out**: USB audio to a computer.
- **JS Audio-Out**: preview in the browser.

## Canvas controls

| Action | How |
| --- | --- |
| Add a node | Right-click on empty canvas |
| Connect | Drag from an output jack (right side of a node) to an input jack (left side) |
| Delete a cable | Double-click the cable |
| Recolour a cable | Right-click the cable |
| Open node settings | Double-click the node |
| Rename a node | Double-click its title |
| Delete a node | × in the node header |
| Select several nodes | Drag a lasso on empty canvas, or Shift/Ctrl-click nodes |
| Select all nodes of the page | Ctrl+A |
| Move the selection | Arrow keys by 20 px, with Shift by 1 px |
| Copy, paste, duplicate | Ctrl+C, Ctrl+V (click to place the copy), Ctrl+D |
| Delete the selection | Del |
| Undo, redo | Ctrl+Z, Ctrl+Y (up to 60 steps, until another preset is loaded) |
| Zoom | Mouse wheel |
| Pan | Drag with the middle mouse button |
| Fit everything into view | Middle-click on empty canvas |

The **Edit** menu has the same actions with their shortcuts. *To Master* and *Audio Outputs* can be neither copied nor deleted.

All control signals use a 0–10 V range, like a hardware modular. Pitch follows 1 V per octave.

## Playing in the browser

The piano icon in the menu bar or **View > Show Keyboard** opens a keyboard with three octaves at the bottom of the window. The notes go to the device like those of a connected MIDI keyboard.

- Play with the mouse: click further down on a key for a louder note, drag across the keys for a glissando.
- Play with the computer keyboard while the bar is open: the row **A** to **K** plays the white keys, **W** to **U** the black ones. The two keys at the far left of the bottom row change the octave (Y and X on a German keyboard, Z and X on an English one). The keys show the letters of your keyboard. In text fields and dialogs the letters type as usual, and all Ctrl shortcuts keep working.
- **Hold** keeps notes until you press their key again. The bar also has the MIDI channel, the velocity of the computer keys, and strips for pitch bend and modulation.
- Notes end when the window loses the focus. If the connection breaks, the device ends them itself; without a network that takes about 11 seconds.

The device always plays. The browser plays along only if its sound is switched on.

## Adding nodes

![Add Node picker](images/help/add-node-picker.png)

The picker groups nodes by category:

- MIDI
- Math
- Generator
- Mixing/Output
- Modulator
- Misc
- Filter
- Effects
- External hardware
- Control
- External audio

Type in the search field and press Enter to add the first match. The **?** next to each entry opens that node's help page:

![Help page of the Oscillator node](images/help/widget-help.png)

## Node settings

Double-click a node to open its settings. Settings hold values that are not patchable inputs. For the ADSR, for example, they set the maximum time and curve of each stage:

![ADSR settings dialog](images/help/adsr-settings.png)

## LCD page layout

The display always shows the first page of a preset after loading it; saving the same preset again keeps the current page. The name of the page is next to the preset name at the top. Tap it to choose another page.

Boards with a touch display show the Knob, Button and Up/Down controls of each preset page. Without a layout they are arranged automatically in rows. To arrange a page yourself, open its tab and choose **Edit > Edit UI Layout** or click the display icon next to **Autosave** in the menu bar (also on the FX tab).

- The palette on the left lists the controls, sequencers, envelopes and VU meters of this page, plus **Label**, **Navigation Button** (jumps to another page of the preset) and **Box** (a colored area or frame to group controls; it never reacts to touch). Click an entry or drag it onto the page.
- **Keyboard** and **Pads** play notes from the page, up to four of them per page. A keyboard has a first note, 1 to 3 octaves, a MIDI channel and a velocity by position or fixed. Pads have rows, columns and either drum notes, with note and name for each pad, or a scale.
- The page area has the exact pixel size of the connected display. Without a display you choose one of the known sizes.
- Drag to move, drag the corner handle to resize. Shift-click or a frame drawn on the empty area selects several elements, a double click on a box selects it with everything that lies on it. Arrow keys move by 1 px (with Shift by one grid step), Del removes. Grid, snapping, aligning and distributing are in the toolbar.
- Elements may hang over the edge of the page. The editor shows that part darkened, the display cuts it off. At least 16 px stay on the page.
- Elements can overlap. The toolbar brings the selected ones to the front, to the back, or past the next overlapping element (Ctrl+Shift+Up/Down and Ctrl+Up/Down). **Layer** in the properties sets the exact position, 1 is at the back. Alt+click selects the element below, Alt+drag moves a covered element that is selected.
- **Layers** at the bottom left lists all elements of the page, the front one first, with the elements that lie on a box below it. Click an entry to select an element that is covered on the page (Shift-click adds it to the selection). Pointing at an entry marks the element on the page.
- Zoom from 25 to 400 % with **−**, **+** and **Fit**, or with Ctrl + mouse wheel at the pointer. Hold the middle mouse button to pan.
- Ctrl+Z undoes and Ctrl+Y redoes up to 50 steps, also across **Save** and **Reset to automatic**, until you close the editor.
- The properties on the right set position, size, text, target page, font sizes (those built into the firmware) and colors. A control higher than wide becomes a vertical slider. Its name comes from the widget.
- **Name** puts the name below or above the control, or hides it. **Show value** switches the number of sliders, buttons and Up/Down controls on or off.
- **Type** switches a slider between **Bar** and **Fader** (a mixing desk fader with cap and scale). It works on several selected sliders at once. **Background** removes the card behind a control, so that it lies directly on the page or on a box. The fader shows its value opposite the name.
- **Save** stores the layout in the preset and updates the display at once; held notes keep sounding. It saves the whole preset and leaves the editor open. **Reset to automatic** removes the layout of the page right away and also leaves the editor open.
- **X** at the top right or Esc closes the editor. It asks first if there are unsaved changes.

**Up/Down** controls have two buttons that move the value by one step; holding a button repeats the step. The value stops at both ends. Wide controls show ▼ value ▲, tall ones ▲ above and ▼ below the value.

**Sequencers and envelopes** also appear only if you place them. They show the content of the widget without its ports, in any size, each widget once per page:

- **Pattern Sequencer**: the grid of the active pattern. Tap a cell to switch it on or off. Swipe sideways to paint in the same row: the first cell decides whether cells are switched on or off, and passes on its velocity. Drag up or down to change the velocity of a cell; at 0 V the cell stays on.
- **Step Arpeggiator**: the step sliders of the active pattern. Swipe across them to draw a line. **Show Value** adds volts and note name if the columns are wide enough; while **Pitch** is connected, it shows the offset in semitones. A step with a cable is gray and cannot be moved.
- **ADSR** and **Envelope**: drag the round handles of the curve. A point with a cable on one of its inputs is a small gray dot and cannot be moved; the curve still follows the cable. In an ADSR, the end of the decay belongs to Decay and Sustain, so one cable on either of them locks it. In the browser, all values stay editable. A green dot runs along the curve with the sounding note: with a chord it follows the first note played. Double-tap the curve to open it almost as large as the display, with all values below it, for fine adjustment; close it with the X or a tap beside it.

**Playhead** is the green mark on the played step or on the envelope curve. It can be switched off for each element. Changes made on the display are kept without a browser, like those of sliders. If the elements get so small that a cell or slider is under 24 px, the editor shows a hint.

**VU meters** appear on the display only if you place them. Their segments show the level in dB from −48 to 0, where 0 dB is the range set in the widget (5 or 10 V): green, yellow from −12 dB, red from −3 dB. The highest segment stays lit for 1.5 seconds. The meter in the browser is linear, so the two look different at the same level. A meter placed before the voices are summed shows only the last played voice. The display supports up to 16 VU meters per preset.

With a layout the display shows only what you placed: a control added to the page later appears in the palette first. A layout built for a larger display than the connected one is ignored there, and the page falls back to the automatic rows. The display font has no umlauts or special characters.

### Play page

The piano button in the sidebar of the display opens a page with **Keys** or **Pads** that works with every preset. Tap it again to return. Up to five fingers play at once, and the lower you touch a key or pad, the louder the note. **Hold** keeps notes until you tap them again, load another preset or press Panic. The gear sets octaves, scale, MIDI channel and velocity. **Edit** changes the note and the name of a drum pad. These settings stay on the device and are not part of the preset.

Tap **ESPRESSYNTH** at the top right of the display for the firmware version, the Git commit, the address in the network and the detected I2C devices.

## File menu

![File menu](images/help/file-menu.png)

| Entry | What it does |
| --- | --- |
| New | Starts an empty patch: only the "To Master" link on Sound Generation and the "Audio Outputs" link on FX & Masteroutput |
| New with default template | Starts a new patch from the default template (MIDI-In → ADSR → Oscillator), plays on the device right away. Keep it with Save As |
| Save / Save As | Stores the preset on the device. Save asks for a name if the patch has none yet |
| Export / Import | Downloads the preset as JSON, or loads a JSON file from your computer |
| File Explorer | Browses the device's flash and SD card |
| Settings | Device name, MIDI controls, MIDI and clock, network, Bluetooth, update and backup |

Presets can also be managed on the touch display: tap the preset name at the top left to open the list. "Save as" stores the sound as it is now, including every changed control; "•••" on a row offers Load, Rename, Duplicate, Program number and Delete. Nodes and cables that were changed in an open editor but not saved yet are not part of a "Save as" on the display, so save in the editor first. The preset selection in the editor follows changes made on the display.

Both start presets are plain preset files in `data/static/presets/` (`empty.json`, `default.json`); replace them to change what New loads.

## View menu

![View menu](images/help/view-menu.png)

The View menu changes only how the editor looks in this browser:

- Log window
- Show Keyboard: a keyboard at the bottom, see [Playing in the browser](#playing-in-the-browser)
- Cable style: normal, sag, orthogonal or direct
- Snap to grid
- Background dots
- Per-node CPU display
- Inline oscilloscopes
- Widget opacity
- Cable thickness

## Settings

![Settings dialog](images/help/settings.png)

- **Device & Browser**: device name. It also sets the address in the network, shown below the field: "Studio Synth" is reached at `http://studio-synth.local`, and a device without a name at `http://espressynth.local`. A new name applies at once. If another device already uses the address, this one adds `-2`. *Load samples in the browser* controls whether this browser downloads sample data for its local preview.
- **Global MIDI Controls**: learn controller mappings for preset navigation, tempo and volume. The controllers for tempo and volume take over once they reach the present value, so nothing jumps; until then an arrow next to BPM or the volume shows which way to turn. On a touch display, **Settings > MIDI Controls** does the same without a browser: **Learn**, **Clear** and the master volume.
- **Network**: Wi-Fi credentials. Without a saved network, the device opens a setup hotspot.
- **MIDI & Clock**: see [below](#midi-and-clock). The same switches are on the touch display under **Settings > MIDI & Clock**.
- **Bluetooth LE**: scan for and pair BLE MIDI and HID devices. On a touch display, **Settings > Bluetooth** does the same: it searches when opened, lists known devices first, and has **Connect**/**Disconnect** and **Auto** (reconnect whenever the device is nearby). **Forget** removes a known device; a second tap confirms it. Unknown devices that send neither a name nor a type are left out there.
- **Update**: install a new version without a cable, either an `.update` file from your computer (**Choose File**) or a release from jolabi.de (**Check jolabi.de**; the device's page asks there only when you click). The editor offers to save the preset first. During the update the sound is off, the progress shows here and on the touch display, and the device restarts on its own; then the page reloads and says which version runs. Do not switch the device off meanwhile. If the new version does not start properly, the device returns to the old one. **Back to …** switches to the previous version by hand. Presets, samples and settings are kept.
- **Last crash**: only there after the firmware crashed or hung or the supply voltage was too low. It says what happened in which firmware version, until the next crash or until you delete it. **Download core dump** saves a file for developers. It holds parts of the memory, possibly including the Wi-Fi password, so only give it to people you trust. Nothing is sent by itself. The touch display shows the same details under **Settings > Last crash**.
- **Backup & Restore**: create a full system backup, or restore one.

### MIDI and clock

These settings belong to the device, not to the preset, and work at once without Save.

- **Clock source**: *Internal* uses the tempo of the preset. *External* follows incoming MIDI clock with start and stop. The first sender leads, and another one takes over after two seconds of silence. If the clock stops arriving, the last tempo goes on. Start and Continue both begin at step one.
- **Send clock**: sends MIDI clock, start and stop to everything that is connected.
- **Send played notes**: sends what you play on the display's Play page, on pads and on the browser keyboard.
- **MIDI thru**: passes incoming MIDI on to the other connections, never back to the sender.
- **CC feedback**: sends the values of learned controls back to the controllers. Some keyboards crash from it.
- **Program Change selects preset**: an incoming Program Change loads the preset with that number, on all channels or on the chosen one. A number without a preset does nothing. The patch receives the message as well.
- **Program numbers**: the number of each preset, 1 to 128. **Number all** numbers them in the order of the list. Some programs count from 0: there, 0 selects number 1. The numbers stay on the device, follow a renamed preset and are part of the system backup.
- **USB port**: *Console and flashing* or *MIDI to a computer*. The change takes effect after a restart. As a MIDI port it also offers a serial console, but flashing over the cable needs **Restart for flashing** first: the port is the console for one start, then MIDI again. The CrowPanel does not have this setting.

A Pattern Sequencer or Step Arpeggiator without a BPM cable follows this clock. With a BPM cable it runs on its own. To start a sequencer with **Play**, connect **Run** of a Clock node to its **Gate**. Notes that follow an external clock come a constant 12 ms or so after it, because of the audio buffer.

The **Midi-Out** node sends notes and controllers from the patch to other instruments.

### Controls: encoders, buttons and pots

Up to 16 rotary encoders, push buttons and pots can be wired straight to the device. **Connect pots to 3.3 V only, never to 5 V: 5 V on a pin destroys the chip.**

| Part | Wiring |
| --- | --- |
| Rotary encoder, bare (EC11) | A and B to two free pins, the middle pin C to GND. Push button: one side to a free pin, the other to GND |
| Rotary encoder module (KY-040) | CLK and DT to two free pins, SW to a third, + to 3.3 V, GND to GND |
| Push button | One side to a free pin, the other to GND |
| Pot (about 10 kΩ) | The outer pins to 3.3 V and GND, the wiper to an analog pin |
| Pots on a plain ADS1115 | Module at 3.3 V on an I²C bus, the wipers to A0 to A3. Switch on **ADS1115 for pots** under **Audio & I²C** and restart; not together with the DFRobot CV input |

Set them up under **Settings > Hardware > Controls**: add an element, then select its pins. Pins that are in use are locked. Pins marked *boot pin* are read at power-up: they work, but a button held there while the device starts can keep it from booting. Changes work at once, and the list shows every movement, so the wiring can be checked right there. If an encoder runs the wrong way, tick **Invert direction**; if it needs two detents for one step, change **Pulses per detent**. **Calibrate** teaches the device both ends of a pot.

What an element does:

- **Open page** (default): the elements move the knobs and buttons of the page on the display, one after the other in reading order. A small tag such as *P1* marks these controls. The switch at the top of the dialog turns this off.
- **Learned**: click **Learn** in the settings of a Knob, Button, Up/Down Button, Switch or Output Switch and move the element. This is stored in the preset and goes before everything else. A control can have a MIDI controller and an element at the same time. **Clear** removes both. On the display the same is under **Settings > Panel**.
- **A device function**: preset, page, Master Tempo, Master Volume, Play/Stop or Panic. Chosen in the dialog and valid for all presets.

One detent of an encoder is one step of 127, up to eight when turned quickly, and a tenth while it is pushed in. In value lists it is one entry. A push without turning brings back the saved value. A pot takes over once it reaches the present value; an arrow shows the way until then.

The wiring is kept on the device and is not part of a backup.

## File Explorer

![File Explorer](images/help/file-explorer.png)

The File Explorer browses two volumes:

- **Flash LittleFS**: presets, samples, SoundFonts, FM8 banks and system files.
- **SD Card**: shown if a card is inserted.

Use **Upload** to copy files onto the selected volume.
