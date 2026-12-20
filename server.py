import logging, os, re, threading, time, uuid
from concurrent.futures import ThreadPoolExecutor
from typing import Optional

from dotenv import load_dotenv
from fastapi import BackgroundTasks, Cookie, Depends, FastAPI, Header, HTTPException, Request, Response
from fastapi.responses import FileResponse, JSONResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

load_dotenv()
import db, story, storage, tts

db.init()
storage.ensure_dir()
app = FastAPI(title="Story Box", docs_url=None, redoc_url=None, openapi_url=None)

# Login attempts per IP address: block for a while after too many wrong tokens
LOGGER = logging.getLogger("uvicorn.error")
ALLOW_SELF_REGISTRATION = os.environ.get("ALLOW_SELF_REGISTRATION") == "1"
FAILS = {}            # ip -> [count, first_fail_time]
MAX_FAILS, FAIL_WINDOW = 10, 600


@app.get("/healthz")
def healthz():
    """Quick check that the server is running."""
    return {"ok": True}


# ---------- website login (device token = the account) ----------
# Our own cookie name, so it can't clash with the exam site's cookies on the same domain
COOKIE = "storybox_sid"
# Public address of this server as people and boxes see it, e.g. https://exam.dsteam-school.com/storybox
PUBLIC_BASE_URL = os.environ.get("PUBLIC_BASE_URL", "").rstrip("/")


def account(sid: Optional[str] = Cookie(default=None, alias=COOKIE)):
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
    response.set_cookie(COOKIE, sid, httponly=True, samesite="lax", max_age=db.SESSION_TTL,
                        secure=request.url.scheme == "https")
    return {"ok": True}


@app.post("/api/logout")
def logout(response: Response, sid: Optional[str] = Cookie(default=None, alias=COOKIE)):
    db.delete_session(sid)
    response.delete_cookie(COOKIE)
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
    if not ALLOW_SELF_REGISTRATION:
        if not db.find_account(x_device_token):
            raise HTTPException(403, "Device must be enrolled by the operator")
        return {"ok": True, "created": False}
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


def round_cards(aid, raw_uids):
    """The cards of this round, checked: all known and enabled, and every required category present."""
    uids = list(dict.fromkeys(db.normalize_uid(u) for u in raw_uids))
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
    return cards


@app.post("/story")
def make_story(req: StoryReq, request: Request, background: BackgroundTasks, aid=Depends(device)):
    cards = round_cards(aid, req.uids)
    s = db.story_settings(aid)
    try:
        result = story.generate_story(cards, s)
    except Exception as e:
        LOGGER.warning("Story generation failed: %s (upstream status: %s)", type(e).__name__, getattr(e, "status_code", None))
        raise HTTPException(502, "Story generation temporarily unavailable") from None

    name = f"{uuid.uuid4().hex}.mp3"
    try:
        boundaries = tts.synthesize(result["story"], str(storage.path(name)), s["voice"]) or []
    except Exception as e:
        storage.path(name).unlink(missing_ok=True)
        LOGGER.warning("TTS failed: %s", type(e).__name__)
        raise HTTPException(502, "Speech synthesis temporarily unavailable") from None
    base = PUBLIC_BASE_URL or str(request.base_url).rstrip("/")
    result["audio_url"] = f"{base}/audio/{name}"

    background.add_task(storage.cleanup)
    # Sentence timings, so the box can turn story pages when the audio reaches them
    result["sentence_start_ms"] = [b["start_ms"] for b in boundaries]
    result["sentence_dur_ms"] = [b["duration_ms"] for b in boundaries]
    result["sentence_chars"] = [len(b["text"]) for b in boundaries]
    return result


# ---------- Branching stories ----------
# 1. /story/branch/start: part 1 up to the main event + 小绿's question and two options.
#    The box plays one MP3: the part-1 narration, then the question. choice_at_ms = where the question starts.
# 2. /story/branch/finish: the child's choice -> part 2. Also returns "full": part 1 + part 2 as one
#    story and one MP3, which the box keeps for replay and favourites.
# Between the two calls the server remembers the story in memory (one uvicorn process; 30 min).
BRANCHES = {}
BRANCHES_LOCK = threading.Lock()
BRANCH_TTL = 30 * 60


class BranchFinishReq(BaseModel):
    branch_id: str
    choice: int          # 0 = first option, 1 = second option


def timings(bounds, offset_ms=0):
    return {"sentence_start_ms": [b["start_ms"] + offset_ms for b in bounds],
            "sentence_dur_ms": [b["duration_ms"] for b in bounds],
            "sentence_chars": [len(b["text"]) for b in bounds]}


def speak_all(jobs, voice):
    """Several texts to MP3 files at the same time. jobs = [(text, path)] -> boundaries per job."""
    with ThreadPoolExecutor(max_workers=len(jobs)) as ex:
        futures = [ex.submit(tts.synthesize, text, str(path), voice) for text, path in jobs]
        return [f.result() or [] for f in futures]


def public_base(request):
    return PUBLIC_BASE_URL or str(request.base_url).rstrip("/")


@app.post("/story/branch/start")
def branch_start(req: StoryReq, request: Request, background: BackgroundTasks, aid=Depends(device)):
    cards = round_cards(aid, req.uids)
    s = db.story_settings(aid)
    try:
        part = story.generate_branch_start(cards, s)
    except Exception as e:
        LOGGER.warning("Branch story failed: %s (upstream status: %s)", type(e).__name__, getattr(e, "status_code", None))
        raise HTTPException(502, "Story generation temporarily unavailable") from None

    a_name, q_name, play_name = (f"{uuid.uuid4().hex}.mp3" for _ in range(3))
    a_path, q_path = storage.part_path(a_name), storage.part_path(q_name)
    try:
        a_bounds, _ = speak_all([(part["story"], a_path),
                                 (story.question_speech(s, part["question"], part["options"]), q_path)], s["voice"])
        storage.concat([a_path, q_path], storage.path(play_name))
        a_ms = storage.duration_ms(a_path)
    except Exception as e:
        for p in (a_path, storage.path(play_name)):
            p.unlink(missing_ok=True)
        LOGGER.warning("TTS failed: %s", type(e).__name__)
        raise HTTPException(502, "Speech synthesis temporarily unavailable") from None
    finally:
        q_path.unlink(missing_ok=True)

    branch_id = uuid.uuid4().hex
    now = time.time()
    with BRANCHES_LOCK:
        for k in [k for k, v in BRANCHES.items() if now - v["created"] > BRANCH_TTL]:
            storage.part_path(BRANCHES.pop(k)["a_name"]).unlink(missing_ok=True)
        BRANCHES[branch_id] = {"aid": aid, "created": now, "cards": cards, "part": part,
                               "a_name": a_name, "a_bounds": a_bounds, "a_ms": a_ms,
                               "lock": threading.Lock(), "result": None, "choice": None}
    background.add_task(storage.cleanup)
    return {"branch_id": branch_id, "title": part["title"], "story": part["story"],
            "question": part["question"], "options": part["options"],
            "audio_url": f"{public_base(request)}/audio/{play_name}",
            "choice_at_ms": a_ms, **timings(a_bounds)}


@app.post("/story/branch/finish")
def branch_finish(req: BranchFinishReq, request: Request, background: BackgroundTasks, aid=Depends(device)):
    if req.choice not in (0, 1):
        raise HTTPException(400, "Choice must be 0 or 1")
    with BRANCHES_LOCK:
        st = BRANCHES.get(req.branch_id)
    if not st or st["aid"] != aid or time.time() - st["created"] > BRANCH_TTL:
        raise HTTPException(404, "This story has expired. Start a new one.")

    with st["lock"]:                       # a retry waits for the first try and gets the same result
        if st["result"]:
            if st["choice"] != req.choice:
                raise HTTPException(409, "A choice was already made for this story")
            return st["result"]

        s = db.story_settings(aid)
        try:
            part2 = story.generate_branch_finish(st["cards"], s, st["part"], req.choice)
        except Exception as e:
            LOGGER.warning("Branch story failed: %s (upstream status: %s)", type(e).__name__, getattr(e, "status_code", None))
            raise HTTPException(502, "Story generation temporarily unavailable") from None

        b_name, full_name = f"{uuid.uuid4().hex}.mp3", f"{uuid.uuid4().hex}.mp3"
        try:
            (b_bounds,) = speak_all([(part2, storage.path(b_name))], s["voice"])
        except Exception as e:
            storage.path(b_name).unlink(missing_ok=True)
            LOGGER.warning("TTS failed: %s", type(e).__name__)
            raise HTTPException(502, "Speech synthesis temporarily unavailable") from None

        base = public_base(request)
        full = None
        a_path = storage.part_path(st["a_name"])
        if a_path.is_file():               # part 1 + part 2 as one story, for replay and favourites
            storage.concat([a_path, storage.path(b_name)], storage.path(full_name))
            a, b = timings(st["a_bounds"]), timings(b_bounds, st["a_ms"])
            full = {"story": st["part"]["story"] + "\n" + part2,
                    "audio_url": f"{base}/audio/{full_name}",
                    **{k: a[k] + b[k] for k in a}}
            a_path.unlink(missing_ok=True)

        st["result"] = {"story": part2, "audio_url": f"{base}/audio/{b_name}", **timings(b_bounds), "full": full}
        st["choice"] = req.choice
    background.add_task(storage.cleanup)
    return st["result"]


AUDIO_NAME = re.compile(r"[0-9a-f]{32}\.mp3")


class FavoriteReq(BaseModel):
    audio: str          # the MP3 file name from the story's audio_url
    keep: bool = True   # True = add to favourites (pin), False = removed from favourites


@app.post("/box/favorite")
def box_favorite(req: FavoriteReq, aid=Depends(device)):
    """The box's favourites list: pinned stories are never deleted by the cleanup."""
    if not AUDIO_NAME.fullmatch(req.audio):
        raise HTTPException(400, "Bad audio name")
    if not req.keep:
        storage.unpin(req.audio)
        return {"ok": True}
    if not storage.pin(req.audio):
        raise HTTPException(404, "Audio no longer exists")
    return {"ok": True}


@app.get("/audio/{name}")
def audio(name: str):
    """A story MP3 from the server's disk, for the box to play."""
    if not AUDIO_NAME.fullmatch(name):
        raise HTTPException(404, "Not found")
    p = storage.find(name)
    if not p:
        raise HTTPException(404, "Not found")
    return FileResponse(p, media_type="audio/mpeg", headers={"Cache-Control": "private, no-store"})


@app.get("/admin", include_in_schema=False)
def admin_page():
    return FileResponse("static/admin.html")


@app.get("/admin/", include_in_schema=False)
def admin_page_slash():
    from fastapi.responses import RedirectResponse
    return RedirectResponse("/admin", status_code=308)

app.mount("/", StaticFiles(directory="static", html=True), name="static")