"""Text to speech with edge-tts (free, unofficial Microsoft service). Swap this file to change provider.

synthesize() saves the MP3 and returns the sentence timings, which the box uses to turn story pages.
"""
import asyncio
import edge_tts


async def _synth(text, path, voice):
    communicate = edge_tts.Communicate(text, voice, rate="-10%", boundary="SentenceBoundary")
    boundaries = []
    with open(path, "wb") as audio_file:
        async for chunk in communicate.stream():
            if chunk["type"] == "audio":
                audio_file.write(chunk["data"])
            elif chunk["type"] == "SentenceBoundary":
                boundaries.append({
                    "text": chunk["text"],
                    "start_ms": round(chunk["offset"] / 10000),
                    "duration_ms": round(chunk["duration"] / 10000),
                })
    return boundaries


def synthesize(text, path, voice="zh-CN-XiaoxiaoNeural"):
    return asyncio.run(_synth(text, path, voice))
