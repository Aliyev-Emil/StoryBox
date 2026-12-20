# KIDS TALE CORE · Story Box

**by ALL FOR ONE** · Version 1.2

An AI story box for children. A child places picture cards (a character, a place, an event, and optionally an item)
on the box's two NFC readers and presses the button. The box writes a brand-new story from those cards with AI,
reads it aloud, and shows the text on its screen, turning pages in step with the voice.

The box's mascot, **小绿 (Little Green)**, a green crocodile, reacts on screen to everything that happens, and in
**branching stories** stops at the main event to let the child decide what happens next.

Parents manage their box's cards and story settings on the website, logging in with the box's own device token.

<p align="center">
  <img src="Photo%26Video/Main_Photo.jpg" alt="The Story Box with its story cards" width="480">
</p>

---

## Contents

- [Features](#features)
- [How it works](#how-it-works)
- [Repository layout](#repository-layout)
- [Hardware](#hardware)
- [Firmware setup](#firmware-setup)
- [Using the box](#using-the-box)
- [Server setup](#server-setup)
- [Website](#website)
- [Server API](#server-api)
- [Security notes](#security-notes)
- [Troubleshooting](#troubleshooting)
- [Version history](#version-history)

---

## Features

**Stories**
- New story every time from the cards on the readers, written by DeepSeek and spoken with edge-tts voices
- Chinese and English stories, three lengths, two voices per language (set per box on the website)
- Story text on screen with pages turned in sync with the audio (sentence timings from the TTS)
- **Branching stories ("我来做选择")**: part 1 stops at the main event, 小绿 asks a question with two options,
  the child chooses with the button, and part 2 follows that choice
- **Replay**: triple-press to hear the last story again (kept in flash, survives a restart)
- **Favourites**: up to 20 saved stories on the box, browsed and played with the button

**On the box**
- 小绿 the crocodile mascot with five moods (happy, curious, sleepy, thinking, confused), animations and celebrations
- Waiting animation while the story is generated: 小绿 takes the cards one by one into a book and writes the story,
  with prompts for the child that change every few seconds
- Start-up logo screen and a "故事讲完啦 / The End" night-sky screen
- Three WS2812 status LEDs (OK / needs Wi-Fi / needs cards / error)
- Full GB2312 Chinese font (about 7,500 characters) on the 128 × 160 TFT
- Wi-Fi setup through the box's own hotspot and a phone setup page
- HTTPS with certificate checking, clock synced over NTP

**Server and website**
- One account per box, identified by a token the box creates itself
- Per-box cards (add, edit, enable, import / export) and story settings
- Public homepage and an admin page for parents

---

## How it works

```mermaid
sequenceDiagram
    participant Child
    participant Box as Story Box (ESP32-S3)
    participant Server as Server (FastAPI, Alibaba Cloud)
    participant AI as DeepSeek + edge-tts
    Child->>Box: places cards, presses the button
    Box->>Server: POST /story (card UIDs, device token)
    Server->>AI: write the story, then turn it into speech
    AI-->>Server: story text + MP3 + sentence timings
    Server-->>Box: title, text, audio URL, timings
    Box->>Server: GET /audio/<file>.mp3 (streamed)
    Box-->>Child: plays the story, turns pages on screen
```

For a branching story the box calls `/story/branch/start` (part 1 up to the main event, plus 小绿's question and
two options), plays it, lets the child choose, then calls `/story/branch/finish` with the choice for part 2.

---

## Repository layout

```
StoryTelling/
├── Photo&Video/                   Photos and videos of the box
├── C++/
│   ├── main/                      Box firmware (upload this one)
│   │   ├── main.ino               Everything the box does
│   │   ├── server_endpoint.h      Server address + root certificate for HTTPS
│   │   ├── provisioning_portal.h  Wi-Fi setup hotspot and phone page
│   │   ├── story_audio_state.h    Story playback state machine
│   │   └── story_audio_samples.cpp
│   ├── audio_test/                Speaker test (440 Hz beep)
│   └── ESP32_TTGO_TAudio/         Early audio test for a TTGO T-Audio board (not used by the box)
├── server.py                      FastAPI app: website, box API, stories, audio
├── story.py                       DeepSeek prompts (normal and branching stories)
├── tts.py                         edge-tts speech + sentence timings
├── storage.py                     MP3 files on disk, cleanup, favourites pinning, MP3 joining
├── db.py / schema.sql             PostgreSQL: accounts, cards, settings, sessions
├── cards_seed.json                32 starter cards copied to every new account
├── deployment_check.py            Server check (DeepSeek, TTS, database) and device enrolment
├── setup_server.sh                One-time server setup (Ubuntu)
├── copy_database.py               Moves data from the old Supabase database
├── static/                        Website: homepage (index.html), admin page (admin.html), fonts, images
├── local-preview.cjs              Preview the website locally without a database (Node.js)
├── 前台网站-KIDS-TALE-CORE-完整代码.html   Stand-alone copy of the homepage (loads fonts online)
├── ALIYUN-DEPLOY.md               Alibaba Cloud deployment and acceptance guide (Chinese)
├── requirements.txt
└── .env.example                   Server settings template (the real .env stays on the server)
```

---

## Hardware

<p align="center">
  <img src="Photo%26Video/Interior.jpg" alt="Inside the Story Box: speaker, screen, status LEDs, NFC readers, ESP32-S3 and wiring" width="480">
</p>

| Part | Connection (GPIO) |
|---|---|
| ESP32-S3 with 8 MB OPI PSRAM | |
| 2 × PN532 NFC readers, software SPI, modules set to SPI (SET0 = L, SET1 = H) | CLK 8, MISO 9, MOSI 10, SS 11 (reader 1), SS 12 (reader 2) |
| MAX98357A I2S amplifier + speaker | BCLK 15, LRC 16, DIN 7 |
| ST7735S 1.8" 128 × 160 TFT (black tab), hardware SPI | SCK 14, MOSI 21, DC 17, CS 18, RST 38 |
| 3 × WS2812 RGB LEDs (5 V, data into **Din**) | Data 2 |
| Push button to GND (internal pull-up) | 3 |

The LED strip, amplifier and readers share the board's 5 V and GND. The LEDs run at brightness 220 / 255 because
they sit under a white case.

---

## Firmware setup

### Arduino IDE settings
Tested with Arduino IDE 2.3 and the **esp32 board package 3.3.x** (Espressif).

| Setting | Value |
|---|---|
| Board | ESP32S3 Dev Module |
| Partition Scheme | **Huge APP (3MB No OTA/1MB SPIFFS)** (the app is large and favourites need the SPIFFS area) |
| PSRAM | OPI PSRAM |
| USB CDC On Boot | Enabled (Serial Monitor at 115200) |

### Libraries (Library Manager)
- Adafruit PN532
- Adafruit GFX Library
- Adafruit ST7735 and ST7789 Library
- U8g2_for_Adafruit_GFX
- Adafruit NeoPixel
- ArduinoJson (version 7)
- ESP32-audioI2S (a version with `Audio::audio_info_callback` and `Audio::msg_t`)

`WiFi`, `HTTPClient`, `WiFiClientSecure`, `Preferences` and `LittleFS` come with the board package.

### Server address
Set the server in `C++/main/server_endpoint.h`:

```cpp
static constexpr char SERVER_BASE[] = "https://8.134.190.154:8443";
```

For HTTPS the file also holds the root certificate the server's certificate chains to (ISRG Root YE for the current
Let's Encrypt certificate). If you change domain or certificate authority, update both.

Then open `C++/main/main.ino` and upload.

---

## Using the box

### Button

**Card screen**

| Press | Action |
|---|---|
| Press once | Make a story: first asks **我来做选择** (with a choice) or **直接听故事** (straight story) |
| Double press | Show the device token (the website login) |
| Triple press | Replay the last story |
| Hold 2 s | Clear the cards of this round |
| Hold 5 s | Open **favourites** |
| Hold 10 s | Wi-Fi setup (works on every page, except while a story is playing) |

While the button is held, the LEDs light up white one by one (2 s, 5 s, 10 s) to show what will happen on release.

**Choice screens** (story type, 小绿's question) and **favourites**

| Press | Action |
|---|---|
| Press once | Next option / next story |
| Double press | Choose / play |
| Triple press | Favourites only: delete the selected story (asks first) |
| Hold 2 s | Back to the card screen |

After a story ends, the box asks **喜欢这个故事吗？** for 8 seconds: double-press to add it to favourites.

### Status LEDs

| LEDs | Meaning |
|---|---|
| LED 0 steady green | Ready, or making / playing a story (breathes while the story is being written) |
| LED 1 blue | No Wi-Fi (blinking), or connecting / setup hotspot open (steady) |
| LED 2 blinking orange | Needs cards: character, location and event are required |
| All three blinking red | Error: server not reachable, box not registered, story or audio failed, or an NFC reader is missing at start-up |

### First-time setup
1. Power on the box and hold the button for 10 s. The screen shows the box's hotspot (`StoryBox-XXXX`) and its password.
2. Connect a phone to that hotspot. The setup page opens (or go to `http://192.168.4.1`). Choose the home Wi-Fi
   (2.4 GHz) and enter its password.
3. Once connected, double-press to see the device token.
4. On a public server new boxes must be enrolled by the operator first (see [Server setup](#server-setup)).
5. Log in on the website's admin page with the token to manage cards and story settings.

### Cards
Each card's NFC UID is linked to a name, category and short description on the website. Categories:
`character`, `location`, `event` (all three required) and `item` (optional). New accounts start with 32 starter
cards; tap an unknown card and the box shows its UID on screen so it can be added on the website.

---

## Server setup

The server runs on one **Alibaba Cloud ECS** (Ubuntu 22.04 / 24.04) with PostgreSQL on the same machine and
Nginx in front for HTTPS. The app itself only listens on `127.0.0.1:8001`.

The full step-by-step guide, including backups, upload from Windows, checks before going public and enrolling
devices, is in **[ALIYUN-DEPLOY.md](ALIYUN-DEPLOY.md)** (Chinese). In short:

```bash
# on the server, in /opt/StoryTelling
sudo bash setup_server.sh                     # installs Python + PostgreSQL, asks for the DeepSeek key, starts the service
curl -fsS http://127.0.0.1:8001/healthz       # is the service up?
sudo -u storybox-app .venv/bin/python deployment_check.py check    # real test of DeepSeek, TTS and the database
sudo -u storybox-app .venv/bin/python deployment_check.py enroll   # approve a new box (asks for its token, hidden)
```

Everyday commands:

```bash
sudo systemctl restart storybox               # after updating the code
sudo journalctl -u storybox -f                # live logs
```

When updating the code, never overwrite the server's `.env`.

### Settings (`.env`)

| Key | Meaning |
|---|---|
| `DEEPSEEK_API_KEY` | DeepSeek API key (server only, never in the firmware or on GitHub) |
| `DEEPSEEK_MODEL` | DeepSeek model name |
| `DATABASE_URL` | PostgreSQL connection string |
| `PUBLIC_BASE_URL` | The public HTTPS origin, used to build the audio links sent to the box |
| `ALLOW_SELF_REGISTRATION` | Keep `0` on a public server: boxes must be enrolled with `deployment_check.py enroll` |
| `AUDIO_DIR` | Optional: where story MP3s are stored (default `audio/` next to the code) |

### Where things live

| What | Where |
|---|---|
| Server code | `/opt/StoryTelling`, systemd service `storybox` |
| Accounts, cards, settings, logins | PostgreSQL database `storybox` on the same server |
| Story MP3s | `AUDIO_DIR` (newest 200 kept) |
| Favourite stories' MP3s | `AUDIO_DIR/keep/` (never cleaned up) |
| Branching-story part 1 (until part 2 is made) | `AUDIO_DIR/parts/` (removed after 2 hours) |
| Secrets | `/opt/StoryTelling/.env`, chmod 600 |

The server keeps unfinished branching stories in memory for 30 minutes, so it must run as a single uvicorn process
(the default service does).

---

## Website

- `/`: public homepage (KIDS TALE CORE)
- `/admin`: admin page for parents. Log in with the box's device token; manage cards (add, edit, enable, filter,
  import / export) and story settings (language, length, voice). Chinese / English interface, dark mode, works on phones.

Preview the website on your own computer without a database:

```bash
node local-preview.cjs            # then open http://127.0.0.1:4397/
```

(Logins don't work in the preview; it only shows the pages.)

---

## Server API

| Method | Path | Who | Purpose |
|---|---|---|---|
| GET | `/healthz` | anyone | Service is up |
| POST | `/api/login`, `/api/logout` | website | Log in with the device token (session cookie) |
| GET | `/api/me` | website | Current account |
| GET / PUT | `/api/settings` | website | Story language, length and voice |
| GET / POST / PUT / DELETE | `/api/cards`, `/api/cards/{uid}` | website | Manage cards |
| GET / POST | `/api/cards-export`, `/api/cards-import` | website | Back up / restore cards |
| POST | `/box/register` | box | Register the box (only if self-registration is allowed) |
| GET | `/box/cards` | box | The box's card list (UID → name, category) |
| POST | `/story` | box | Normal story |
| POST | `/story/branch/start` | box | Branching story part 1 + question + two options |
| POST | `/story/branch/finish` | box | Part 2 from the child's choice, plus the full story for replay |
| POST | `/box/favorite` | box | Pin / unpin a story's MP3 for favourites |
| GET | `/audio/{name}` | box | Story MP3 |

Box requests carry the device token in the `X-Device-Token` header.

---

## Security notes

- The device token is the account's password. It is stored on the server only as a SHA-256 hash. Don't send it over
  chat or plain HTTP.
- After 10 wrong tokens from one address, logins from it are blocked for 10 minutes.
- The firmware checks the server's HTTPS certificate against the root in `server_endpoint.h`; it never skips the check.
- Secrets (`.env`) stay on the server and are ignored by git.
- Before a public launch in mainland China: ICP filing for the domain, a proper HTTPS certificate, and check the rules
  on labelling AI-generated content.

---

## Troubleshooting

| Symptom | What to check |
|---|---|
| Screen says 云服务未连接 (cloud not connected) | Open `https://<server>/healthz` in a browser; check that the clock can sync (NTP) and the certificate matches `server_endpoint.h` |
| Screen says 设备尚未登记 (not registered) | Enrol the box: `deployment_check.py enroll` |
| "Reader 1/2 not found" and all LEDs red at start-up | PN532 wiring and SPI mode switches |
| LEDs stay dark | Data wire goes to **Din** (not DO), 5 V and GND connected, `LED_PIN` matches the wire |
| Stories fail with "TTS failed" | Test edge-tts on the server: `.venv/bin/python -c "import tts; print(tts.synthesize('你好', 'test.mp3'))"` |
| Saving a favourite says 收藏失败 | The server must have the V1.2 `server.py` / `storage.py` (endpoint `/box/favorite`) |
| Compile error about a type not being declared | Use the files in `C++/main` together; the Arduino IDE adds function declarations at the top of the sketch |

---

## Version history

**V1.2**
- Branching stories: 小绿 asks the child to choose at the main event; part 2 follows the choice
- Favourites page on the box (hold 5 s), up to 20 stories, pinned on the server so they never expire
- Replay the last story (triple press)
- 小绿 crocodile mascot with moods, celebrations, start-up and End screens
- Waiting animation: 小绿 takes the cards and writes the story, with prompts for the child
- WS2812 status LEDs, with hold-progress feedback on the button
- Full GB2312 Chinese font
- Clock synced before the first HTTPS request (no more "cloud not connected" at start-up)

**V1.1**
- Own Wi-Fi setup page (replaces WiFiManager)
- HTTPS with certificate checking
- Online status screen (Wi-Fi, server, registration) with automatic re-checks
- Story audio state machine with retry; double press shows the token
- Operator enrolment of new boxes, server behind Nginx on loopback
- New homepage and admin page

**V1.0**
- Story Box on one Alibaba Cloud server (moved from Render + Supabase, which are unreachable in mainland China)
- Device-token accounts, admin website, per-box cards and settings
- Two NFC readers, story audio with pages synced to the voice, TFT screen


© 2026 ALL FOR ONE. All rights reserved. This code is proprietary and may not be copied or used without permission.
