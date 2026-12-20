# Story Box

## Folders
- `C++/main/main.ino`: the box firmware (upload this one)
- Server (Python): `server.py`, `db.py` (PostgreSQL), `storage.py` (MP3 files on disk), `story.py`, `tts.py`,
  `static/` (website), `schema.sql`, `cards_seed.json` (starter cards)
- `setup_server.sh`: one-time setup on the Alibaba Cloud server
- `copy_database.py`: moves your accounts and cards from the old Supabase database

## Where things live
Target: one Alibaba Cloud ECS with Nginx HTTPS in front of the Story Box service.

| What | Where |
|---|---|
| Server code | `/opt/StoryTelling` on the ECS, running as the `storybox` service |
| Accounts, cards, settings, logins | PostgreSQL on the same ECS (database `storybox`) |
| Story MP3s | `/var/lib/storybox/audio/` (newest 200 kept) |
| DeepSeek key, database password | `/opt/StoryTelling/.env` (only on the server, never on GitHub) |

## How accounts work
- Every box is its own account. The box makes its own device token the first time it connects to Wi-Fi
  and shows it on demand. That token is the login for the website.
- Each account has its own cards and its own story language, length and voice.
- New devices must be enrolled by the operator for public deployments. New accounts start with a copy of the starter cards.
- Double-press the box's button to show the token. No user API settings are needed.

## Deploy and verify

See [Alibaba Cloud deployment and acceptance](ALIYUN-DEPLOY.md). The application listens on loopback; publish using an HTTPS reverse proxy after checking PostgreSQL, DeepSeek and TTS. The old HTTP address is a firmware reference only, not a recommended public deployment.

## Button
| Press | Action |
|---|---|
| Short press | Make a story when ready, or retry cloud connection |
| Hold 2 s | Clear the cards in this round |
| Double press | Show the device token (after connecting to Wi-Fi) |
| Hold 10 s | Open the Wi-Fi setup page (box network `StoryBox-XXXX`, password on the screen) |

## Notes
- Do not publish the legacy HTTP firmware configuration. The device token travels unencrypted over HTTP. For HTTPS you need a
  domain name pointing at the server and an HTTPS certificate in Nginx. Configure the origin and root CA in C++/main/server_endpoint.h.
- TTS uses edge-tts (Microsoft's online voices, free and unofficial). If stories fail with "TTS failed", test it on
  the server: `.venv/bin/python -c "import tts; print(tts.synthesize('你好', 'test.mp3'))"`.
  Replace `tts.py` to switch to a Chinese TTS service if needed.
- After 10 wrong tokens from one address, logins from it are blocked for 10 minutes.
