"""Writes src/vision_texts.inc: what the Python core tells the models that look at pictures, and the reply shapes.

Run it with the Python package importable (PYTHONPATH=../src) after a change to its texts or reply types.
"""

import ast
import inspect
import json
import sys
import textwrap
from pathlib import Path

from ghimera import page_transcriber, visual_model
from ghimera.page_transcription_types import PageTranscriptionProposal, PageTranscriptionReview
from ghimera.visual_model import VisualProposal, VisualReview


def instructions(function) -> list[str]:
    tree = ast.parse(textwrap.dedent(inspect.getsource(function)))
    return [n.value for n in ast.walk(tree) if isinstance(n, ast.Constant) and isinstance(n.value, str) and len(n.value) > 200]


transcribe, check = instructions(page_transcriber.LocalPageTranscriber.transcribe)
interpret, review = instructions(visual_model.LocalVisionReader.interpret)
texts = {
    "transcribe": transcribe + json.dumps(PageTranscriptionProposal.model_json_schema()) + "\n",
    "transcribe_review": check + json.dumps(PageTranscriptionReview.model_json_schema()) + "\n",
    "interpret": interpret + json.dumps(VisualProposal.model_json_schema()) + "\n",
    "interpret_review": review + json.dumps(VisualReview.model_json_schema()) + "\n",
}
out = ["// Written by tools/make_vision_texts.py from the Python core. Do not edit."]
out += [f'{{"{name}", R"~({text})~"}},' for name, text in texts.items()]
Path(sys.argv[1] if len(sys.argv) > 1 else "src/vision_texts.inc").write_text("\n".join(out) + "\n", encoding="utf-8")
