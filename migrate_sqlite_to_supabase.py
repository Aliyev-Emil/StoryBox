"""One-time copy of your local data/storybox.db into Supabase Postgres.

    python migrate_sqlite_to_supabase.py data/storybox.db

Reads DATABASE_URL from .env. Safe to run again (existing rows are skipped).
Copies: accounts (box tokens keep working), cards, per-account settings, starter cards.
Does not copy website logins (just log in again) or any stored API key (use the env var).
"""
import sqlite3, sys
from dotenv import load_dotenv
load_dotenv()
import db

path = sys.argv[1] if len(sys.argv) > 1 else "data/storybox.db"
src = sqlite3.connect(path)
src.row_factory = sqlite3.Row
tables = {r[0] for r in src.execute("SELECT name FROM sqlite_master WHERE type='table'")}
if "accounts" not in tables:
    sys.exit("This looks like the old single-user database (no accounts table). Nothing to copy: "
             "its cards become starter cards automatically only on a fresh server, so import them "
             "from the website with Cards > Import instead.")

db.init()
n = {}
with db.conn() as c:
    def copy(table, cols, conflict, rows, action="DO NOTHING"):
        rows = [tuple(r[k] for k in cols) for r in rows]
        sql = (f"INSERT INTO {table}({','.join(cols)}) VALUES({','.join(['%s'] * len(cols))}) "
               f"ON CONFLICT {conflict} {action}")
        for r in rows:
            c.execute(sql, r)
        n[table] = len(rows)

    # accounts keep their ids so cards and settings still point at the right box
    copy("accounts", ["id", "token_hash", "token_hint", "created_at", "last_seen"], "(id)",
         src.execute("SELECT * FROM accounts"))
    c.execute("SELECT setval(pg_get_serial_sequence('accounts','id'), (SELECT COALESCE(MAX(id),1) FROM accounts))")
    copy("account_settings", ["account_id", "key", "value"], "(account_id, key)",
         src.execute("SELECT * FROM account_settings"))
    copy("cards", ["account_id", "uid", "category", "name", "description", "enabled", "created_at"],
         "(account_id, uid)", src.execute("SELECT * FROM cards"))
    if "template_cards" in tables:
        # replace the seed-file starter cards with your own, if you had any
        rows = src.execute("SELECT * FROM template_cards").fetchall()
        if rows:
            c.execute("DELETE FROM template_cards")
            copy("template_cards", ["uid", "category", "name", "description", "enabled"], "(uid)", rows)
    if "settings" in tables:
        copy("settings", ["key", "value"], "(key)",
             [r for r in src.execute("SELECT * FROM settings") if r["key"] != "api_key"],
             action="DO UPDATE SET value=EXCLUDED.value")
print("Copied:", n)
