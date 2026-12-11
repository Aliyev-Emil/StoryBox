import os, re, tempfile, time, uuid
from typing import Optional

from dotenv import load_dotenv
from fastapi import BackgroundTasks, Cookie, Depends, FastAPI, Header, HTTPException, Request, Response
from fastapi.responses import JSONResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

load_dotenv()
import db, story, storage, tts

db.init()
try:
    storage.ensure_bucket()
except Exception as e:      # the server can still start; story audio will fail until this is fixed
    print("Could not create the Supabase storage bucket:", e)
app = FastAPI(title="Story Box", docs_url=None, redoc_url=None, openapi_url=None)

# Login attempts per IP address: block for a while after too many wrong tokens
FAILS = {}            # ip -> [count, first_fail_time]  (needs uvicorn --proxy-headers on Render, see README)
MAX_FAILS, FAIL_WINDOW = 10, 600


@app.get("/healthz")
def healthz():
    """Render health check (also what an uptime pinger should call)."""
    return {"ok": True}


# ---------- website login (device token = the account) ----------
def account(sid: Optional[str] = Cookie(default=None)):
    aid = db.session_account(sid)
    if not aid:
        raise HTTPException(401, "Please log in")
    return aid


class LoginBody(BaseModel):
    token: str


@app.post("/api/login")
def login(body: LoginBody, request: Request, response: Response):
    ip = request.client.host if request.client else "?"
    count, first = FAILS.get(ip, [0, time.time()])
    if time.time() - first > FAIL_WINDOW:
        count, first = 0, time.time()
    if count >= MAX_FAILS:
        raise HTTPException(429, "Too many attempts. Try again in a few minutes.")

    acc = db.find_account(body.token)
    if not acc:
        FAILS[ip] = [count + 1, first]
        time.sleep(0.7)
        raise HTTPException(401, "Unknown device token. Turn the box on and connect it to Wi-Fi first.")
    FAILS.pop(ip, None)
    sid = db.create_session(acc["id"])
    response.set_cookie("sid", sid, httponly=True, samesite="lax", max_age=db.SESSION_TTL,
                        secure=request.url.scheme == "https")
    return {"ok": True}


@app.post("/api/logout")
def logout(response: Response, sid: Optional[str] = Cookie(default=None)):
    db.delete_session(sid)
    response.delete_cookie("sid")
    return {"ok": True}


@app.get("/api/me")
def me(aid=Depends(account)):
    row = db.account_info(aid)
    return {"device": "••••-" + row["token_hint"], "created_at": row["created_at"], "last_seen": row["last_seen"]}


# ---------- story settings (per account) ----------
def length_range(text):
    """'about 100-150 Chinese characters' -> '100–150' (taken from story.py so the two never disagree)"""
    m = re.search(r"(\d+)\s*-\s*(\d+)", text)
    return f"{m.group(1)}–{m.group(2)}" if m else ""


def settings_view(aid):
    s = db.get_account_settings(aid)
    return {
        "language": s["language"], "length": s["length"], "voice": s["voice"],
        "langs": {k: {"name": v["name"], "voices": v["voices"], "lengths": list(v["lengths"]),
                      "ranges": {n: length_range(text) for n, text in v["lengths"].items()},
                      "unit": "words" if "word" in next(iter(v["lengths"].values())) else "chars"}
                  for k, v in story.LANGS.items()},
    }


class SettingsBody(BaseModel):
    language: str
    length: str
    voice: str


@app.get("/api/settings")
def get_settings(aid=Depends(account)):
    return settings_view(aid)


@app.put("/api/settings")
def put_settings(b: SettingsBody, aid=Depends(account)):
    lang = story.LANGS.get(b.language)
    if not lang:
        raise HTTPException(400, "Unknown language")
    if b.length not in lang["lengths"]:
        raise HTTPException(400, "Unknown length")
    if b.voice not in lang["voices"]:
        raise HTTPException(400, "That voice does not match the language")
    for k in ("language", "length", "voice"):
        db.set_account_setting(aid, k, getattr(b, k))
    return settings_view(aid)


# ---------- cards (per account) ----------
@app.get("/api/cards")
def cards(aid=Depends(account)):
    return db.list_cards(aid)


@app.post("/api/cards")
def create_card(d: dict, aid=Depends(account)):
    try:
        return db.add_card(aid, d)
    except ValueError as e:
        raise HTTPException(400, str(e))


@app.put("/api/cards/{uid}")
def edit_card(uid: str, d: dict, aid=Depends(account)):
    try:
        return db.update_card(aid, uid, d)
    except KeyError:
        raise HTTPException(404, "Card not found")
    except ValueError as e:
        raise HTTPException(400, str(e))


@app.delete("/api/cards/{uid}")
def remove_card(uid: str, aid=Depends(account)):
    db.delete_card(aid, uid)
    return {"ok": True}


@app.get("/api/cards-export")
def export_cards(aid=Depends(account)):
    return JSONResponse({"cards": db.list_cards(aid)},
                        headers={"Content-Disposition": 'attachment; filename="cards.json"'})


@app.post("/api/cards-import")
def import_cards(d: dict, aid=Depends(account)):
    items = d.get("cards")
    if not isinstance(items, list):
        raise HTTPException(400, 'Expected a JSON file shaped like {"cards": [...]}')
    added, updated, errors = db.import_cards(aid, items)
    return {"added": added, "updated": updated, "errors": errors}


# ---------- the box ----------
def device(x_device_token: Optional[str] = Header(default=None)):
    acc = db.find_account(x_device_token)
    if not acc:
        raise HTTPException(401, "Unknown device token")
    db.touch_account(acc["id"])
    return acc["id"]


@app.post("/box/register")
def box_register(x_device_token: Optional[str] = Header(default=None)):
    """The box calls this on every start. The first call creates its account."""
    try:
        _, created = db.register_account(x_device_token)
    except ValueError:
        raise HTTPException(400, "Bad device token format")
    return {"ok": True, "created": created}


@app.get("/box/cards")
def box_cards(aid=Depends(device)):
    """Compact card list for the box, so it can show names and check categories itself."""
    return {"cards": [{"uid": c["uid"], "cat": c["category"], "name": c["name"]}
                      for c in db.list_cards(aid) if c["enabled"]]}


class StoryReq(BaseModel):
    uids: list[str]


@app.post("/story")
def make_story(req: StoryReq, background: BackgroundTasks, aid=Depends(device)):
    uids = list(dict.fromkeys(db.normalize_uid(u) for u in req.uids))
    cards, unknown = [], []
    for u in uids:
        c = db.get_card(aid, u)
        if c and c["enabled"]:
            cards.append(c)
        else:
            unknown.append(u)
    if unknown:
        raise HTTPException(400, f"Unknown or disabled card(s): {unknown}")
    have = {c["category"] for c in cards}
    missing = [cat for cat in db.REQUIRED if cat not in have]
    if missing:
        raise HTTPException(400, f"Missing: {missing}")

    s = db.story_settings(aid)
    try:
        result = story.generate_story(cards, s)
    except Exception as e:
        raise HTTPException(502, f"Story generation failed: {e}")

    name = f"{uuid.uuid4().hex}.mp3"
    tmp = os.path.join(tempfile.gettempdir(), name)
    try:
        boundaries = tts.synthesize(result["story"], tmp, s["voice"]) or []
        with open(tmp, "rb") as f:
            result["audio_url"] = storage.upload_audio(name, f.read())
    except Exception as e:
        raise HTTPException(502, f"TTS or audio upload failed: {e}")
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)

    background.add_task(storage.cleanup)
    # Sentence timings, so the box can turn story pages when the audio reaches them
    result["sentence_start_ms"] = [b["start_ms"] for b in boundaries]
    result["sentence_dur_ms"] = [b["duration_ms"] for b in boundaries]
    result["sentence_chars"] = [len(b["text"]) for b in boundaries]
    return result


app.mount("/", StaticFiles(directory="static", html=True), name="static")