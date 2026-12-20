"""Move your accounts and cards from the old Supabase database to the new server. Two steps:

1) On your PC (with the VPN on, since Supabase is blocked in China):
       python copy_database.py export "postgresql://...supabase connection string..."
   This writes storybox_backup.json.

2) Upload storybox_backup.json to the server next to server.py, then on the server:
       .venv/bin/python copy_database.py import storybox_backup.json

Copies: accounts (box tokens keep working), each account's cards and story settings, starter cards.
Does not copy website logins (just log in again) or story MP3s (they are temporary anyway).
Safe to run the import more than once. If a box already registered on the new server,
its cards are replaced with the ones from the backup.
"""
import json, sys

TABLES = {
    "accounts": "SELECT id, token_hash, token_hint, created_at, last_seen FROM accounts",
    "account_settings": "SELECT account_id, key, value FROM account_settings",
    "cards": "SELECT account_id, uid, category, name, description, enabled, created_at FROM cards",
    "template_cards": "SELECT uid, category, name, description, enabled FROM template_cards",
    "settings": "SELECT key, value FROM settings WHERE key <> 'api_key'",
}


def export(url, out="storybox_backup.json"):
    import psycopg
    from psycopg.rows import dict_row
    data = {}
    with psycopg.connect(url, row_factory=dict_row, prepare_threshold=None) as c:
        for t, q in TABLES.items():
            data[t] = c.execute(q).fetchall()
    with open(out, "w", encoding="utf-8") as f:
        json.dump(data, f, ensure_ascii=False, indent=1)
    print(f"Saved {out}:", {t: len(r) for t, r in data.items()})


def do_import(path):
    from dotenv import load_dotenv
    load_dotenv()
    import db
    data = json.load(open(path, encoding="utf-8"))
    db.init()
    with db.conn() as c:
        # accounts get new ids here; match them by token hash so cards land on the right box
        new_id = {}
        for a in data.get("accounts", []):
            c.execute("INSERT INTO accounts(token_hash, token_hint, created_at, last_seen) VALUES(%s,%s,%s,%s) "
                      "ON CONFLICT (token_hash) DO NOTHING",
                      (a["token_hash"], a["token_hint"], a["created_at"], a["last_seen"]))
            new_id[a["id"]] = c.execute("SELECT id FROM accounts WHERE token_hash=%s", (a["token_hash"],)).fetchone()["id"]
        for s in data.get("account_settings", []):
            if s["account_id"] in new_id:
                c.execute("INSERT INTO account_settings(account_id, key, value) VALUES(%s,%s,%s) "
                          "ON CONFLICT (account_id, key) DO UPDATE SET value=EXCLUDED.value",
                          (new_id[s["account_id"]], s["key"], s["value"]))
        moved = {new_id[x["account_id"]] for x in data.get("cards", []) if x["account_id"] in new_id}
        for aid in moved:   # a box that registered here already got starter cards: replace them
            c.execute("DELETE FROM cards WHERE account_id=%s", (aid,))
        for x in data.get("cards", []):
            if x["account_id"] in new_id:
                c.execute("INSERT INTO cards(account_id, uid, category, name, description, enabled, created_at) "
                          "VALUES(%s,%s,%s,%s,%s,%s,%s) ON CONFLICT (account_id, uid) DO NOTHING",
                          (new_id[x["account_id"]], x["uid"], x["category"], x["name"], x["description"],
                           x["enabled"], x["created_at"]))
        if data.get("template_cards"):
            c.execute("DELETE FROM template_cards")
            for x in data["template_cards"]:
                c.execute("INSERT INTO template_cards(uid, category, name, description, enabled) VALUES(%s,%s,%s,%s,%s)",
                          (x["uid"], x["category"], x["name"], x["description"], x["enabled"]))
        for s in data.get("settings", []):
            c.execute("INSERT INTO settings(key, value) VALUES(%s,%s) ON CONFLICT (key) DO UPDATE SET value=EXCLUDED.value",
                      (s["key"], s["value"]))
    print("Imported:", {t: len(data.get(t, [])) for t in TABLES})
    if db._pool is not None:      # close the connections so the script exits right away
        db._pool.close()


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "export":
        export(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == "import":
        do_import(sys.argv[2])
    else:
        sys.exit(__doc__)
