# What is left, and how to build and test

The plan for the redesign, and the list of all 192 capabilities, are in [NEXT-STEPS.md](../NEXT-STEPS.md).

ghimera is one project in two languages. The C++ collector is in `native/`, the Python library in `src/ghimera/`. Of the
192 things the Python version can do, 180 are in C++. Python does the other twelve, so nothing is missing from the two
together. The aim is to have all of them in C++.

## Build and test the C++

Fedora: `sudo dnf install cmake ninja-build gcc-c++ pkgconf libxml2-devel sqlite-devel pcre2-devel zlib-ng-compat-devel
minizip-ng-compat-devel openssl-devel libcurl-devel`. Debian: the `-dev` packages named in [BUILD.md](../native/BUILD.md).

```bash
cmake -S native -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build
build/ghn_tests                                   # 478 tests, 0 failures
for t in native/tests/test_*.py; do               # the suites that drive the program from Python
  extra=; [ "$(basename "$t")" = test_records_python.py ] && extra=build/ghn_tests
  .venv/bin/python "$t" build/ghimera-native $extra || echo "failed: $t"
done
```

`native/tools/build-aarch64.sh WORK_DIR` makes the bundle for the Raspberry Pi. Its tests run under an emulator, where
the ones that start a second program or load an x86 PDFium cannot pass.

## Set up and test the Python

```bash
python3.11 -m venv .venv
.venv/bin/pip install -e '.[browser,html,documents,pdf-ocr,pdf-transcription,images,corpus]' pytest==9.1.1 jsonschema==4.26.0
export CHIMERA_TEST_BROWSER=/opt/google/chrome/chrome         # any Chrome or Chromium program
export CHIMERA_TEST_ISOLATOR=/usr/bin/bwrap                   # bubblewrap
export GHIMERA_TEST_TESSERACT=/usr/bin/tesseract
export GHIMERA_TEST_TESSDATA=/usr/share/tesseract/tessdata    # with eng.traineddata
export GHIMERA_TEST_FONT=/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf
.venv/bin/python -m pytest -q tests          # or scripts/gate.sh, which also runs ruff and mypy
```

Without those five settings about 150 tests fail for want of a browser, Tesseract or a font. With them, 28 fail and
more than 2,100 pass. [NEXT-STEPS.md](../NEXT-STEPS.md#failing-tests) lists each one with its cause.

One real fault was found this way and is mended here, in both versions: a research run whose answer the reviewer kept
refusing never ended (`src/ghimera/research.py`, `native/src/research.cpp`). Such rounds now count as rounds without
new evidence. Before that, `test_intent_research.py` and `test_research_reuse.py` ran for ever.

## What is left to bring into C++

| Ability | State | Where it belongs |
| --- | --- | --- |
| Find the parts of a PDF page with a layout model | Python only | a `ModelRunner` over ONNX Runtime for `native/src/page_models.hpp`, connected in `documents.cpp`; everything around the model is written and tested with a stand-in |
| Rebuild tables from a PDF page | Python only | the same `ModelRunner`; the TableFormer model exists for PyTorch only and first has to be exported to ONNX in three parts |
| Read scanned pages with RapidOCR | Python only | the same `ModelRunner` |
| Tesseract's modes `layout_regions` and `pdf_aware_layout_regions` | missing | `native/src/ocr.cpp`, after the layout model |
| Re-rank passages with a local model (three abilities) | refused by name | a `PairModel` in `native/src/rerank.cpp` (`make_reranker`): ONNX Runtime and a C++ tokenizer. A PyTorch model has to be exported to ONNX |
| Hold a research result's pages and graph to the browser records | missing | `native/src/browser_records.cpp` and `research_check.cpp` |
| Tell short Indonesian from Malay | stays open | `native/src/language.cpp` |
| 40 more candidate languages (35 of 75 are in) | missing | `native/src/language.cpp` and its tables |
| The Python helper itself | needed for the rows above | `src/ghimera/native_worker.py`; it can go once they are done |
| FlareSolverr and Byparr gateways ([CHALLENGES.md](CHALLENGES.md)) | Python only; the C++ collector is not connected to them | `src/ghimera/challenges.py`, `challenge_config.py`, `challenge_types.py` |

The model files (about 171 MB for the layout model, 384 MB with the tables) are not in the repository. `[page_models]`
and `[reranking]` name them with their digests.

## Not tried yet

Only the general forum reader has been tried on live sites. The rest of the new C++ has run on made-up pages, on x86_64.
The ARM64 build has run its tests under an emulator only.
