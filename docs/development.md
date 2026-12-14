# Development environment

How to set up a computer to build the firmware, flash a new robot, update it over Wi-Fi and talk to it while it runs.
Tested on macOS (Apple silicon); Linux works the same way, Windows notes are given where they differ.

## 1. What you need

| Item | Notes |
|---|---|
| ESP-IDF **v5.5** | Espressif's SDK for the ESP32-S3. Any 5.5.x release |
| Python 3.9+ | comes with ESP-IDF; the host tools use only the standard library plus `pyserial` / `esptool` |
| git | to clone this repository |
| USB-C data cable | to the XIAO's own USB-C port (the base board's USB-C is power only) |
| A Google Gemini API key | your own key, entered on the robot's settings page; never put it in the source |

## 2. Install ESP-IDF 5.5

Follow Espressif's guide for your system: <https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/get-started/>

macOS / Linux, short version:

```
mkdir -p ~/esp && cd ~/esp
git clone -b v5.5 --recursive https://github.com/espressif/esp-idf.git esp-idf-v5.5
cd esp-idf-v5.5 && ./install.sh esp32s3
```

Windows: use the ESP-IDF Windows installer (v5.5) and run the commands below in the "ESP-IDF 5.5 CMD" window,
calling `idf.py` directly instead of `./idf.sh`.

## 3. Build

```
git clone https://github.com/yangjipsa/tahnnybot-desk-robot.git
cd tahnnybot-desk-robot/firmware
./idf.sh build              # main app -> build/xiao_face.bin
./idf.sh -C updater build   # updater app (factory slot) -> updater/build/tahnny_updater.bin
```

`idf.sh` activates ESP-IDF from `~/esp/esp-idf-v5.5`. If yours is elsewhere: `IDF_DIR=/path/to/esp-idf ./idf.sh build`.
The first build downloads the managed components (ESP-DL, ESP-SR, esp32-camera, LCD driver) and takes several minutes.

Things you may want to change before building:

| Where | What |
|---|---|
| `main/llm.cpp` `TIME_ZONE`, `TIME_ZONE_NAME` | clock time zone (POSIX TZ string, default Korea time) |
| settings page (on the robot) | Wi-Fi, API key, model, persona prompt - no rebuild needed |
| `tools/make_font.py` (needs `pip3 install pillow`) | rebuild `main/font_kr.bin` if you need other characters on the LCD (default: Latin + Hangul) |

## 4. First flash over USB (once per robot)

The flash holds two apps: an **updater** in the factory slot and the **main app** in `ota_0`.
Plain `idf.py flash` writes the main app to the wrong slot, so use the flash pack:

```
tools/make_usb_pack.sh ~/tahnny_pack     # needs both builds from step 3; collects all images + writes flash.sh
pip3 install esptool
~/tahnny_pack/flash.sh                   # macOS: finds /dev/cu.usbmodem* itself
~/tahnny_pack/flash.sh /dev/ttyACM0      # Linux: give the port
```

Windows: the two `.sh` scripts need a bash shell (Git Bash or WSL). Without one, run the `esptool` line from
`flash.sh` by hand in the pack folder with your port, e.g. `python -m esptool --chip esp32s3 -p COM5 ...`.

If the XIAO is not detected, hold its BOOT button while plugging in the USB cable, then run `flash.sh` again.

After the USB flash the robot first starts the **updater** and waits **30 seconds** with the screen off (it is
ready to receive an update), then starts the main app. This happens only on this first boot.

## 5. First start

1. Power the robot. It opens a Wi-Fi access point **TahnnyBot-Setup-XXXX**.
2. Join it with a phone; the settings page opens (or browse to `http://192.168.4.1`).
3. Enter your Wi-Fi (up to 3 networks) and your Gemini API key, save. The robot reboots and joins your Wi-Fi.
4. Later the settings page is at `http://tahnnybot-xxxx.local` (the name is shown on the page after saving and in the log).

## 6. Updates over Wi-Fi (OTA)

The computer must be on the same Wi-Fi as the robot.

```
./idf.sh build
python3 tools/ota.py                          # macOS: finds the robot by mDNS and sends build/xiao_face.bin
python3 tools/ota.py --host tahnnybot-xxxx    # pick one when several robots are on the network
python3 tools/ota.py --host 192.168.x.y       # or by IP address
```

The automatic search uses macOS's `dns-sd`; on Linux and Windows always give `--host` (name or IP address).

The robot reboots into the updater, receives the file, and starts the new app. If the new app crashes within 30 s,
the robot falls back to the updater; fix the problem and run `ota.py` again. USB is only needed for the first flash
(or to change the updater itself).

## 7. Logs and commands

| Tool | Link | Use |
|---|---|---|
| `python3 monitor.py [port] [seconds]` | USB | print the serial log for a while |
| `python3 tools/tlog.py [--host name]` | Wi-Fi | follow the log; type a command and press Enter to send it |
| `python3 tahnny_cmd.py <port> "@TRACK"` | USB | send one command and print the answer |
| `./view.sh [port]` | USB | camera preview and log in the browser at http://localhost:8080 (or `python3 viewer.py [port]`, needs pyserial) |

Commands (over USB prefix them with `@`; in `tlog.py` the `@` is optional):

| Command | Does |
|---|---|
| `SERVO scan`, `SERVO id N` | list the servo IDs on the bus / give the ONE connected servo ID N (assembly guide, section 2) |
| `TRACK on / off / center` | face tracking on / off (off = go to centre, then release the servos) / back to centre |
| `TRACK yaw -1`, `TRACK pitch -1`, `TRACK roll -1` | flip a direction if the head moves the wrong way |
| `TRACK speed 0.7`, `TRACK gain 0.5` | slower / gentler tracking |
| `SND beep`, `SND vol 60`, `SND say on/off`, `SND voice Puck`, `SND pitch 122` | speaker test, volume, spoken answers, voice, voice pitch |
| `ROT 0/90/180/270` | rotate the LCD picture (saved) |
| `ZOOM 1.2` | face size on the LCD (saved) |
| `FACE <name> [ms]` | show an expression |
| `ASK <text>`, `ASKI <text>` | ask a question by text (ASKI also takes a photo) |
| `SAY <text>` | show text on the LCD |

## 8. Firmware layout

| File | Job |
|---|---|
| `main/main.cpp` | start-up, camera, face detection and recognition, host commands |
| `main/voice.cpp`, `main/wakeword.cpp` | microphone, wake words ("Tahnny" + "Jarvis"), question recording |
| `main/llm.cpp` | Gemini request (answer + face + photo/search flags), search pass, speech (TTS), clock |
| `main/audio.cpp` | I2S speaker: chimes, streamed speech, volume |
| `main/eye.cpp` | round LCD: expressions, text pages |
| `main/servo.cpp` | EM3 servo bus and face tracking |
| `main/net.cpp` | Wi-Fi, setup portal, settings page, `/cmd`, OTA hand-off |
| `main/expression.cpp` | optional smile detector (model not included, see `THIRD_PARTY.md`) |
| `updater/` | small factory app that receives OTA images |
| `tools/` | OTA, Wi-Fi log, USB flash pack, font builder |

The "Tahnny" wake-word model is `main/tahnny.tflite`; how it was trained is in `wakeword/README.md`.
