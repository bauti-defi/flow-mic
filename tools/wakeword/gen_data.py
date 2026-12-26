"""Generate synthetic "hey rick" positives and negative speech with macOS `say`.

Outputs 16 kHz mono WAVs plus manifest.json (voice, kind, text) under --out.
Train/validation splits are done by voice in train.py so held-out voices stay unseen.
"""

import argparse
import json
import os
import subprocess
from concurrent.futures import ThreadPoolExecutor

from features import read_wav16

# Natural-sounding English voices installed with macOS by default (+ downloadable ones).
VOICES = [
    "Samantha", "Daniel", "Karen", "Moira", "Tessa", "Rishi", "Aman", "Tara", "Kathy",
    "Ralph", "Fred", "Albert", "Junior", "Flo (English (US))", "Flo (English (UK))",
    "Sandy (English (US))", "Sandy (English (UK))", "Shelley (English (US))",
    "Shelley (English (UK))", "Grandma (English (US))", "Grandpa (English (US))",
    "Eddy (English (US))", "Eddy (English (UK))", "Reed (English (US))", "Reed (English (UK))",
    "Rocko (English (US))", "Rocko (English (UK))",
]

POS_PHRASES = [
    "hey rick",
    "Hey, Rick!",
    "hey rick.",
    "hey... rick",
    "hey rick?",
]

# Hard negatives: near-miss words/phrases that must NOT trigger.
HARD_NEG = [
    "hey", "rick", "rich", "pick", "wick", "rick and morty", "rick sanchez",
    "hey there", "hey man", "hey buddy", "hey ryan", "hey rich", "hey nick",
    "hey ricky", "hey rachel", "hey rita", "hey kira", "hey siri", "okay google",
    "hey alexa", "hey jarvis", "hey google", "hey look", "hey wait", "hey you",
    "say rick", "a rick", "the rick", "rick said", "rick's here", "hey, quick",
    "hey, bring", "hey, really", "hey, right", "hey, read", "hey, resume",
]

NEG_SENTENCES = [
    "Please remind me to buy milk and eggs on the way home.",
    "The quick brown fox jumps over the lazy dog.",
    "What is the weather going to be like tomorrow afternoon?",
    "Open the garage door and turn off the kitchen lights.",
    "I need to finish the report before the meeting at three.",
    "Can you schedule a dentist appointment for next Tuesday?",
    "Let's meet for coffee around ten tomorrow morning.",
    "Set a timer for fifteen minutes while I make some tea.",
    "Remember that the keys are in the top left drawer.",
    "How many calories are in a banana and a cup of yogurt?",
    "Write down that the package arrives on Thursday evening.",
    "Add bread, butter, and coffee to my shopping list.",
    "What was the score of the game last night?",
    "Play some quiet jazz music in the living room.",
    "Turn the volume up a little bit please.",
    "Do I have any messages from my sister today?",
    "Start a new note called project ideas for next week.",
    "It's raining outside, so bring an umbrella with you.",
    "The train leaves in twenty minutes from platform two.",
    "Tell me a joke about programmers and coffee.",
    "My phone is almost dead and I forgot my charger.",
    "The restaurant on the corner is closed on Mondays.",
    "Please read that paragraph again a little slower.",
    "We should leave early to avoid the traffic.",
    "The answer is somewhere in the second chapter.",
    "Call mom when you get a chance this evening.",
    "What does the word serendipity actually mean?",
    "I think the thermostat should be set to sixty eight.",
    "There is a strange noise coming from the hallway.",
    "Let's plan the trip for the first week of June.",
    "Could you dim the screen a bit?",
    "Send a quick reply saying that I will be there soon.",
    "The library closes at six on weekends.",
    "How long does it take to boil an egg?",
    "I accidentally deleted the email again.",
    "Please continue reading from where I left off.",
    "The weather forecaster said it might snow tonight.",
    "We ran out of dish soap and paper towels.",
    "That movie was surprisingly good.",
    "Can you hear the echo in this room?",
]


def synth(voice, rate, text, path, timeout=30):
    subprocess.run(
        ["say", "-v", voice, "-r", str(rate), "--data-format=LEI16@16000", "-o", path, text],
        check=True, timeout=timeout, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
    )
    return path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="/tmp/flowmic-ww-data")
    ap.add_argument("--workers", type=int, default=8)
    args = ap.parse_args()
    os.makedirs(os.path.join(args.out, "pos"), exist_ok=True)
    os.makedirs(os.path.join(args.out, "neg"), exist_ok=True)

    jobs = []  # (kind, voice, rate, text, path)
    n = 0
    for vi, voice in enumerate(VOICES):
        for rate in (155, 185, 215):
            for text in POS_PHRASES[:5]:
                jobs.append(("pos", voice, rate, text, os.path.join(args.out, "pos", f"p{n:05d}.wav")))
                n += 1
        for rate in (130, 245):
            text = POS_PHRASES[n % 5]
            jobs.append(("pos", voice, rate, text, os.path.join(args.out, "pos", f"p{n:05d}.wav")))
            n += 1
        # Spread negative sentences across voices/rates to keep the corpus compact (~20+ min).
        for rate in (165, 205, 235):
            for ti, text in enumerate(HARD_NEG):
                if ti % 9 != vi % 9:
                    continue
                jobs.append(("neg", voice, rate, text, os.path.join(args.out, "neg", f"n{n:05d}.wav")))
                n += 1
        for rate in (160, 195, 230):
            for ti, text in enumerate(NEG_SENTENCES):
                if ti % 9 != vi % 9:
                    continue
                jobs.append(("neg", voice, rate, text, os.path.join(args.out, "neg", f"n{n:05d}.wav")))
                n += 1

    print(f"generating {len(jobs)} clips with {args.workers} workers...", flush=True)

    def run(job):
        kind, voice, rate, text, path = job
        try:
            if not (os.path.exists(path) and os.path.getsize(path) > 1000):
                synth(voice, rate, text, path)
            samples = read_wav16(path)
            if len(samples) < 1600:
                return None
            return {"kind": kind, "voice": voice, "rate": rate, "text": text, "path": path,
                    "seconds": len(samples) / 16000.0}
        except Exception as e:  # missing voice or synth error: skip that clip
            return None

    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        results = [r for r in ex.map(run, jobs) if r]
    with open(os.path.join(args.out, "manifest.json"), "w") as f:
        json.dump(results, f)
    pos_s = sum(r["seconds"] for r in results if r["kind"] == "pos")
    neg_s = sum(r["seconds"] for r in results if r["kind"] == "neg")
    print(f"wrote {len(results)} clips: pos {pos_s:.0f}s, neg {neg_s:.0f}s")


if __name__ == "__main__":
    main()
