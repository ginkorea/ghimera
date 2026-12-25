# What is left, and how to build and test

The plan for the redesign, and the list of all 192 capabilities, are in [NEXT-STEPS.md](../NEXT-STEPS.md).

ghimera is one project in two languages. The C++ collector is in `native/`, the Python library in `src/ghimera/`. Of the
192 things the Python version can do, 180 are in C++. Python does the other twelve, so nothing is missing from the two
together. The aim is to have all of them in C++.

## Build and test the C++

Fedora: `sudo dnf install cmake ninja-build gcc-c++ pkgconf libxml2-devel sqlite-devel pcre2-devel zlib-ng-compat-devel
minizip-ng-compat-devel openssl-devel libcurl-devel`. Debian: the `-dev` packages named in [BUILD.md](../native/BUILD.md).

Run the checks from the repository root. Use Python 3.11+ with the project dependencies
for integration tests. The executable itself builds without Python.

```bash
scripts/verify.sh fast      # build, inventory and focused native regressions
scripts/verify.sh native    # native suite and five integration scripts under CTest
scripts/verify.sh bench     # seven timings per local fixture, including startup and SQLite
scripts/verify.sh release   # native suites with required fixtures, then the Python gate
```

The build defaults to `gate-work/build`. Set `GHIMERA_NATIVE_BUILD` to change it and
`CMAKE_BUILD_PARALLEL_LEVEL` to adjust the default of four build jobs. The checks use local
sockets, synthetic sites and child processes. Install PDFium through the PDF transcription
extra before configuring CMake. CMake uses the repository's own virtual environment when
it finds exactly one PDFium library. To configure an existing build explicitly, run
`cmake -S native -B gate-work/build -DGHN_TEST_PDFIUM=/absolute/path/to/libpdfium.so`.
The OCR tests use libtesseract and English trained data.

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

The release check requires the five fixture settings above and the development dependencies
in the lock file. Use `uv sync --frozen --all-extras --python 3.11` to install both the project
and development dependencies.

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
| The Python helper itself | needed for the rows above | `src/ghimera/native_worker.py`; retain for compatibility as native support expands |
| FlareSolverr and Byparr gateways ([CHALLENGES.md](CHALLENGES.md)) | Python only; the C++ collector is not connected to them | `src/ghimera/challenges.py`, `challenge_config.py`, `challenge_types.py` |

The model files (about 171 MB for the layout model, 384 MB with the tables) are not in the repository. `[page_models]`
and `[reranking]` name them with their digests.

## Not tried yet

Only the general forum reader has been tried on live sites. Most tests use synthetic sites.
The native suite has also run on ARM64 Linux. Sustained device qualification remains open.
