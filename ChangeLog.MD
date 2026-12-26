# Changelog

Alle nennenswerten Änderungen an diesem Projekt werden in dieser Datei dokumentiert.

## [Unreleased]

- Spielen am Touch-Display: Der neue Klavier-Knopf in der Seitenleiste öffnet eine Spielseite, die bei jedem Preset gleich funktioniert. Noch einmal tippen führt zurück.
  - „Keys“: 1–3 Oktaven, Oktavwahl, Streifen für Pitch Bend und Modulation. Mit dem Finger über die Tasten wischen spielt ein Glissando.
  - „Pads“: 4×4 als Drums (ab MIDI-Note 36) oder in einer Tonleiter. „Edit“ ändert Note und Name jedes Drum-Pads.
  - Bis zu fünf Finger gleichzeitig. „Hold“ hält Töne, bis man sie noch einmal antippt, das Preset wechselt oder Panic drückt.
  - Anschlagstärke nach Position (unten laut) oder fest 100, MIDI-Kanal wählbar. Die Einstellungen liegen auf dem Gerät, nicht im Preset.
- Layout-Editor: neue Elemente „Keyboard“ und „Pads“, bis zu vier je Seite, mit eigenem Kanal, eigenen Noten und Farben.
- Klaviatur im Web-Editor: Leiste am unteren Rand über das Klavier-Icon oder View > „Show Keyboard“. Spielbar mit Maus oder PC-Tastatur (A–K weiß, W–U schwarz, Y/X Oktave), mit Hold, Pitch Bend und Modulation.
- Bricht die Verbindung zu einem Browser ab, beendet das Gerät dessen gehaltene Töne und setzt sein Pitch Bend zurück. Fällt das Netz weg, dauert das rund 11 Sekunden.
- Touch-Abfrage: auf der Spielseite alle 10 ms (gemessen; bisher im Mittel 20, höchstens 45 ms), auch während das Display zeichnet. Beim Spielen mit laufendem Sequencer lief der Audioausgang im Test nie leer.
- Spielseite, Pads und Touch-Abfrage sind nur auf dem JC1060P470C getestet, und dort mit simulierten Fingern. Auf den anderen Boards mit Touch-Display **nicht auf Hardware getestet**.
- Presets am Touch-Display verwalten:
  - „Save as“ in der Preset-Liste speichert den Klang mit allen verstellten Reglern unter neuem Namen und lädt ihn. Das bisherige Preset behält seinen gespeicherten Stand. Nodes und Kabel, die nur im offenen Browser geändert und noch nicht gespeichert sind, fehlen in der Kopie.
  - „•••“ an jeder Zeile: Load, Rename, Duplicate und Delete (mit Rückfrage). Wird das geladene Preset gelöscht, lädt das nächste in der Liste.
  - Suche über Name, Beschreibung und Autor. Die Liste zeigt 256 statt 32 Presets, das geladene ist hervorgehoben.
  - Ein Hinweis nennt den Grund, wenn etwas nicht geht, zum Beispiel ein vergebener Name oder voller Speicher.
- Presets sind überall gleich sortiert, alphabetisch ohne Groß-/Kleinschreibung: Display, Vor/Zurück (auch per MIDI) und Browser. Vor/Zurück erreicht alle Presets, bisher nur die ersten 32. Das Display zeigt jetzt den Dateinamen statt des Titels im Preset.
- Web-Editor: Die Preset-Auswahl folgt sofort, wenn am Gerät oder in einem anderen Browser ein Preset gespeichert, umbenannt oder gelöscht wird. Bei vielen Presets war die Liste bisher unvollständig (Antwort auf 1 KB begrenzt).
- Touch-Display (JC1060P470C): Große Flächen werden in Streifen mit kurzen Pausen gezeichnet. Scrollen in der Preset-Liste stört den Ton kaum noch (gemessen: 428–514 Underruns bei vier Wischbewegungen, jetzt 6–10).
- Vier neue Nodes:
  - Quantizer (Math): zieht eine CV auf die Töne einer Tonleiter. 13 Skalen oder eigene Auswahl über zwölf Tasten, Grundton, Transponieren und Skala auch per CV, Triggerausgang bei jedem neuen Ton.
  - Random (Modulator): Zufallsspannung und Zufallsgate, frei laufend oder getriggert, als Loop mit 2–16 Schritten, der sich langsam verändern kann. Der Seed liegt im Preset.
  - Chaos (Modulator): Lorenz- oder Rössler-System mit drei Ausgängen.
  - Slew (Modulator): begrenzt, wie schnell sich eine CV ändert, linear oder exponentiell.
  - Random und Chaos laufen je Stimme eigenständig oder mit „Global“ für alle gemeinsam.
- Neues Preset „Random Garden“: spielt mit den neuen Nodes von allein.
- Update über den Browser: Settings > Update installiert eine `.update`-Datei oder sucht auf Klick bei jolabi.de. Firmware und Web-Dateien kommen in den unbenutzten von zwei Plätzen, danach startet das Gerät neu. Startet die neue Version nicht richtig, kehrt es von selbst zur alten zurück; „Back to …“ geht von Hand. Das Touch-Display zeigt den Fortschritt.
  - Neue Flash-Aufteilung (`partitions.csv`): einmal per Kabel nötig. `tools/migrate_partitions.py` stellt ein Gerät um, behält Presets, Samples und Einstellungen und sichert vorher den ganzen Flash. Der Datenbereich schrumpft von 7,4 auf 3,9 MB.
  - Web-Dateien liegen gepackt im Flash und werden gepackt gesendet; der Editor lädt schneller.
  - `tools/deploy.py` erzeugt zu jedem Image eine Update-Datei, bei `--all` auch `updates.json` für die Homepage.
  - Dieselbe Co-Prozessor-Firmware wird beim Start nur noch einmal übertragen. Bisher konnte eine abweichende Version eine Neustart-Schleife auslösen.
- Layout-Editor für das Touch-Display: Edit > „Edit UI Layout“ für den aktiven Tab. Slider, Buttons, Up/Down, VU-Meter, Labels und Navigationsbuttons frei platzieren, mit Raster, Ausrichten, Farben und den einkompilierten Schriftgrößen. Das Layout liegt im Preset (`lcdLayouts`) und wird beim Speichern sofort auf dem Display übernommen, ohne dass gehaltene Noten abreißen. Seiten ohne Layout werden wie bisher automatisch angeordnet.
  - Zoom (25–400 %), Undo/Redo, Icons in Toolbar und Palette. „Save“ lässt den Editor offen, geschlossen wird mit X oder Esc.
  - Toolbar, Palette, Seitenfläche und Properties sind als eigene Bereiche abgesetzt.
  - Neues Element „Box“ (Fläche oder Rahmen zum Gruppieren), Ebenen (ganz vorn/hinten, eine vor/zurück, Feld „Layer“), Elemente dürfen über den Seitenrand ragen, Kartenhintergrund abschaltbar.
  - Liste „Layers“ mit allen Elementen der Seite als Baum, darüber sind auch verdeckte Elemente erreichbar.
  - Auswahl per Rahmen, Alt+Klick für verdeckte Elemente, Doppelklick auf eine Box für ihren Inhalt.
  - Slider wahlweise als Bar oder Mischpult-Fader; Name unten, oben oder ausgeblendet; Wert abschaltbar.
  - Up/Down-Widgets erscheinen auf dem Display (auch in der automatischen Anordnung) und sind dort bedienbar. Ihr Wert wird wie bei Knob und Button gesichert.
  - VU-Meter als LED-Segmente mit dB-Skala (−48 bis 0 dB) und Spitzenanzeige. Die Engine berechnet den Pegel, sobald ein VU-Widget im Preset liegt.
  - Neue Elemente: Grid des Pattern Sequencers, Regler des Step Arpeggiators, Kurve von ADSR und Envelope. Frei in der Größe und am Display bedienbar (tippen, wischen, Velocity ziehen, Punkte ziehen). Punkte und Schritte mit Kabel sind gesperrt. Der gespielte Schritt läuft mit, auf Hüllkurven ein Punkt mit der zuerst gespielten Note; beides pro Element abschaltbar. Doppeltippen auf eine Hüllkurve öffnet sie groß mit allen Werten. Änderungen bleiben auch ohne Browser erhalten.
  - `/api/version` meldet `display` (Auflösung, Seitenfläche, Schriftgrößen), `POST /api/preset` kennt `layout=1`.
  - Konsole: `lvgl drag <x> <y> <x2> <y2>` simuliert einen Finger, `lvgl screenshot` funktioniert auch auf MIPI-Displays (getestet auf JC1060P470C).
- Web-Editor: Jeder Eintrag der Menüs File, Edit und View hat ein Icon. „Edit UI Layout“ steht im Edit-Menü ganz oben, und neben „Autosave“ öffnet ein Icon-Button den Layout-Editor für den aktiven Tab.
- Web-Editor: Das Edit-Menü ist vollständig: Undo, Redo, Copy, Paste, Duplicate (Strg+D), Select All (Strg+A) und Delete, mit Tastenkürzeln. Undo und Copy waren bisher ohne Funktion. Die Pfeiltasten verschieben ausgewählte Nodes um 20 px, mit Shift um 1 px. Hinter einem offenen Dialog bleibt der Canvas jetzt unverändert.
- Web-Editor: Undo reicht nicht mehr über einen Presetwechsel hinweg. Bisher wurde dabei der Inhalt des vorigen Presets unter dem Namen des neuen gespeichert.
- Web-Editor: Lehnt das Gerät das Speichern oder Laden eines Presets ab, erscheint eine Meldung mit dem Grund, nicht nur ein Eintrag im Log.
- Hilfeseiten für MIDI-Filter, Comb Filter und Counter.
- Neue Widgets „Link In 2×“ und „Link Out 2×“ neben den Varianten mit 1, 4 und 8 Kanälen.
- Touch-Display: Popups (Hüllkurve groß, Info, Pages, Bluetooth, WiFi-Netze) dunkeln den Bildschirm nicht mehr ab und bauen sich in Streifen auf und ab; ebenso Bildschirmwechsel (Settings, WiFi, MIDI Controls), Seitenwechsel und die Preset-Liste. Das Öffnen und Schließen knackt damit nicht mehr im laufenden Ton (gemessen: 42/22 Underruns beim großen Hüllkurven-Popup unter Last, jetzt 0/0).
- Touch-Display: Die Buttons rechts sind jetzt kompakte Icons: Preset zurück/vor, Seiten, Speichern, Settings und Panic (schreiendes Gesicht, bisher unten rechts). Der Name der Seite steht neben dem Preset-Namen, ein Tipp darauf öffnet die Seitenauswahl. Ein Tipp auf „ESPRESSYNTH“ zeigt Version, Git-Commit und erkannte I2C-Geräte wie im Browser. Settings ist jetzt eine Übersicht mit einem Button je Thema: „WiFi“ führt auf eine eigene Seite, „Bluetooth“ öffnet die Suche nach BLE-MIDI-Keyboards, mit Verbinden, Trennen und Auto-Connect, und „MIDI Controls“ lernt Controller für Presetwechsel, Tempo und Lautstärke an und stellt die Gesamtlautstärke ein. Die Suche liest jetzt auch Namen, die Geräte erst auf Nachfrage senden. Nach dem Start und nach jedem Presetwechsel erscheint der erste Tab.
- Touch-Display: keine Farbverläufe mehr (Hintergrund, Buttons, Karten, Kopfzeile, Tastatur).
- Touch-Display: Buttons zeigen ihren Zustand jetzt auch, wenn sie im Browser oder per MIDI geschaltet werden.
- Touch-Display: Nach einem Presetwechsel zeigen Regler und Buttons die zuletzt gesicherten Werte statt der Werte aus der Preset-Datei.
- Touch-Display: Das Vorladen der übrigen Seiten zeichnet die sichtbare Seite nicht mehr jedes Mal neu. Das senkt die Underruns beim Neuaufbau (Seite mit großen Slidern auf dem JC1060P470C: von rund 43 auf 2–4).
- Zusatzhardware wird jetzt zur Laufzeit in der Web-UI eingerichtet (Settings > Hardware > Audio & I²C) statt in menuconfig: WM8960, I2S-DAC/Verstärker, PDM-Mikrofon, I2C1, ADS1115 und GP8413. Alle Treiber sind in jedem Image enthalten, WS2812 und GPIO ebenfalls. Pin-Konflikte werden beim Speichern abgelehnt, die Werte liegen im NVS und gelten nach einem Neustart.
  - **Wer WM8960, NS4168, PDM-Mikrofon oder I2C1 bisher in menuconfig eingestellt hatte, muss die Pins einmal in den Settings eintragen.** Die zugehörigen Kconfig-Optionen gibt es nicht mehr. Die fest verbaute Hardware des CrowPanel läuft ohne Einstellung.
  - Der externe Audio-Chip wird in einer Liste ausgewählt: I2S-DAC/Verstärker ohne I²C (PCM5102, MAX98357A, NS4168), WM8960 oder ES8388. Der Dialog zeigt nur die Pins dieses Chips. Der WM8960 hat einen optionalen MCLK-Pin für Module ohne eigenen Quarz.
  - „Codec controls“ für WM8960 und ES8388: Eingang, Eingangsverstärkung, Mic-Boost und Mic-Bias (WM8960), ADC-Pegel, Kopfhörer- und Lautsprecherpegel. Sie wirken sofort und liegen auf dem Gerät, nicht mehr im Preset; Eingangswerte in alten Presets werden ignoriert.
  - „Scan I²C“ zeigt alle Adressen, die auf den aktiven Bussen antworten.
  - Widgets heißen jetzt „External I2S-Out“ und „External I2S-In“ (vorher WM8960-Out/-In) sowie „Speaker-Out“ für den eingebauten Lautsprecher des CrowPanel (vorher NS4168-Out). Lautsprecher und externer Chip laufen parallel. Vorhandene Presets funktionieren weiter.
  - Getestet auf dem CrowPanel: Einstellungen, Scan, paralleler Betrieb ohne Underruns; die Codec controls nur gegen einen simulierten WM8960. **Nur gebaut, nicht auf Hardware getestet:** ES8388, WM8960 mit MCLK-Pin, Input 2/3, PCM5102 und MAX98357A.
  - Neue Endpunkte: `GET`/`POST /api/settings/hardware`, `GET`/`POST /api/settings/codec`, `GET /api/system/i2c-scan`, `POST /api/system/restart`.
  - Fehler auf I2C1 führen nicht mehr zur Boot-Schleife.
  - CrowPanel: GPIO20 (Reset des ESP32-C6) ist als belegt eingetragen.
- MDA Piano komplett entfernt (Widget, Engine-Node, Browser-Vorschau, `components/mda_piano`, Sample-Pack `mda-piano.pack`, Hilfeseite).
- Audio: Der I2S-TX-Kanal von ES8311, WM8960 und NS4168 wird bei eingebauter Synth-Engine erst mit dem ersten Engine-Block eingeschaltet. Damit entfallen die 40–87 "Underruns" beim Booten (der DMA-Ring lief leer, bevor die Engine startete, es ging nur Stille verloren). Auf dem CrowPanel getestet (0 Underruns beim Booten); ES8311/WM8960 kompiliert, nicht auf Hardware.
- Audio-Latenz: neue Standardwerte DMA-Ring 3 × 128 Frames (vorher 6 × 240) bei Render-Block 128 (vorher in der lokalen `sdkconfig` 512). Note-Ein bis Ton sinkt von ca. 38 ms auf ca. 11 ms (berechnet), der freie interne RAM steigt um ca. 80 KB; auf dem CrowPanel keine DMA-Underruns beim Spielen, auch nicht mit parallelen Web-Downloads. Messung und Begründung: `documentation/audio-latency.md`, Testskript `tools/audio_latency_test.py`.
- Browser-Vorschau (`audio-engine.js`) an die Firmware angeglichen:
  - Filter und Curtis-Filter laufen jetzt als exakte Ports von `FilterNode.h`/`CurtisFilterNode.h` (lineares Q, 6-dB-Stufen, TPT-Kaskade mit Sättigung).
  - Reverb Light ist jetzt der Schroeder-Hall der Firmware statt eines Faltungshalls mit Zufalls-Impuls.
  - FM-Oszillator mit echter Phasenmodulation, Duty-Cycle, SuperSaw und Feedback wie `FmOscillatorNode.h`.
  - LFO: Phase wirkt wieder, Rate bis 500 Hz, Ausgang auf 0–10 V geklemmt; Wellenformen mit Firmware-Phasenlage.
  - Oszillator/Hammond/FM: Tonhöhe bei Pitch-/Tune-Kabel korrekt, Gain-Kabel mit richtigem Pegel; Hammond war 5× zu laut.
  - Bypass für Delay, Chorus und ESP-EQ; Graphic-EQ-Bypass umgeht auch den Ausgangspegel.
  - Divide, Frequency Divider, Logic OR, Value Mapper, Bitcrusher und Output Switch rechnen wie die Firmware.
  - SoundFont-Filter-Resonanz korrigiert, Gain-Eingang per Kabel möglich.
- Neuer Paritätstest `tools/audio_engine_parity` (Playwright, offline gerendert).
- Neue Browser-Einstellung „Load samples in the browser“ (Settings, nur lokal gespeichert): ist sie aus, laden Wave Player und SoundFont Player beim Seitenaufruf keine Samples – ein blinkender „Load Samples“-Button neben dem Lautsprecher lädt sie bei Bedarf nach.

## [0.31]

- Firmware-Version zentral in `main/version.h` gepflegt und in WebUI (Info-Dialog) sowie CLI (`version`-Kommando) angezeigt.
