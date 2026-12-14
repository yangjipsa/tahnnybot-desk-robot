# TahnnyBot — a cat-shaped AI desk robot

<p align="center">
  <img src="docs/images/tahnnybot_motion.gif" height="300" alt="TahnnyBot smiling, turning and tilting its head">
  <img src="docs/images/tahnnybot_with_tahn.jpg" height="300" alt="TahnnyBot next to Tahn, the cat it is modelled on">
  <img src="docs/images/tahnnybot_front.jpg" height="300" alt="TahnnyBot on a desk">
</p>

TahnnyBot is a small desk robot modelled on our cat Tahn. Call "Tahnny!" (the cat's Korean name, 탄이, said "tah-nee") and it chimes, listens to your question,
answers on its round face and out loud, and can take a photo to answer questions about what it sees. It follows
your face with a 3-servo neck.

**Watch:** [TahnnyBot designing its own case (Shorts, English)](https://youtu.be/5luzAcrABDw) ·
[TahnnyBot v1.0 finished (full video, Korean)](https://youtu.be/WSfZEhqPoWs) ·
[YouTube channel](https://www.youtube.com/@yangjipsa) ·
**Read:** [build journal, 11 parts](https://yangjipsa.blogspot.com/2026/10/tahnnybot-build-journal-1-im-going-to.html)
([blog](https://yangjipsa.blogspot.com))

This repository is release **v1.0.2** (2026-12): firmware, wake-word training recipe, printable 3D files and the full
build documentation.
The two custom circuit boards are shown in `docs/hardware.md` with their spec and the pin map. Their design files are
not public: if you would like the boards or the files, write to making.yangjipsa@gmail.com or open an issue
(this may be paid).

## What it does

- Wake word "Tahnny" runs on the robot (microWakeWord); a second wake word "Jarvis" comes from Espressif WakeNet
- Records the question and sends the audio to Google Gemini, which returns what it heard, the answer and a face
- Takes a photo only when the question is about what is in front of it ("what is this?") with a 3-2-1 countdown
- Answers in the language you speak: shows the text on a 240x240 round LCD with 11 expressions, then speaks it (Gemini TTS)
- Knows the date and time (SNTP); optional Google Search for fresh facts (needs an API key with search quota)
- Face detection and recognition on the robot (ESP-DL), head follows your face
- Settings portal (Wi-Fi, API key, persona) and Wi-Fi firmware updates

## Repository layout

| Folder | Contents | Licence |
|---|---|---|
| firmware/ | ESP-IDF app (main) + updater app (factory partition) + host tools | MIT (except the wake-word model and the font, see THIRD_PARTY.md) |
| wakeword/ | how the "Tahnny" model was trained | MIT |
| 3d/ | case v3 and frame STL files | CC BY-NC-SA 4.0 |
| docs/ | hardware spec, assembly guide, development environment | MIT |

Third-party parts and their licences: `THIRD_PARTY.md`.

## Documents

| Document | Contents |
|---|---|
| [docs/bom.md](docs/bom.md) | bill of materials: modules, servos, bearing, magnets, every screw, cables, tools |
| [docs/printing.md](docs/printing.md) | print settings and part orientation |
| [docs/assembly.md](docs/assembly.md) | building the robot: frame, servos, wiring, case |
| [docs/setup.md](docs/setup.md) | first setup: Gemini API key, Wi-Fi, settings page |
| [docs/development.md](docs/development.md) | development environment: ESP-IDF set-up, build, first flash, Wi-Fi updates, commands |
| [docs/hardware.md](docs/hardware.md) | modules, boards, XIAO pin map |
| [3d/README.md](3d/README.md) | the 3D files: case and frame parts |

## Build and flash

**No build needed:** the [Releases](https://github.com/yangjipsa/tahnnybot-desk-robot/releases) page has a
ready-to-flash firmware pack (macOS / Linux / Windows scripts inside) and all printable STL files in one zip.

To build it yourself:

Requirements: ESP-IDF 5.5, a XIAO ESP32S3 Sense (8 MB flash, 8 MB PSRAM). Full set-up: `docs/development.md`.

```
cd firmware
./idf.sh build              # main app (IDF_DIR=/path/to/esp-idf if not in ~/esp/esp-idf-v5.5)
./idf.sh -C updater build   # updater app, needed for the first USB flash
```

The flash layout has an updater app in the factory slot and the main app in ota_0, so `idf.py flash` alone is not
enough: use `tools/make_usb_pack.sh <dir>` and the generated `flash.sh` for the first USB flash, then
`python3 tools/ota.py --host <robot address>` for Wi-Fi updates on the same network.

First boot: the robot opens a Wi-Fi access point "TahnnyBot-Setup-XXXX". Join it with a phone and enter your Wi-Fi
and your own Gemini API key. Keys are stored only on the robot. Step by step: [docs/setup.md](docs/setup.md).

## Known limits (v1.0.x)

- Speech starts about 6-7 s after the text answer (speech generation time)
- Search and speech need an API key with enough quota; on a free key they can be refused (the robot says so)
- Noisy rooms make the wake word harder to hear
- The LCD font covers Latin and Korean (Hangul) only; other scripts are not drawn
- The clock uses Korea time; change `TIME_ZONE` in `firmware/main/llm.cpp`
