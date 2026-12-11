"""Supabase Storage for the story MP3s (Render's disk is wiped on every restart).

Uses Supabase's plain REST API, so no extra SDK is needed.
Needs SUPABASE_URL and SUPABASE_SERVICE_KEY (server-side only, never put it in the website or the box).
"""
import os
import httpx

BUCKET = os.environ.get("SUPABASE_BUCKET", "story-audio")


def _base():
    url = os.environ.get("SUPABASE_URL", "").rstrip("/")
    if not url:
        raise RuntimeError("SUPABASE_URL is not set. See README.md, step 1.")
    return url


def _headers(extra=None):
    key = os.environ.get("SUPABASE_SERVICE_KEY", "")
    if not key:
        raise RuntimeError("SUPABASE_SERVICE_KEY is not set. See README.md, step 1.")
    h = {"apikey": key}
    if key.startswith("eyJ"):            # legacy JWT-style service_role key
        h["Authorization"] = f"Bearer {key}"
    h.update(extra or {})
    return h


def public_url(name):
    return f"{_base()}/storage/v1/object/public/{BUCKET}/{name}"


def ensure_bucket():
    """Create the public bucket on first start. Does nothing if it already exists."""
    r = httpx.post(f"{_base()}/storage/v1/bucket", headers=_headers(),
                   json={"id": BUCKET, "name": BUCKET, "public": True}, timeout=15)
    if r.status_code >= 400 and "already exists" not in r.text.lower() and r.status_code != 409:
        r.raise_for_status()


def upload_audio(name, data: bytes):
    """Upload an MP3 and return its public https URL."""
    r = httpx.post(f"{_base()}/storage/v1/object/{BUCKET}/{name}",
                   headers=_headers({"Content-Type": "audio/mpeg", "x-upsert": "true"}),
                   content=data, timeout=60)
    r.raise_for_status()
    return public_url(name)


def cleanup(keep=200):
    """Keep only the newest `keep` MP3s so the free storage quota never fills up."""
    try:
        r = httpx.post(f"{_base()}/storage/v1/object/list/{BUCKET}", headers=_headers(),
                       json={"prefix": "", "limit": 1000, "offset": 0,
                             "sortBy": {"column": "created_at", "order": "asc"}}, timeout=20)
        r.raise_for_status()
        names = [o["name"] for o in r.json() if o.get("id")]
        extra = names[:-keep] if len(names) > keep else []
        if extra:
            httpx.request("DELETE", f"{_base()}/storage/v1/object/{BUCKET}", headers=_headers(),
                          json={"prefixes": extra}, timeout=30).raise_for_status()
    except Exception as e:           # cleanup must never break a story
        print("audio cleanup failed:", e)
