# First setup: API key and Wi-Fi

What to do the first time a TahnnyBot is switched on: get a Gemini API key, connect the robot to your Wi-Fi and
enter the key. About 10 minutes. You need a phone (or a laptop) and a 2.4 GHz Wi-Fi network.

Your Wi-Fi password and API key are stored only on the robot (in its flash). They are never in this repository,
never shown again in full on the settings page, and never sent anywhere except to your Wi-Fi and to Google's API.

## 1. Get a Gemini API key

1. Open Google AI Studio: <https://aistudio.google.com/apikey> and sign in with a Google account.
2. Click **Create API key**, pick (or create) a Google Cloud project, and copy the key. It starts with `AIza`.
3. Keep it private: anyone with the key can use your quota.

About quotas:

- The free tier is enough to try the robot (questions with text and photo answers).
- **Spoken answers (text-to-speech) and Google Search answers** use extra quota. On a free key they are often refused
  (error 429); the robot then shows the text answer only, or says that the search failed. For everyday use, turn on
  billing for the project in Google AI Studio and set a monthly spending limit.
- Models used by the firmware v1.0: `gemini-3.5-flash-lite` (answers), `gemini-3.8-flash-lite-tts` (voice). You can type
  another model name on the settings page.

## 2. Switch on the robot

1. Plug a 5 V / 3 A USB-C power supply into the **base** (the port at the back of the body).
2. Slide the power switch next to it to **ON**.
3. Right after the first USB flash the screen stays dark for about 30 seconds (the updater waits); then the main
   app starts. On a robot without saved Wi-Fi the round screen shows:

   ```
   Wi-Fi setup
   Join
   TahnnyBot-Setup-XXXX
   with a phone, open 192.168.4.1
   ```

   `XXXX` is different for every robot (taken from its chip ID).

## 3. Join the robot's setup network

1. On the phone, open the Wi-Fi settings and join **TahnnyBot-Setup-XXXX** (no password).
2. The phone says "no internet" - that is expected. Stay connected.
3. Most phones open the settings page by themselves after a few seconds. If not, open a browser and go to
   **http://192.168.4.1**.

## 4. Fill in the settings page

<p align="center">
  <img src="images/setup_page_first.png" width="360" alt="Settings page, first setup (example values)">
</p>

*Example values only.*

| Field | What to enter |
|---|---|
| Network 1 name | your Wi-Fi name. **2.4 GHz only** (ESP32 has no 5 GHz). Press **Scan** to pick it from a list |
| Network 1 password | your Wi-Fi password |
| Network 2 / 3 | optional: other places (office, phone hotspot). The robot joins the strongest one it can see |
| LLM provider | **Gemini (Google)**. Claude and OpenAI appear in the list but are not supported in v1.0 |
| Gemini API key | the key from step 1 |
| Claude / OpenAI API key | leave empty |
| Model name | leave empty (uses the default) |
| Personality | how the robot talks. The default answers in the language you speak, in two or three short sentences |

Press **Save and restart**. The page shows the robot's address, e.g. `http://tahnnybot-a1b2.local`; write it down.
The robot restarts, joins your Wi-Fi and shows "Wi-Fi connected" on its screen.

## 5. Check it works

1. Say **"Tahnny!"** (or "Jarvis"). The robot chimes and listens.
2. Ask a question, for example "What time is it?" or "What is this?" while holding something in front of it.
3. The answer appears on the screen, then is spoken.

## 6. Change the settings later

With your phone or computer on the **same Wi-Fi** as the robot, open `http://tahnnybot-xxxx.local` (the address from
step 4). The same page opens:

<p align="center">
  <img src="images/setup_page_saved.png" width="360" alt="Settings page, after setup (example values)">
</p>

- Saved passwords and keys are never shown; the key field shows only its last 4 characters.
- Leave a password or key field **empty** to keep the saved one. Type a single `-` to delete a key.
- `.local` addresses do not work on some Android phones: use the robot's IP address from your router's device list,
  or put the robot back into setup mode (below).

To get back into setup mode at any time: **hold the button on the back of the head for 5 seconds**. If the robot
cannot join any saved Wi-Fi for about 30 seconds after start-up, it opens the setup network by itself.

## 7. Troubleshooting

| Problem | What to check |
|---|---|
| `TahnnyBot-Setup-XXXX` does not appear | the robot already has Wi-Fi saved: hold the head button 5 s |
| The robot never connects | 2.4 GHz network? Password typed correctly? Some mesh/router "band steering" setups need a separate 2.4 GHz name |
| No answer after a question; the log (`python3 tools/tlog.py`) shows HTTP 400 or 403 | the key was copied incompletely, or the Gemini API is not enabled for that project |
| Error 429, no voice, or "search failed" | quota used up or not available on a free key (see step 1) |
| No reply from the servos | power switch on, servo cables, servo IDs (`docs/assembly.md`, section 2) |
| Text appears but no sound | `SND beep` test and volume (`SND vol 60`), see `docs/development.md` |
