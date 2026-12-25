"""How often the native language detector and lingua, which the Python version uses, say the same.

    PYTHON language_agreement.py GHIMERA_NATIVE [--texts N] [--join N]

PYTHON is the Python version's own, with lingua. The texts are tests/fixtures/languages.tsv and the
translated messages of the programs installed here (/usr/share/locale), whose language is known; with
--join, N messages are put together to make a text as long as a short article. Nothing is downloaded.
"""

import argparse
import gettext
import glob
import hashlib
import json
import re
import subprocess
import tempfile
from pathlib import Path

from lingua import Language, LanguageDetectorBuilder

LANGUAGES = {"zh": "CHINESE", "ja": "JAPANESE", "en": "ENGLISH", "ko": "KOREAN", "ru": "RUSSIAN", "vi": "VIETNAMESE",
             "id": "INDONESIAN", "ms": "MALAY", "tl": "TAGALOG", "th": "THAI", "fr": "FRENCH", "de": "GERMAN", "es": "SPANISH"}
LOCALES = {"zh_CN": "zh-Hans", "zh_TW": "zh-Hant", **{code: code for code in LANGUAGES if code != "zh"}}


def messages(locale: str, wanted: int) -> list[str]:
    found = {}
    for file in sorted(glob.glob(f"/usr/share/locale/{'es' if locale == 'en' else locale}/LC_MESSAGES/*.mo")):
        try:
            with open(file, "rb") as handle:
                catalog = gettext.GNUTranslations(handle)._catalog
        except (OSError, UnicodeDecodeError, ValueError):
            continue
        taken = 0
        for key, value in catalog.items():
            if not key or not isinstance(key, str) or not isinstance(value, str) or key == value:
                continue
            text = re.sub(r"%\S*[a-zA-Z]|\{\S*?\}|<[^>]*>|https?://\S+|[_&~`$\\]", "", key if locale == "en" else value)
            text = " ".join(text.split())
            spaced = locale[:2] not in ("zh", "ja", "th")
            if not 20 <= len(text) <= 600 or (spaced and len(text.split()) < 5) or sum(map(str.isalpha, text)) < 0.6 * len(text):
                continue
            found[hashlib.sha256(text.encode()).hexdigest()] = text
            taken += 1
            if taken == 60:
                break
    return [found[key] for key in sorted(found)[:wanted]]


def main() -> None:
    options = argparse.ArgumentParser()
    options.add_argument("program")
    options.add_argument("--texts", type=int, default=300)
    options.add_argument("--join", type=int, default=1)
    chosen = options.parse_args()
    detector = LanguageDetectorBuilder.from_languages(*(getattr(Language, name) for name in LANGUAGES.values())).build()
    codes = {name: code for code, name in LANGUAGES.items()}
    rows = [tuple(line.split("\t")) for line in
            (Path(__file__).parents[1] / "tests/fixtures/languages.tsv").read_text().splitlines()] if chosen.join == 1 else []
    for locale, code in LOCALES.items():
        texts = messages(locale, chosen.texts * chosen.join)
        rows += [(code, " ".join(texts[at:at + chosen.join])) for at in range(0, len(texts) - chosen.join + 1, chosen.join)]
    with tempfile.NamedTemporaryFile("w", suffix=".json") as file:
        json.dump([text for _, text in rows], file)
        file.flush()
        lines = subprocess.run([chosen.program, "probe", "languages", file.name], check=True, capture_output=True, text=True).stdout
    native = [json.loads(line)["language"] for line in lines.splitlines()]
    print(f"{'text in':8} {'texts':>5} {'told here':>9} {'right':>7} {'same as lingua':>14} {'lingua right, all texts':>23}")
    for code in dict.fromkeys(code for code, _ in rows):
        mine = [(got, detector.detect_language_of(text)) for (true, text), got in zip(rows, native, strict=True) if true == code]
        lingua = [codes.get(other.name) if other else "und" for _, other in mine]
        told = [(got, other) for (got, _), other in zip(mine, lingua, strict=True) if got != "und"]
        right = sum(got == code or (got == "zh" and code.startswith("zh")) for got, _ in told)
        same = sum(got.split("-")[0] == other for got, other in told)
        share = lambda part, whole: f"{100 * part / whole:.1f}%" if whole else "-"  # noqa: E731
        print(f"{code:8} {len(mine):5} {share(len(told), len(mine)):>9} {share(right, len(told)):>7} {share(same, len(told)):>14} "
              f"{share(sum(other == code.split('-')[0] for other in lingua), len(lingua)):>23}")


if __name__ == "__main__":
    main()
