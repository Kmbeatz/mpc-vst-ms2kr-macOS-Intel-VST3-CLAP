# MS2000R Studio Edition — macOS Intel (x86_64) VST3 & CLAP

Native macOS Intel (`x86_64`) VST3 & CLAP port and custom studio edition of the cycle-accurate KORG MS2000R hardware synthesizer emulation.

- **Original Emulator Core & Base Project:** `Tuth (ms2000r-emu) & sd88me` (`mpc-vst-ms2kr`)
- **macOS Port & Custom Studio Mods:** **KMBeatz 61**


## Screenshots
<img width="990" height="781" alt="grafik" src="https://github.com/user-attachments/assets/909de977-6aab-4e5d-a04b-dfa53e8d5b00" />
<img width="992" height="400" alt="grafik" src="https://github.com/user-attachments/assets/254f2be5-0cc8-49e8-b4a6-7b0472388c75" />

![MS2000R Studio Edition Screenshot 3](docs/screenshot_3.png)

![MS2000R Studio Edition Screenshot 4](docs/screenshot_4.png)

![MS2000R Studio Edition Screenshot 5](docs/screenshot_5.png)

---

## Included Custom Studio Features

### 1. macOS Port & DAW Integration
- Native macOS Intel (`x86_64`) **VST3** and **CLAP** builds (tested in FL Studio macOS).
- Full DAW project & preset state save/recall (32 synth knobs, custom banks, FX rack, wheels, and arpeggiator settings).
- Live automation sync with temporary `0–127` MIDI value readout on knob turn.
- **Persistent MIDI Learn (`ML`):** CC assignments are automatically saved across projects (`~/Music/MS2000R/midi_map.txt`).
- **Direct 24-Bit WAV Recorder (`REC`):** Records live output directly into `~/Music/MS2000R/Recordings/` and reveals the file in macOS Finder upon stop.
- **Plug & Play ROM Selector (`ROM`):** One-click folder selection for `flash.bin` and `boot-362.bin`.

### 2. 3D Hardware UI, Compact Mode & Performance
- **3D Rotary Knobs** with cached bitmap rendering, double-click reset, and **4 selectable Studio Themes** (`Classic Blue`, `Stealth Dark`, `Silver Rack`, `Cyber Neon`).
- **Compact Preset Strip Mode (`MIN`):** Folds down the lower 32-knob panel into a slim preset/bank rack strip (and expands back anytime).
- **Live LCD Oscilloscope & Stereo VU Meter** integrated directly inside the green 2×16 LCD frame.
- **3D Performance Keybed (`KEY`):** Foldable 3-octave keyboard with spring-loaded Pitch Bend and Mod Wheels.
- **Smart Auto-Idle CPU Saver:** Drops idle CPU usage to ~6% during silence with zero-latency (`0 ms`) wake-up.

### 3. Patch Browser, Favorites & Sound Design
- **48-Slot Patch Browser:** 6×8 tile grid with live search, category filter chips (`BASS`, `LEAD`, `PAD`, `ARP`, `SEQ`), and bank tabs (`A–H`).
- **Favorites System (`FAV`):** Star presets via the header button or right-click on any tile (`FAVS` filter tab).
- **User Soundbank Library:** Auto-archives imported `.syx` / `.mid` banks in `~/Music/MS2000R/UserBanks/` with direct patch/bank export, delete, and Finder reveal.
- **Sound Design Tools:** `INIT PATCH` (clean saw), `MUTATE`, `RANDOM`, `A/B Compare`, and **20-Step Undo/Redo**.

### 4. Pro Arpeggiator, Mod Sequencer & Master FX Rack
- **Sample-Accurate Arpeggiator (`ARP`):** DAW BPM sync or manual tempo, **1–8 octaves**, 6 directions, swing, gate length, 3D LED step pads with live playhead, and `LOCK ARP`.
- **3-Track 16-Step Modulation Sequencer (`SEQ`)** with randomize and reset tools.
- **9-Slot Post-DSP Master FX Rack (`FX`):** `Tape Drive`, `Sub Bass`, `Bitcrush`, `Stereo Wide`, `Sync Tremolo`, `Stereo Chorus`, `Sync Delay` (BPM-synced + `OFF`), `Hall Reverb`, `Unison Fat`, `LOCK FX`, True-Bypass at `0%`, and **Dual Performance Macros** (`BUILDUP` & `SPACE`).
- **Pro Synth Controls:** NI-style `PANIC (!)` button, 4 Velocity Curves (`Linear`, `Soft`, `Hard`, `Fixed 127`), and Sylenth1-style `Mono Legato & Glide`.

---

## Installation (macOS)
1. Copy `MS2000R.vst3` to `~/Library/Audio/Plug-Ins/VST3/` and `MS2000R.clap` to `~/Library/Audio/Plug-Ins/CLAP/`.
2. Remove macOS quarantine attributes if needed:
   ```bash
   xattr -cr ~/Library/Audio/Plug-Ins/VST3/MS2000R.vst3 ~/Library/Audio/Plug-Ins/CLAP/MS2000R.clap
   ```
3. Open the plugin in your DAW, click **`ROM`**, and select the folder containing your KORG MS2000R ROM files (`flash.bin` and `boot-362.bin`).

---

## Build from Source (macOS Intel)
Requires CMake, Ninja, Xcode Command Line Tools, and local copies of JUCE and `clap-juce-extensions`:
```bash
cmake -B build_mac.nosync -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build_mac.nosync --config Release
```

---

## Legal & Trademark Disclaimer
- **Trademarks:** *KORG* and *MS2000R* are registered trademarks of KORG Inc. This project is an independent, non-commercial open-source emulation and is neither affiliated with nor endorsed by KORG Inc.
- **No Firmware Included:** This repository and its binary releases do **not** contain any copyrighted KORG firmware or ROM files (`flash.bin`, `boot-362.bin`). Users must supply legally obtained ROM dumps from their own hardware.
- **Third-Party Credits & License:** Licensed under **GPL-3.0**. Built upon the original `mpc-vst-ms2kr` project by `sd88me` and `Tuth (ms2000r-emu) Project, the Motorola DSP56300 emulator (`dsp56300`), JUCE, and `clap-juce-extensions`.
