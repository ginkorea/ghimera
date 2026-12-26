# Configurable local challenge recovery

These configured integrations shipped on the ghimera 0.4.0 line after the
immutable 0.3.0 artifacts. Release status is distinct from acceptance against
representative production CAPTCHA sites, which remains open.

## Native provider diagnostics

The C++ integration is **partial**. By default it makes no gateway calls.
The [A15 handoff](../CHALLANGE-HANDOFF.md) covers current provider risk and
runtime selection. The Python collector owns gateway recovery. Running a
Python worker under the native service does not enable that integration.
Native gateway status and preflight report `automatic_recovery=false` and
`recovery_runtime=python_collector`.
Use a dedicated file with a reviewed `[challenges]` section. For one local
status check against the configured provider, run the following command
with an exact authorized origin.

```sh
ghimera-native gateway-status gateway.toml https://publisher.example
```

The provider must have an explicit numeric loopback HTTP endpoint ending in
`/v1`. The diagnostic sends a read-only GET to the local service root. It
sends no source address, credential or cookie. Readiness requires a JSON
provider readiness message and matching version. A provider without this
status format remains unverified. There is no redirect, provider fallback
or status-based authorization. The test providers are synthetic.

On a collection service, opt in with `--gateway-status FILE`. Preflight
validates the configuration offline. For eligible challenged responses
the collector retains the original refusal, holds the host, checks the
local provider and records a bounded `gateway_checks` entry in the run
receipt. The entry gives the policy and response digests, provider,
version, attempt, site, status, reason and operator action. The gateway
response body is discarded. The check respects the attempt ceiling,
remaining request time and a five-second maximum. Replay, redirected,
session-bound, Tor, attended browser and API requests are excluded.
Native diagnostics accept canonical standard-port origins and refuse
automated verification settings.

An operator can inspect the refusal and use the independently approved
attended-browser procedure if applicable. Native diagnostics never release
a hold, submit challenges, obtain or replay clearance cookies, or initiate
another source request. Existing Python integration settings and behavior
are unchanged. The remaining sections describe that Python integration.

## Integration status and activation

Use the existing Patchright renderer for ordinary JavaScript pages. Select one
local gateway explicitly for challenge recovery; do not swap drivers or try a
succession of unverified solvers automatically. The configured provider is an
interchangeable recovery port, not a promise that every CAPTCHA is solvable.

| Capability | Development source | Live acceptance |
|---|---|---|
| Isolated Patchright rendering | Implemented | Local isolated-browser fixture verified |
| FlareSolverr recovery | Implemented, version-pinned policy | Real gateway/site acceptance open |
| Byparr 2.x Camoufox gateway | Implemented, explicit seconds dialect | Real gateway/site acceptance open |
| Byparr 3.x gateway | Implemented, explicit millisecond dialect | Real gateway/site acceptance open |
| Private exact-origin clearance cache | Implemented, bounded and concurrent | Local HTTP integration verified |
| Nodriver, Buster/audio solving | Not integrated | Open |
| Same-browser human-assisted recovery | Implemented through the separate caller-bound browser port; see HUMAN_BROWSER.md | Controlled same-session continuation and bounded public DOM capture verified; real entitled login/challenge acceptance remains open |

Activation requires a separately installed gateway on the collection host,
loopback-only binding, pinned executable/image provenance, restricted egress
and private logs. Then append the matching example's `[challenges]` section to
the collector recipe, set the intended exact source origins and budgets, and
validate the complete configuration. Omitting that section disables recovery.
Verify recovery against an authorized representative source before describing
the deployment as accepted. Do not install a collector gateway on an inference
host or replace browser/session isolation with shared pool cookies.

A focused recheck on 7 October 2026 UTC passed **40 tests, zero failed, zero
skipped**, in 32.70 seconds using
`/tmp/chimera-c0-20261006/.venv/bin/python` (Python 3.11.16), importing this
checkout's `src/ghimera`. The run covered `tests/test_challenges.py` with the
installed Chromium fixture and `bwrap` network isolation. An earlier invocation
omitted `CHIMERA_TEST_BROWSER` and failed its browser setup; the complete rerun
supplied both documented browser settings. These are local fixture results,
not a full-package rerun, installed-provider acceptance or remote CAPTCHA
accuracy. No new source implementation was needed for this recheck.

## Implemented mechanism and explicit switch

The existing isolated Patchright renderer remains the ordinary JavaScript
adapter. For a public HTTPS source returning a detected challenge, configure
the optional `[challenges]` section from [the example](../examples/challenges.toml).
Omit that section to disable automatic recovery. Origins, provider revision,
cookie names, cache size/TTL, timeout and attempt budget are configuration—not
Python edits. Effective non-secret policy is retained in the run receipt.

`ChallengeConfig` owns validation. `CurlRoute.clear_challenge` is the recovery
port; `ChallengeSessions` implements the declared local gateway dialect. The guarded
fetch ladder invokes that port only after detecting a challenge, after the
normal source-scope/robots boundary. Its existing template remains final.
If the robots file itself is challenged, recovery reads that file first; any
resulting Disallow still stops collection. A challenge appearing only in the
rendered DOM can trigger one recovery/refetch; a second rendered challenge
remains terminal rather than creating a recursive solver loop.

The sequence is: normal fetch → detected challenge → local gateway
`request.get` → bounded in-memory clearance + matching User-Agent → normal
guarded source refetch → challenge check → ordinary extraction. Clearance
acquisition alone is not success. The provider's returned DOM is discarded;
only the refetched original response is document evidence. Gateway requests,
received bytes, latency and failures reconcile with the run's receipt/journal.
Internal gateway browser requests are not individually metered by Ghimera's
page budget; deploy a bounded gateway, not an unbounded crawling service.

Only configured cookie names are accepted. Cache scope is the exact scheme,
host and port, bounded by provider cookie expiry and configured TTL. No cookie
value, clearance token or gateway response body enters the evidence archive.
Every source use records non-secret policy/provider/expiry metadata. Cross-host
redirects cannot carry the cookie. Clearing is refused for source URLs with
configured account credentials; this adapter never sends those credentials to
a solver or combines its cookies with an entitled account's session.

Concurrent pages on one route share a single in-flight recovery per exact
origin. Waiting consumes each caller's deadline; a timed-out or cancelled
waiter does not cancel the active solver. The active call's own failure or
cancellation releases the origin so another caller can retry within its run
budget. Different origins have independent gates. Gates are bounded by the
configured origin set and owned by the route's event loop, not a global pool.

An already-acquired clearance can satisfy a waiting recovery with zero new
gateway bytes, but the caller still records a budgeted recovery attempt and
must refetch and verify its source content. An older fetch failure invalidates
only the specific clearance it used, never a replacement acquired meanwhile.
Cache eviction and expiry still apply. No detached solver task, disk cookie
store or cross-worker token transfer is introduced.

## Gateway deployment is a separate network boundary

Use a locally installed, version-pinned FlareSolverr or Byparr service bound only to
loopback. The client refuses remote endpoints, redirects and unapproved provider
versions, and never inherits a proxy or credential. Ghimera does not install,
launch, modify or publicly expose that service. Pin its container image by
digest in your own deployment configuration; do not use `latest` for production.
Use `LOG_LEVEL=warn` or `error` and keep HTML logging disabled: the inspected
upstream implementation logs Turnstile tokens at INFO. Private client storage
does not redact an independently deployed gateway's logs.

Unlike the passive browser renderer, this gateway executes source scripts with
its own network access. `operator_managed_local_browser_gateway` declares that
difference explicitly. Its egress/firewall/proxy must block private networks,
metadata endpoints and unwanted hosts; the Ghimera source-origin allowlist is
not a firewall for a separate process's subresources or redirects. Run it on
the approved collection host. Never infer permission to route through a model
host merely because a local model endpoint is configured.

This adapter is direct-route only. Tor's existing request-specific circuits do
not preserve a separate browser's IP identity; combining them would fail or
leak the selected route. Challenge-enabled onion/Tor origins refuse at config
validation instead of silently switching to direct access. Tor/browser recovery
needs a separate route-preserving implementation and acceptance.

## Select a gateway through configuration

The original `ghimera.challenges/1` FlareSolverr configuration and serialized
digest remain unchanged. New `ghimera.challenges/2` policy requires an explicit
`wire_dialect`, with non-secret provider provenance in
`ghimera.challenge-evidence/2`. There is no automatic provider fallback.

| Provider | Configuration | Request dialect |
|---|---|---|
| FlareSolverr | [original example](../examples/challenges.toml) | `maxTimeout` in milliseconds; `returnOnlyCookies=true` |
| Byparr 2.1.0 | [Camoufox example](../examples/challenges-byparr.toml) | `max_timeout` in whole seconds |
| Byparr 3.0.4 | [newer example](../examples/challenges-byparr-modern.toml) | FlareSolverr-compatible millisecond wire; cookies-only requested |

The inspected [2.1.0 dependencies](https://github.com/ThePhaseless/Byparr/blob/v2.1.0/pyproject.toml)
use Camoufox; [3.0.4 dependencies](https://github.com/ThePhaseless/Byparr/blob/v3.0.4/pyproject.toml)
use a different Playwright-based stack. Browser identity is a deployed provider
property, not something the client infers from the provider name. Pin the image
digest and require its response version to match `provider_version`.
Byparr's response version comes from its deployment `VERSION` setting; the
version string alone is not cryptographic verification of its executable.

Older Byparr returns page HTML and ignores FlareSolverr's `returnOnlyCookies`.
Ghimera bounds that response and discards the DOM; large responses may refuse.
It sends the actual seconds field instead of letting an ignored field select
the provider's default timeout. Whole-second rounding is bounded by the local
deadline, but client cancellation does not prove the separate gateway stopped
its browser. Configure the provider's own resource limits and cleanup.
The newer Byparr wire treats numbers below 1000 as seconds, so Ghimera sends a
minimum of 1000 milliseconds while retaining the caller's shorter local deadline.
Byparr clearance requires a successful source status, valid configured cookies
and matching origin/version/User-Agent; a success envelope alone is insufficient.
`tabs_till_verify` is FlareSolverr-only and refused for Byparr.

Byparr is a separately deployed GPL-3.0 service; its code and browser binaries
are not bundled, imported or installed by Ghimera. Deployment/distribution must
retain the provider's own licence notices and obligations. The Python package
adds no solver dependency or paid API. Nodriver and audio extensions are not
silently added: a compatible driver is not a proven CAPTCHA solver.

## What upstream actually provides

Sources inspected 6 October 2026:

- [Patchright](https://github.com/Kaliiiiiiiiii-Vinyzu/patchright) is the existing
  Chromium driver. Browser camouflage is not universal CAPTCHA-solving proof.
- [FlareSolverr](https://github.com/FlareSolverr/FlareSolverr) documents local
  browser challenge handling, returned cookies/User-Agent and optional
  `tabs_till_verify`. Its CAPTCHA-solvers section also explicitly warns that
  its general solvers do not work. This adapter does not promise universal
  Turnstile, reCAPTCHA or hCaptcha success.
- [Cloudflare clearance](https://developers.cloudflare.com/cloudflare-challenges/concepts/clearance/)
  distinguishes visitor-bound clearance cookies from single-use Turnstile
  tokens. A token is not a cookie and is not reused across the crawler pool.
- [Buster](https://github.com/dessant/buster) is an audio-assistance extension,
  not a verified offline speech model or a service this package has integrated.
- [Camoufox](https://github.com/daijro/camoufox) is available through the explicit
  Byparr 2.x gateway integration, not as an interchangeable passive renderer.
- [nodriver](https://github.com/ultrafunkamsterdam/nodriver) remains an alternate
  browser candidate. Its licence obligations and equivalent network/resource
  behavior must be checked before integration; it is not silently vendored.

Challenges normally require the remote site's validation services. Hosting the
browser/solver locally avoids a paid solving API; it does not make the target
site or CAPTCHA validation work offline.

Login/paywall and robots refusals retain their own semantics. An embedded
CAPTCHA on a login or subscription wall does not turn it into a public source.
Unsupported challenges remain `challenge_not_solved`. Caller-supplied authorized
sessions remain available through [source sessions](SOURCE_SESSIONS.md).

## Acceptance status

Local HTTP integration exercises source challenge → provider wire → private
clearance → refetch, exact-origin reuse, expiry, failed/still-challenged results,
bounded oversized responses, provider/version validation, redirect refusal,
robots/entitlement separation and complete harvest/journal reconciliation.
Those checks prove the adapter, not upstream challenge-solving accuracy.
New Byparr checks cover both request dialects, provider/source-status validation,
legacy policy serialization and versioned harvest/journal replay. They use local
HTTP fixtures, not an installed Byparr browser or a remote challenge website.

The provider-extension full gate on 6 October 2026 used
`/tmp/chimera-c0-20261006/.venv/bin/python` (Python 3.11.16), importing this
checkout's `src/ghimera`. Offline lock validation resolved 137 packages; lint
passed, all 125 checked files were formatted, and strict typing passed for 88
source files. The complete suite passed **457 tests, zero failed, zero skipped**
in 485.70 seconds. This verifies client integration and regressions, not the
independently deployed providers' accuracy on public CAPTCHA sites.

The complete `scripts/gate.sh` run on 6 October 2026 used
`/tmp/chimera-c0-20261006/.venv/bin/python`, Python 3.11.16, importing this
worktree's `src/ghimera`. Offline lock validation resolved 137 packages; lint
and formatting passed for 111 files, strict typing passed for 79 source files,
and the suite passed **378 tests, zero failed, zero skipped**, in 405.97 seconds.
The installed Chromium fixture ran with network isolation; fixture servers
were local. No live solver, remote challenge target or inference service was
used. An initial full run found a stale mutation-test anchor after a second
budget-reservation call was added; its witness was made context-specific,
not skipped or weakened, before this clean full rerun.

Still open: a deployed, egress-restricted real gateway, representative authorized
public challenge sites, more solver adapters,
human-assisted interaction, and same-browser handling where a clearance cookie
cannot be replayed by the ordinary HTTP client. These gaps must remain explicit.

The subsequent full package gate including the version-2 semantic prompt
profile passed on 6 October 2026: **472 passed, zero failed, zero skipped**,
500.74 seconds, with the same owned Python 3.11.16 interpreter and isolated
local browser. Lint/formatting passed for 127 files and strict typing for 89
source files. No live gateway was listening on the configured local solver
ports during that check; this does not close remote challenge acceptance.

The concurrent-clearance update was validated using
`/tmp/chimera-c0-20261006/.venv/bin/python` (Python 3.11.16), importing this
worktree's `src/ghimera`: **86 passed, zero failed, zero skipped**, in 108.08
seconds across `test_challenges.py`, `test_http_fetch.py`,
`test_source_sessions.py` and `test_browser_redirects.py`. Changed-file lint
and formatting passed, and strict typing passed for the two changed source
modules. The concurrency witness failed before the change (three gateway
requests instead of one). The green run used loopback HTTP fixtures and the
isolated local Chromium fixture, not a real remote CAPTCHA or installed
FlareSolverr/Byparr. This was a focused regression run, not a fresh full-package
gate or publication.

The subsequent full package gate including complete batched semantic review
passed on 7 October 2026 UTC: **624 passed, zero failed, zero skipped**, in
533.69 seconds, using `/tmp/chimera-c0-20261006/.venv/bin/python` (Python
3.11.16), importing this worktree's `src/ghimera`. Lint/formatting passed for
140 files and strict typing for 95 source files. The challenge regressions used
local HTTP servers and the installed isolated Chromium fixture. This is still
not real-provider or remote-site CAPTCHA acceptance.

A separate read-only local runtime check on 7 October 2026 UTC found no listener
on the example's loopback port 8191. Docker's executable was present, but its
native read-only container query failed because `/var/run/docker.sock` was
absent. A sandboxed Podman query could not obtain its runtime configuration;
neither check installed a gateway or altered a daemon, runtime directory or
network policy. These findings explain why that example endpoint cannot yet
provide real-gateway acceptance; they do not prove that every possible gateway
or collection host is unavailable. The client/source tests remain distinct
from a deployed, egress-restricted browser gateway and representative remote
challenge validation.
