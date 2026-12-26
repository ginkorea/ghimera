# A15 handoff for FlareSolverr and Byparr

**Status — 191 native capabilities and one partial capability, A15.**
Keep the original [192 capability definitions](NEXT-STEPS.md#the-192-capabilities)
and the Python implementation. The current deployment decision is to use
Python for workflows that need gateway recovery. A15 stays partial in the
native inventory.

## Which integration does a deployment need?

| Requirement | Runtime and integration | What operators can expect |
| --- | --- | --- |
| Ordinary collection without a gateway | Native collector with no gateway option | No gateway calls. An unresolved challenge stops the affected collection. |
| Check an approved local provider | Native `gateway-status` command or `--gateway-status` on the collection service | Bounded diagnostics and redacted evidence. A ready provider cannot authorize collection or remove a hold. |
| Wait for a permitted page to finish loading | Native guarded Chromium tab and optional [page readiness rule](docs/HUMAN_BROWSER.md#native-page-readiness) | The collector continues automatically if the specified content appears in the same document and the access checks pass. This belongs to A23. |
| A person must log in or verify access | Existing approved attended browser and configured assistance channel | A person acts in the selected tab. The collector checks the page again after a resume decision. This belongs to A24. |
| Existing automated gateway recovery | **Python collector** with its existing `[challenges]` recipe and the selected operator-managed FlareSolverr or Byparr service | The Python HTTP route owns this integration. A native service with a Python worker cannot run it. |

There is no automatic switch from a native run to a Python run. Select the
runtime before submitting work. Avoid scheduling the same job in both.
Existing Python recipes and saved state need no changes for this handoff.
A native research recipe containing `[challenges]` is refused before collection.

## Provider risk as of 26 December 2026

[FlareSolverr acts as a browser intermediary](https://github.com/FlareSolverr/FlareSolverr#how-it-works).
It drives Chrome and returns the page and session result. A separate
outbound proxy is optional. Ghimera's native Chromium paths already cover
ordinary rendering and approved attended capture. Neither requires this
service.

Treat FlareSolverr as **unqualified for unattended production**. Its
[release history](https://github.com/FlareSolverr/FlareSolverr/releases)
lists v3.5.2. An upstream user [reported verification failure despite a
success indication on 13 December](https://github.com/FlareSolverr/FlareSolverr/issues/1835).
Another [reported invalid results on 14 December](https://github.com/FlareSolverr/FlareSolverr/issues/1836).
These reports concern specific workflows. They do not prove a general
outage. No live provider or publisher was tested here. Byparr also lacks
live qualification in this checkout. Keep both integrations optional
and disabled by default. Do not automatically substitute another provider.

## What remains open

1. **Native A15 recovery remains incomplete.** The native provider client
   checks availability and version. Python still owns provider-specific
   recovery, private session lifetime, concurrent request coordination and
   recovery accounting. No native worker operation or cross-runtime handoff
   exists for those functions. Retain the Python path while this is true.
2. **Deployment qualification is separate.** Synthetic fixtures establish
   local behavior. They do not establish compatibility with an installed
   provider, an external publisher or every verification mechanism. Record
   provider version, deployment isolation, authorized scope and qualification
   results separately for any environment that depends on this capability.
3. **Keep access decisions independent of provider health.** A route must
   remain within approved source scope, collection decisions, robots policy,
   credentials and entitlement. A check explicitly requiring a person stays
   with that person. No provider result, readiness marker or resume decision
   alone proves authorization.
4. **Keep the completion gate honest.** Revisit `Partly` only after the
   original supported workflows can run without a Python interpreter and
   pass the same authorization, failure, cancellation, provenance, budget
   and recovery checks. Preserve refusal on unresolved challenges, prevent
   duplicate work, and keep credentials and provider bodies out of evidence
   and diagnostics. A passing browser test or provider probe alone is
   insufficient.

## Maintenance and verification

- Native policy and diagnostics live in [gateway.cpp](native/src/gateway.cpp).
  [Runner](native/src/runner.cpp) records eligible checks in `gateway_checks`.
  The CLI and preflight report `mode=status_only`, `automatic_recovery=false`
  and `recovery_runtime=python_collector`.
- Python ownership spans [configuration](src/ghimera/challenge_config.py),
  [provider sessions](src/ghimera/challenges.py),
  [evidence](src/ghimera/challenge_types.py),
  [HTTP routing](src/ghimera/http.py) and [fetch policy](src/ghimera/fetch.py).
  Preserve all five and their regression coverage.
- Recheck with synthetic fixtures from the repository root using the
  [configured test environment](docs/CHALLENGES.md). The browser cases
  require Chromium and the isolated browser tests require bubblewrap.
  Check for skips in the native log.

```sh
python -m pytest -q tests/test_challenges.py tests/test_http_fetch.py
scripts/verify.sh native
```

On 26 December 2026, the two Python suites passed 65 tests. The
lightweight build passed 507 native cases and the ONNX and tokenizer
build passed 515. All five additional CTest suites passed in each build.
The optional build initially exposed a race in the new browser test.
After synchronizing cancellation with the fixture's load signal, the
focused test passed five consecutive times in each build and both native
case suites passed again. No live site was used.

The [inventory check](scripts/capabilities.py) must account for all 192
entries. The strict `--full-native` check against a qualified ONNX and
tokenizer build must still report `Native coverage incomplete: A15`.
