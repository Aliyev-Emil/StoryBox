"""Prompt building and the DeepSeek call. Everything comes from the saved settings."""
import json, os, re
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
    return OpenAI(api_key=key, base_url=s["base_url"], timeout=32, max_retries=0)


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
        response_format={"type": "json_object"},
        extra_body={"thinking": {"type": "disabled"}},
        max_tokens=1600,
    )
    if not resp.choices or resp.choices[0].finish_reason != "stop":
        raise ValueError("Incomplete story response")
    result = json.loads(resp.choices[0].message.content or "")
    if not isinstance(result, dict) or any(not isinstance(result.get(k), str) or not result[k].strip() for k in ("title", "story")):
        raise ValueError("Invalid story response")
    return {k: result[k].strip() for k in ("title", "story")}


def test_key(s, key=None):
    try:
        client(s, key).chat.completions.create(
            model=s["model"], messages=[{"role": "user", "content": "Say OK"}], max_tokens=5)
        return True, "The key works."
    except Exception as e:
        return False, f"{type(e).__name__}: {e}"

# ---------- Branching stories: 小绿 stops at the main event and the child chooses ----------
NARRATOR = {"zh": "小绿", "en": "Little Green"}
LIMITS = {"zh": {"question": "20 Chinese characters", "option": "12 Chinese characters",
                 "example": "小朋友，你觉得小兔子应该怎么做呢？"},
          "en": {"question": "15 words", "option": "8 words",
                 "example": "What do you think the little rabbit should do?"}}


def _common_rules(lang):
    return f"""- Happy, warm tone. Nothing scary, violent, or sad.
- Be creative and avoid repeatedly using the same side characters across stories. Introduce a different supporting character, chosen from a wide variety of animals, creatures, or imaginative personalities.
- Do not use names, characters or items from existing famous stories.
- Short, simple sentences that are easy to read aloud.
- Plain text only: no emojis, no markdown, no words from other languages than {lang}."""


def branch_start_prompt(s):
    lang = LANGS[s["language"]]
    lim = LIMITS[s["language"]]
    who = NARRATOR[s["language"]]
    return f"""You are a gentle storyteller for children aged 4 to 8. You write an INTERACTIVE story in {lang['name']}, in two parts.
The narrator is a friendly little crocodile called {who}. At the main event, {who} stops the story and asks the child to decide what the main character does next.
The element descriptions may be in another language; everything you write must be only in {lang['name']}.

Write PART 1 only:
- Part 1 is the beginning and the development, up to the main event: the moment the main character faces the main problem and must make an important decision. Stop right there, before the decision. Do not tell what happens next.
- Length of part 1: about 60% of {lang['lengths'][s['length']]} (both parts together will be {lang['lengths'][s['length']]}).
- Every element (character, location, event, and item if given) must clearly appear in part 1. The connection between elements must be reasonable.
- Then write the question {who} asks the child: one short, friendly question that speaks to the child directly, at most {lim['question']}. Example: "{lim['example']}"
- Then write exactly two options: two different things the main character could do next. Each option is a short action phrase of at most {lim['option']}, easy for a young child to understand.
- Both options must make sense at this exact moment of the story, be clearly different from each other, be safe and kind, and be able to lead to a happy ending. Neither option is "wrong".
{_common_rules(lang['name'])}

Return ONLY valid JSON in this format:
{{"title": "story title", "story": "part 1 text", "question": "the question", "options": ["option 1", "option 2"]}}"""


def branch_finish_prompt(s):
    lang = LANGS[s["language"]]
    who = NARRATOR[s["language"]]
    return f"""You are a gentle storyteller for children aged 4 to 8, finishing an INTERACTIVE story in {lang['name']}.
Part 1 stopped at the main event, where the narrator {who} (a friendly little crocodile) asked the child what the main character should do. The child has chosen. Write PART 2.

Rules:
- Begin with one sentence saying that the main character does what the child chose. Then continue from exactly where part 1 stopped. Do not repeat part 1.
- Follow the child's choice faithfully: the choice must clearly shape what happens next. Never say or suggest the choice was wrong.
- Length of part 2: about 40% of {lang['lengths'][s['length']]} (both parts together are {lang['lengths'][s['length']]}).
- Solve the main problem with real effort: if there is room, one attempt can fail or cause a small new obstacle before the main character thinks creatively or asks for help. Keep it simple enough for children to follow.
- Keep the same characters, place and style as part 1, and end with a happy, warm ending.
{_common_rules(lang['name'])}

Return ONLY valid JSON in this format:
{{"story": "part 2 text"}}"""


def _ask_json(s, system, user):
    resp = client(s).chat.completions.create(
        model=s["model"],
        messages=[{"role": "system", "content": system}, {"role": "user", "content": user}],
        response_format={"type": "json_object"},
        extra_body={"thinking": {"type": "disabled"}},
        max_tokens=1600,
    )
    if not resp.choices or resp.choices[0].finish_reason != "stop":
        raise ValueError("Incomplete story response")
    result = json.loads(resp.choices[0].message.content or "")
    if not isinstance(result, dict):
        raise ValueError("Invalid story response")
    return result


def _elements(cards):
    return "Story elements:\n" + "\n".join(f"- {c['category']}: {c['name']} ({c['description']})" for c in cards)


def generate_branch_start(cards, s):
    """Part 1 up to the main event, plus 小绿's question and two options."""
    r = _ask_json(s, branch_start_prompt(s), _elements(cards))
    ok = all(isinstance(r.get(k), str) and r[k].strip() for k in ("title", "story", "question"))
    opts = r.get("options")
    ok = ok and isinstance(opts, list) and len(opts) == 2 and all(isinstance(o, str) and o.strip() for o in opts)
    if not ok:
        raise ValueError("Invalid branch story response")
    return {"title": r["title"].strip(), "story": r["story"].strip(),
            "question": r["question"].strip(), "options": [o.strip() for o in opts]}


def generate_branch_finish(cards, s, part1, choice):
    """Part 2, following the child's choice (choice = 0 or 1)."""
    user = (f"{_elements(cards)}\n\nTitle: {part1['title']}\n\nPart 1:\n{part1['story']}\n\n"
            f"Question: {part1['question']}\n"
            f"Options: 1) {part1['options'][0]}  2) {part1['options'][1]}\n"
            f"The child chose: {part1['options'][choice]}")
    r = _ask_json(s, branch_finish_prompt(s), user)
    if not isinstance(r.get("story"), str) or not r["story"].strip():
        raise ValueError("Invalid branch story response")
    return r["story"].strip()


def question_speech(s, question, options):
    """What 小绿 says at the main event: the question, both options, and how to choose."""
    o = [re.sub(r"[。．.！!？?，,；;：:、\s]+$", "", x) for x in options]
    if s["language"] == "zh":
        return f"{question}\n第一个：{o[0]}。\n第二个：{o[1]}。\n按一下换一个，按两下就选好啦。"
    return f"{question}\nOption one: {o[0]}.\nOption two: {o[1]}.\nPress once to switch. Press twice to choose."