#!/usr/bin/env python3
import argparse
import getpass
from pathlib import Path
from tempfile import TemporaryDirectory

from dotenv import load_dotenv

load_dotenv(Path(__file__).with_name(".env"))

import db
import story
import tts


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("check", "enroll"))
    args = parser.parse_args()
    if args.action == "enroll":
        token = getpass.getpass("Device token (input hidden): ")
        _, created = db.register_account(token)
        print("Device enrolled." if created else "Device already enrolled.")
        return

    db.init()
    with db.conn() as connection:
        connection.execute("SELECT 1").fetchone()
    print("PostgreSQL: OK", flush=True)
    config = db.story_settings(None)
    for language, voice in (
        ("zh", "zh-CN-XiaoxiaoNeural"), ("en", "en-US-JennyNeural")
    ):
        config.update(language=language, voice=voice, length="short")
        cards = [
            {"category": "character", "name": "Mia", "description": "a helpful child"},
            {"category": "location", "name": "park", "description": "a small park"},
            {"category": "event", "name": "find a kite", "description": "a kite is lost"},
        ]
        result = story.generate_story(cards, config)
        print(f"DeepSeek ({language}): OK", flush=True)
        with TemporaryDirectory() as folder:
            path = Path(folder) / "smoke.mp3"
            timings = tts.synthesize(result["story"], str(path), voice)
            if path.stat().st_size == 0 or not timings:
                raise RuntimeError(f"TTS ({language}): MP3 or sentence timings missing")
        print(f"TTS ({language}): MP3 and sentence timings OK", flush=True)


if __name__ == "__main__":
    main()
