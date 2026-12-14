# Third-party material

| What | Where | Licence |
|---|---|---|
| Pretendard font (glyphs rendered into `firmware/main/font_kr.bin` by `firmware/tools/make_font.py`) | firmware/main/font_kr.bin | SIL Open Font License 1.1, `third_party/Pretendard-OFL.txt` |
| ESP-IDF, esp32-camera, esp-dl, human_face_detect / human_face_recognition, esp-sr (WakeNet "Jarvis"), esp_lcd_gc9a01, mdns, esp-tflite-micro | downloaded at build time by the ESP-IDF component manager (`firmware/main/idf_component.yml`), not stored here | each component's own licence (Apache-2.0 or the Espressif licence; esp-sr models may be used only on Espressif chips) |
| esp-micro-speech-features (ESPHome) | downloaded at build time | Apache-2.0 |
| "Tahnny" wake-word model `firmware/main/tahnny.tflite` | trained by us with microWakeWord (Apache-2.0) on synthetic voices (piper-sample-generator, LibriTTS-R voice model) and the public negative sets of `kahrendt/microwakeword` | **non-commercial use only** (CC BY-NC-SA 4.0): the training used augmentation audio with non-commercial licences (MIT RIR, FMA, AudioSet). Retrain on commercially usable data for commercial use; recipe in `wakeword/README.md` |

Not included on purpose: the smile/neutral classifier used on our robot. It was trained on FER2013, which has no open
licence. The firmware builds and runs without it (smile reaction off). To turn it on, put your own 48x48 int8 model at
`firmware/main/smile48.tflite`.
