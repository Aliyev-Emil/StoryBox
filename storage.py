"""Story MP3s on the server's own disk (Alibaba Cloud ECS).

Files live in AUDIO_DIR (default: the audio/ folder next to this file).
The server hands them to the box at /audio/<name>. Only the newest 200 are kept,
except favourites: a box can pin a story (AUDIO_DIR/keep/<name>), and pinned files are never cleaned up.
Branching stories keep their part-1 narration in AUDIO_DIR/parts until part 2 is made (deleted after 2 hours).
"""
import os
from pathlib import Path

AUDIO_DIR = Path(os.environ.get("AUDIO_DIR") or Path(__file__).resolve().parent / "audio")


import time

KEEP_DIR = AUDIO_DIR / "keep"
PARTS_DIR = AUDIO_DIR / "parts"
PARTS_MAX_AGE = 2 * 3600


def ensure_dir():
    AUDIO_DIR.mkdir(parents=True, exist_ok=True)
    KEEP_DIR.mkdir(parents=True, exist_ok=True)
    PARTS_DIR.mkdir(parents=True, exist_ok=True)


def part_path(name):
    return PARTS_DIR / name


def path(name):
    return AUDIO_DIR / name


def find(name):
    """The MP3 to serve: the normal file, or the pinned copy if the normal one was cleaned up."""
    for p in (AUDIO_DIR / name, KEEP_DIR / name):
        if p.is_file():
            return p
    return None


def pin(name):
    """Keep this MP3 forever (a favourite). A hard link costs no extra disk space.
    Returns False if the audio no longer exists."""
    kept = KEEP_DIR / name
    if kept.is_file():
        return True
    src = AUDIO_DIR / name
    if not src.is_file():
        return False
    try:
        os.link(src, kept)
    except OSError:                   # e.g. a different disk: fall back to a real copy
        import shutil
        shutil.copyfile(src, kept)
    return True


def unpin(name):
    (KEEP_DIR / name).unlink(missing_ok=True)


def cleanup(keep=200):
    """Delete all but the newest `keep` MP3s so the disk never fills up."""
    try:
        files = sorted(AUDIO_DIR.glob("*.mp3"), key=lambda p: p.stat().st_mtime)
        for p in files[:-keep] if len(files) > keep else []:
            p.unlink(missing_ok=True)
        now = time.time()
        for p in PARTS_DIR.glob("*.mp3"):            # part-1 narration nobody finished
            if now - p.stat().st_mtime > PARTS_MAX_AGE:
                p.unlink(missing_ok=True)
    except Exception as e:            # cleanup must never break a story
        print("audio cleanup failed:", e)


# ---------- MP3 helpers for branching stories ----------
_BITRATES = {  # kbit/s by (MPEG-1 or MPEG-2/2.5, layer)
    (1, 1): [0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448],
    (1, 2): [0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384],
    (1, 3): [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320],
    (2, 1): [0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256],
    (2, 2): [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160],
    (2, 3): [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160],
}
_RATES = {1: [44100, 48000, 32000], 2: [22050, 24000, 16000], 25: [11025, 12000, 8000]}


def _skip_id3(data):
    """Offset of the first audio byte (after an ID3v2 tag, if there is one)."""
    if data[:3] == b"ID3" and len(data) >= 10:
        size = (data[6] & 0x7F) << 21 | (data[7] & 0x7F) << 14 | (data[8] & 0x7F) << 7 | (data[9] & 0x7F)
        return 10 + size
    return 0


def duration_ms(path):
    """Length of an MP3 in milliseconds, by walking its frames."""
    data = Path(path).read_bytes()
    i, seconds = _skip_id3(data), 0.0
    while i + 4 <= len(data):
        b1, b2 = data[i + 1], data[i + 2]
        if data[i] == 0xFF and (b1 & 0xE0) == 0xE0:
            ver_bits, layer_bits = (b1 >> 3) & 3, (b1 >> 1) & 3
            br_i, sr_i, pad = (b2 >> 4) & 15, (b2 >> 2) & 3, (b2 >> 1) & 1
            if ver_bits != 1 and layer_bits != 0 and br_i not in (0, 15) and sr_i != 3:
                ver = {3: 1, 2: 2, 0: 25}[ver_bits]
                layer = {3: 1, 2: 2, 1: 3}[layer_bits]
                br = _BITRATES[(1 if ver == 1 else 2, layer)][br_i] * 1000
                sr = _RATES[ver][sr_i]
                if layer == 1:
                    samples, size = 384, (12 * br // sr + pad) * 4
                elif layer == 2:
                    samples, size = 1152, 144 * br // sr + pad
                else:
                    samples = 1152 if ver == 1 else 576
                    size = (144 if ver == 1 else 72) * br // sr + pad
                if size > 4:
                    seconds += samples / sr
                    i += size
                    continue
        i += 1
    return round(seconds * 1000)


def concat(paths, out):
    """Join MP3s into one file (same voice and format, so the frames can simply follow each other)."""
    with open(out, "wb") as f:
        for n, p in enumerate(paths):
            data = Path(p).read_bytes()
            f.write(data if n == 0 else data[_skip_id3(data):])