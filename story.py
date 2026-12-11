"""Prompt building and the DeepSeek call. Everything comes from the saved settings."""
import json, os
from openai import OpenAI

LANGS = {
    "zh": {"name": "Simplified Mandarin Chinese",
           "voices": ["zh-CN-XiaoxiaoNeural", "zh-CN-XiaoyiNeural"],
           "lengths": {"short": "about 100-150 Chinese characters",
                       "medium": "about 200-300 Chinese characters",
                       "long": "about 400-700 Chinese characters"}},
    "en": {"name": "English",
           "voices": ["en-US-JennyNeural", "en-US-AriaNeural"],
           "lengths": {"short": "about 80-120 words",
                       "medium": "about 120-200 words",
                       "long": "about 250-450 words"}},
}


def api_key(s):
    return s.get("api_key") or os.environ.get("DEEPSEEK_API_KEY", "")


def client(s, key=None):
    key = key or api_key(s)
    if not key:
        raise RuntimeError("No API key set. Put DEEPSEEK_API_KEY in the .env file next to server.py.")
    return OpenAI(api_key=key, base_url=s["base_url"], timeout=60)


def system_prompt(s):
    lang = LANGS[s["language"]]
    return f"""You are a gentle storyteller for children aged 4 to 8.
Write a brand-new story for children in {lang['name']} using ALL the story elements the user gives you.
The element descriptions may be in another language; the story itself must be only in {lang['name']}.

Rules:
- Length: {lang['lengths'][s['length']]}.
- Structure: beginning, development, main event or conflict, ending.
- Happy, warm ending. Nothing scary, violent, or sad.
- Conflict and resolution: the main conflict must require genuine effort to resolve. The protagonist must make at least two attempts to solve the problem, with at least one attempt failing or creating a new obstacle. The protagonist should then think creatively, learn from the setback, or ask for help before finding a solution. Do not resolve the main conflict immediately or in just a few sentences. Make the problem-solving process an important part of the story, while keeping the challenges safe and age-appropriate. Keep it simple so children can understand the problem and how it is solved.
- Be creative and avoid repeatedly using the same side characters across stories. Each new story should introduce a different supporting character, chosen from a wide variety of animals, creatures, or imaginative personalities.
- Do not use names, characters or items from existing famous stories.
- Short, simple sentences that are easy to read aloud.
- Plain text only: no emojis, no markdown, no words from other languages.
- Every element (character, location, event, and item if given) must clearly appear in the story. The connection between elements must be reasonable.

Return ONLY valid JSON in this format:
{{"title": "story title", "story": "story text"}}"""


def generate_story(cards, s):
    lines = [f"- {c['category']}: {c['name']} ({c['description']})" for c in cards]
    resp = client(s).chat.completions.create(
        model=s["model"],
        messages=[{"role": "system", "content": system_prompt(s)},
                  {"role": "user", "content": "Story elements:\n" + "\n".join(lines)}],
        temperature=1.0,
    )
    text = resp.choices[0].message.content.strip()
    text = text.replace("```json", "").replace("```", "").strip()
    return json.loads(text)


def test_key(s, key=None):
    try:
        client(s, key).chat.completions.create(
            model=s["model"], messages=[{"role": "user", "content": "Say OK"}], max_tokens=5)
        return True, "The key works."
    except Exception as e:
        return False, f"{type(e).__name__}: {e}"