"""PostgreSQL storage (on the Alibaba Cloud server). Every box is one account; its device token is the login.

Tables (see schema.sql)
  accounts          one row per box (only a hash of its token is stored)
  account_settings  story language, length and voice for each account
  cards             each account's own cards (same tag UID may exist in several accounts)
  template_cards    starter cards copied into every new account
  sessions          website logins
  settings          server-wide values (DeepSeek model, base URL, optional API key)

Connects with DATABASE_URL, e.g. postgresql://storybox:PASSWORD@localhost:5432/storybox (see README).
"""
import hashlib, json, os, re, secrets, time
from contextlib import contextmanager
from pathlib import Path

from psycopg.rows import dict_row
from psycopg_pool import ConnectionPool

HERE = Path(__file__).parent

CATEGORIES = ("character", "location", "event", "item")
REQUIRED = ("character", "location", "event")   # "item" is optional

# Characters the box uses for tokens: no 0/O or 1/I, so they are easy to read off the screen
TOKEN_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
TOKEN_LEN = 16

ACCOUNT_DEFAULTS = {"language": "zh", "length": "medium", "voice": "zh-CN-XiaoxiaoNeural"}
SERVER_DEFAULTS = {"model": "deepseek-flash", "base_url": "https://api.deepseek.com"}
SESSION_TTL = 30 * 24 * 3600

_pool = None


def _get_pool():
    global _pool
    if _pool is None:
        url = os.environ.get("DATABASE_URL")
        if not url:
            raise RuntimeError("DATABASE_URL is not set. See README.md, step 1.")
        _pool = ConnectionPool(
            url, min_size=1, max_size=5, timeout=15, open=True,
            check=ConnectionPool.check_connection,          # drop connections that were closed
            kwargs={"row_factory": dict_row, "prepare_threshold": None},
        )
    return _pool


@contextmanager
def conn():
    """One transaction: commits when the block ends, rolls back if it raises."""
    with _get_pool().connection() as c:
        yield c


# ---------- tokens ----------
def normalize_token(t):
    """'abcd-efgh jklm-npqr' -> 'ABCDEFGHJKLMNPQR'"""
    return re.sub(r"[^A-Z0-9]", "", str(t or "").upper())


def valid_token(t):
    return len(t) == TOKEN_LEN and all(ch in TOKEN_ALPHABET for ch in t)


def token_hash(t):
    return hashlib.sha256(normalize_token(t).encode()).hexdigest()


def pretty_token(t):
    t = normalize_token(t)
    return "-".join(t[i:i + 4] for i in range(0, len(t), 4))


def normalize_uid(uid):
    return re.sub(r"[^0-9A-Fa-f]", "", str(uid)).upper()


# ---------- server-wide settings ----------
def get_setting(key, default=None):
    with conn() as c:
        row = c.execute("SELECT value FROM settings WHERE key=%s", (key,)).fetchone()
    return row["value"] if row else default


def set_setting(key, value):
    with conn() as c:
        c.execute("INSERT INTO settings(key, value) VALUES(%s, %s) "
                  "ON CONFLICT(key) DO UPDATE SET value=EXCLUDED.value", (key, str(value)))


# ---------- accounts ----------
def find_account(token):
    t = normalize_token(token)
    if not valid_token(t):
        return None
    with conn() as c:
        row = c.execute("SELECT * FROM accounts WHERE token_hash=%s", (token_hash(t),)).fetchone()
    return dict(row) if row else None


def register_account(token):
    """Create the account for this box if it does not exist yet. Returns (account, created)."""
    t = normalize_token(token)
    if not valid_token(t):
        raise ValueError("Bad token format")
    existing = find_account(t)
    if existing:
        return existing, False
    now = int(time.time())
    with conn() as c:
        row = c.execute(
            "INSERT INTO accounts(token_hash, token_hint, created_at, last_seen) VALUES(%s,%s,%s,%s) "
            "ON CONFLICT(token_hash) DO NOTHING RETURNING id",
            (token_hash(t), t[-4:], now, 0)).fetchone()
        if row:   # None means another request created it a moment ago
            aid = row["id"]
            for k, v in ACCOUNT_DEFAULTS.items():
                c.execute("INSERT INTO account_settings(account_id, key, value) VALUES(%s,%s,%s)", (aid, k, v))
            c.execute("INSERT INTO cards(account_id, uid, category, name, description, enabled, created_at) "
                      "SELECT %s, uid, category, name, description, enabled, %s FROM template_cards", (aid, now))
    return find_account(t), bool(row)


def touch_account(aid):
    with conn() as c:
        c.execute("UPDATE accounts SET last_seen=%s WHERE id=%s", (int(time.time()), aid))


def account_info(aid):
    with conn() as c:
        return c.execute("SELECT token_hint, created_at, last_seen FROM accounts WHERE id=%s", (aid,)).fetchone()


def get_account_settings(aid):
    with conn() as c:
        rows = c.execute("SELECT key, value FROM account_settings WHERE account_id=%s", (aid,)).fetchall()
    return {**ACCOUNT_DEFAULTS, **{r["key"]: r["value"] for r in rows}}


def set_account_setting(aid, key, value):
    with conn() as c:
        c.execute("INSERT INTO account_settings(account_id, key, value) VALUES(%s,%s,%s) "
                  "ON CONFLICT(account_id, key) DO UPDATE SET value=EXCLUDED.value", (aid, key, str(value)))


def story_settings(aid):
    """Everything the story writer needs: server-wide DeepSeek config + this account's choices."""
    s = {k: get_setting(k, v) for k, v in SERVER_DEFAULTS.items()}
    s["api_key"] = get_setting("api_key", "") or ""
    if model := os.environ.get("DEEPSEEK_MODEL", "").strip():
        s["model"] = model
    if aid is not None:
        s.update(get_account_settings(aid))
    return s


# ---------- sessions ----------
def session_hash(sid):
    return hashlib.sha256(sid.encode()).hexdigest()


def create_session(aid):
    sid = secrets.token_urlsafe(32)
    with conn() as c:
        c.execute("DELETE FROM sessions WHERE expires < %s", (int(time.time()),))
        c.execute("INSERT INTO sessions(sid_hash, account_id, expires) VALUES(%s,%s,%s)",
                  (session_hash(sid), aid, int(time.time()) + SESSION_TTL))
    return sid


def session_account(sid):
    if not sid:
        return None
    with conn() as c:
        row = c.execute("SELECT account_id FROM sessions WHERE sid_hash=%s AND expires>=%s",
                        (session_hash(sid), int(time.time()))).fetchone()
    return row["account_id"] if row else None


def delete_session(sid):
    if sid:
        with conn() as c:
            c.execute("DELETE FROM sessions WHERE sid_hash=%s", (session_hash(sid),))


# ---------- cards (always scoped to one account) ----------
def validate_card(d):
    uid = normalize_uid(d.get("uid", ""))
    if not 2 <= len(uid) <= 20:
        raise ValueError("UID must be 2 to 20 hex characters (0-9, A-F)")
    if d.get("category") not in CATEGORIES:
        raise ValueError("Category must be one of: " + ", ".join(CATEGORIES))
    name = str(d.get("name", "")).strip()
    desc = str(d.get("description", "")).strip()
    if not name or not desc:
        raise ValueError("Name and description are required")
    return {"uid": uid, "category": d["category"], "name": name, "description": desc,
            "enabled": 0 if d.get("enabled") in (0, False, "0", "false") else 1}


def list_cards(aid):
    with conn() as c:
        return [dict(r) for r in c.execute(
            "SELECT uid, category, name, description, enabled, created_at FROM cards "
            "WHERE account_id=%s ORDER BY category, name", (aid,)).fetchall()]


def get_card(aid, uid):
    with conn() as c:
        row = c.execute("SELECT uid, category, name, description, enabled FROM cards "
                        "WHERE account_id=%s AND uid=%s", (aid, normalize_uid(uid))).fetchone()
    return dict(row) if row else None


def add_card(aid, d):
    card = validate_card(d)
    with conn() as c:
        if c.execute("SELECT 1 FROM cards WHERE account_id=%s AND uid=%s", (aid, card["uid"])).fetchone():
            raise ValueError(f"UID {card['uid']} already exists")
        c.execute("INSERT INTO cards(account_id, uid, category, name, description, enabled, created_at) "
                  "VALUES(%s,%s,%s,%s,%s,%s,%s)",
                  (aid, card["uid"], card["category"], card["name"], card["description"],
                   card["enabled"], int(time.time())))
    return card


def update_card(aid, old_uid, d):
    old_uid = normalize_uid(old_uid)
    card = validate_card(d)
    with conn() as c:
        if not c.execute("SELECT 1 FROM cards WHERE account_id=%s AND uid=%s", (aid, old_uid)).fetchone():
            raise KeyError(old_uid)
        if card["uid"] != old_uid and c.execute(
                "SELECT 1 FROM cards WHERE account_id=%s AND uid=%s", (aid, card["uid"])).fetchone():
            raise ValueError(f"UID {card['uid']} already exists")
        c.execute("UPDATE cards SET uid=%s, category=%s, name=%s, description=%s, enabled=%s "
                  "WHERE account_id=%s AND uid=%s",
                  (card["uid"], card["category"], card["name"], card["description"],
                   card["enabled"], aid, old_uid))
    return card


def delete_card(aid, uid):
    with conn() as c:
        c.execute("DELETE FROM cards WHERE account_id=%s AND uid=%s", (aid, normalize_uid(uid)))


def import_cards(aid, items):
    """Add new cards, update existing ones. Returns (added, updated, errors)."""
    added = updated = 0
    errors = []
    for i, d in enumerate(items, 1):
        try:
            if not isinstance(d, dict):
                raise ValueError("not a card object")
            if get_card(aid, d.get("uid", "")):
                update_card(aid, d["uid"], d)
                updated += 1
            else:
                add_card(aid, d)
                added += 1
        except ValueError as e:
            errors.append(f"Card {i}: {e}")
    return added, updated, errors


# ---------- setup ----------
def init():
    """Create tables (schema.sql is idempotent), server defaults, and the starter cards."""
    with conn() as c:
        c.execute((HERE / "schema.sql").read_text(encoding="utf-8"))
        for k, v in SERVER_DEFAULTS.items():
            c.execute("INSERT INTO settings(key, value) VALUES(%s, %s) ON CONFLICT(key) DO NOTHING", (k, v))
        has_template = c.execute("SELECT 1 FROM template_cards LIMIT 1").fetchone()
        seed = HERE / "cards_seed.json"
        if not has_template and seed.exists():
            data = json.loads(seed.read_text(encoding="utf-8"))
            for d in (data["cards"] if isinstance(data, dict) else data):
                try:
                    card = validate_card(d)
                except ValueError:
                    continue
                c.execute("INSERT INTO template_cards(uid, category, name, description, enabled) "
                          "VALUES(%s,%s,%s,%s,%s) ON CONFLICT(uid) DO NOTHING",
                          (card["uid"], card["category"], card["name"], card["description"], card["enabled"]))
