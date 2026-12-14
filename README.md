# TahnnyBot (탄이봇) — a cat-shaped AI desk robot

TahnnyBot is a small desk robot modelled on our cat Tahn. Call "Tahnny!" and it chimes, listens to your question,
answers on its round face and out loud, and can take a photo to answer questions about what it sees. It follows
your face with a 3-servo neck.

This repository is release **v1.0** (2026-11): firmware, wake-word training recipe and printable 3D files.
The custom circuit boards are not published; see `docs/hardware.md` for the board spec and pin map.

## What it does

- Wake word "Tahnny" runs on the robot (microWakeWord); a second wake word "Jarvis" comes from Espressif WakeNet
- Records the question and sends the audio to Google Gemini, which returns what it heard, the answer and a face
- Takes a photo only when the question is about what is in front of it ("what is this?") with a 3-2-1 countdown
- Shows the answer in Korean on a 240x240 round LCD with 11 expressions, then speaks it (Gemini TTS)
- Knows the date and time (SNTP); optional Google Search for fresh facts (needs an API key with search quota)
- Face detection and recognition on the robot (ESP-DL), head follows your face
- Settings portal (Wi-Fi, API key, persona) and Wi-Fi firmware updates

## Repository layout

| Folder | Contents | Licence |
|---|---|---|
| firmware/ | ESP-IDF app (main) + updater app (factory partition) + host tools | MIT |
| wakeword/ | how the "Tahnny" model was trained | MIT |
| 3d/ | case v3 and frame STL files | CC BY-NC-SA 4.0 |
| docs/ | hardware spec and pin map | MIT |

Third-party parts and their licences: `THIRD_PARTY.md`.

## Build and flash

Requirements: ESP-IDF 5.5, a XIAO ESP32S3 Sense (8 MB flash, 8 MB PSRAM).

```
cd firmware
IDF_DIR=~/esp/esp-idf-v5.5 ./idf.sh build
```

The flash layout has an updater app in the factory slot and the main app in ota_0, so `idf.py flash` alone is not
enough: use `tools/make_usb_pack.sh <dir>` and the generated `flash.sh` for the first USB flash, then
`python3 tools/ota.py --host <robot address>` for Wi-Fi updates on the same network.

First boot: the robot opens a Wi-Fi access point "TahnnyBot-Setup-XXXX". Join it with a phone and enter your Wi-Fi
and your own Gemini API key. Keys are stored only on the robot.

## Known limits (v1.0)

- Speech starts about 6-7 s after the text answer (speech generation time)
- Search and speech need an API key with enough quota; on a free key they can be refused (the robot says so)
- Noisy rooms make the wake word harder to hear
- Korean UI and prompts

## 한국어 요약

- 고양이 "탄이"를 닮은 책상 위 AI 로봇
- "탄이!" 호출 → 대답 소리 → 질문 녹음 → Gemini 답 → 둥근 화면 글자 + 목소리
- 눈앞의 것을 물으면 3·2·1 사진 촬영 후 답변, 얼굴 따라보기(목 서보 3개)
- 공개 범위: 펌웨어·호출어 학습 방법(MIT), 케이스·프레임 STL(CC BY-NC-SA 4.0, 비상업)
- 회로도·PCB 파일 비공개, 보드 사양과 핀 배정만 `docs/hardware.md`에 공개
- API 키는 각자 발급해 로봇 설정 화면에 입력
