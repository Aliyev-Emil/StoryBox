# Story Box

## Folders
- `C++/main/main.ino`: the box firmware (upload this one)
- `C++/audio_test/`, `C++/ESP32_TTGO_TAudio/`: speaker test sketch and reference material
- Server (Python): `server.py`, `db.py` (Supabase Postgres), `storage.py` (Supabase Storage), `story.py`, `tts.py`,
  `static/` (website), `schema.sql`, `cards_seed.json` (starter cards)
- `migrate_sqlite_to_supabase.py`: one-time copy of your old local database
- `render.yaml`: Render settings

## How accounts work
- Every box is its own account. The box makes its own device token the first time it connects to Wi-Fi
  and shows it on its screen. That token is the login for the website.
- Each account has its own cards and its own story language, length and voice.
- New accounts start with a copy of the starter cards.
- Hold the box's button for 5 seconds to show the token again.

## Where things live now
| What | Where |
|---|---|
| Server code | Render web service |
| Accounts, cards, settings, logins | Supabase Postgres |
| Story MP3s | Supabase Storage (public bucket `story-audio`, newest 200 kept) |
| DeepSeek key | Render environment variable |

Render's disk is wiped on every restart, which is why nothing is stored on it.

## Deploy

### 1. Supabase
1. Create a project at supabase.com. Remember the database password you choose.
2. Click **Connect** at the top and copy the **Session pooler** connection string. This is `DATABASE_URL`.
   Use the pooler one, not "Direct connection": Render cannot reach the direct address (it is IPv6 only).
   Replace `[YOUR-PASSWORD]` with your database password.
3. **Project Settings > API Keys**: copy the project URL (`SUPABASE_URL`) and the **secret** key
   (`SUPABASE_SERVICE_KEY`; on older projects this is the `service_role` key). Keep it server-side only.

You do not need to run any SQL. The server creates the tables (`schema.sql`) and the storage bucket on start.

### 2. Try it on your computer first (recommended)
```
cp .env.example .env        # then fill in the four values
pip install -r requirements.txt
python migrate_sqlite_to_supabase.py data/storybox.db     # only if you have an existing box and cards to keep
uvicorn server:app --port 8000
```
Open http://localhost:8000 and log in with your box's token. Make a story from the website's box or the box itself.
Check Supabase > Table Editor (rows should appear) and Storage > story-audio (an MP3 should appear).

### 3. Render
1. Put this folder in a GitHub repo (`.gitignore` already keeps `.env` out).
2. Render > New > **Blueprint**, pick the repo (it reads `render.yaml`, which puts the server in **Singapore**, next to the
   Supabase database). A service's region cannot be changed later. Or New > Web Service, region Singapore, with
   - Build: `pip install -r requirements.txt`
   - Start: `uvicorn server:app --host 0.0.0.0 --port $PORT --proxy-headers --forwarded-allow-ips='*'`
3. Add the four environment variables: `DEEPSEEK_API_KEY`, `DATABASE_URL`, `SUPABASE_URL`, `SUPABASE_SERVICE_KEY`.
4. Deploy, then open `https://YOUR-APP.onrender.com/healthz`. It should show `{"ok":true}`.

### 4. Firmware
- Set `SERVER_BASE` near the top of `main.ino` to your Render address, e.g. `https://story-box.onrender.com`.
- Libraries: WiFiManager (tzapu), Adafruit PN532, Adafruit ST7735 and ST7789, U8g2_for_Adafruit_GFX,
  ESP32-audioI2S, ArduinoJson.
- Arduino settings: Partition Scheme "Huge APP", PSRAM "OPI PSRAM".
- The box keeps its token in flash, so after the migration it logs in to the same account as before.

## Free plan notes
- Render's free service sleeps after 15 minutes without requests and takes about a minute to wake. Before each story the firmware
  wakes the server with `/healthz` (up to 60 s), then waits up to 65 s for the story itself, so the first press after a long break is slow. To avoid it, either use the
  Starter plan, or have a free pinger (e.g. UptimeRobot) call `/healthz` every 5 minutes.
- Supabase free projects pause after a week of no activity. Any use of the box counts as activity.

## Button
| Press | Action |
|---|---|
| Short press | Make a story |
| Hold 2 s | Clear the cards in this round |
| Hold 5 s | Show the device token |
| Hold 10 s | Open the Wi-Fi setup page (box network `StoryBox-XXXX`, password on the screen) |

## Notes
- Only a hash of each device token is stored. Row Level Security is on for every table, so the public Supabase API
  cannot read them. Never put the Supabase secret key in the website or the firmware.
- The box uses HTTPS without checking the server certificate (see `beginHttp` in `main.ino`). Traffic is encrypted;
  pin Render's root certificate if you want to be stricter.
- After 10 wrong tokens from one address, logins from it are blocked for 10 minutes.
- TTS uses edge-tts (free, unofficial). Replace `tts.py` to change provider. If it fails only on Render,
  check the Render logs: Microsoft sometimes treats datacenter addresses differently.
