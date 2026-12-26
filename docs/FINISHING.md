# What is left, and how to build and test

The plan for the redesign, and the list of all 192 capabilities, are in [NEXT-STEPS.md](../NEXT-STEPS.md).

ghimera is one project in two languages. The C++ collector is in `native/`, the Python library in `src/ghimera/`. Of the
192 capabilities, 191 have a native implementation including optional builds. A15 remains partial. See [Linux deployment and qualification](PRODUCTION.md).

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

## Native coverage and remaining dependencies

| Capability | Native support | Deployment choice |
| --- | --- | --- |
| B28–B31, PDF layout, tables, RapidOCR and Tesseract | Native | Use [pinned ONNX graphs](NATIVE.md#optional-native-inference) for layout and neural models. Whole-page Tesseract runs without ONNX. The standard Python pipeline keeps its existing settings. |
| C41, local ONNX ranking | Native | Use [WordPiece or serialized Tokenizers](OFFLINE_RERANKING.md#native-cpu-reranking) with approved CPU graphs. |
| C42, direct PyTorch files | Native | Load BERT, RoBERTa and XLM-R single-logit safetensors with the optional Tokenizers build. Other Transformers architectures still need Python. |
| C43, ranking budgets and recovery | Native | Journaled local scoring is available with the optional CPU runtime. |
| D20, worker operations | Native | All six built-in operations have native paths. See [worker selection](WORKER-PROTOCOL.md#native-operation-selection). |
| A15, optional challenge gateways | Partial | [Read-only native diagnostics](CHALLENGES.md#native-provider-diagnostics) preserve the block. Existing gateway recovery remains Python. |

Supply approved models, manifests and digests independently. The checked-in synthetic
fixtures exercise inference and recovery. Qualify the chosen weights before using them.
The native detector accepts all 75 candidate language codes. Short similar-language
texts still need evaluation, including Indonesian and Malay.

## Deployment tests

See [Milestone 6](MILESTONE-6.md) for measured ARM64 Linux results and x86-64
emulation. Run [the hardware procedure](PRODUCTION.md#qualification) on each target.
