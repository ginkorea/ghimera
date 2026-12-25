# The two browsers of the native collector

Chromium stays a separate program. The collector starts it, or attaches to one that is open, and speaks
its DevTools protocol. Neither browser is disguised: no script is added to a page, no user agent or
fingerprint is changed, and a page that wants a login or a human check is recorded as a wall or handed
to the person. The collector never answers one.

| Option | File | What it does |
| --- | --- | --- |
| `--browser FILE` | one `[browser]` table, `engine = "devtools"` ([example](../examples/native-sealed-browser.toml)) | runs the scripts of `render_html = true` sites |
| `--attended-browser FILE` | `[human_browser]`, `adapter = "devtools"`, and `[human_assistance]` when a person may be asked ([example](../examples/native-attended-browser.toml)) | reads `attended_browser = true` sites |

`run`, `serve`, `request`, `api`, `preflight` and `try` take both. Without them the Python worker does
the same work from its own files (`engine = "patchright"`, `adapter = "patchright_cdp"`), as before.
Recipes stay as they are.

## The sealed browser

bubblewrap gives Chromium an empty network, its own processes and a private folder that is deleted
afterwards; the rest of the disk is read-only. Every request a page makes stops before it leaves the
page. The collector fetches it under the site's scope, terms, robots, pace, session and Tor route, or
refuses it. Only `GET` requests of the listed `resource_types` are fetched. Frames, new windows,
WebSockets and form posts are refused and recorded.

| Setting in `[browser]` | Type | Limits |
| --- | --- | --- |
| `executable`, `executable_sha256` | path, 64 hex digits | the browser program itself, not a wrapper script. Its digest is checked at start and after any change |
| `isolator` | path | `bwrap` |
| `work_directory`, `sandbox_work_directory` | paths | the first is private to the user; the second one folder in `/run`, 32 bytes at most |
| `max_workers` | whole number, 1 or more | pages rendered at once |
| `timeout_seconds`, `cleanup_timeout_seconds`, `settle_seconds` | seconds | `settle_seconds` is below `timeout_seconds`; the recipe's `timeout_seconds` and 120 are limits too |
| `max_input_bytes`, `max_rendered_bytes`, `max_protocol_bytes`, `max_diagnostic_bytes`, `max_resources` | whole numbers | `max_protocol_bytes` is all that passes the pipe, at least twice the larger of the first two. The collector's own limits are 8 MiB a page, 16 MiB and 128 files |
| `resource_types` | list | `script`, `stylesheet`, `image`, `font`, `fetch`, `xhr`, `media` |
| `resource_content_types` | list | plain types, without parameters |
| `ready_selector` | CSS selector, optional | the page is read once it matches something |
| `viewport_width`, `viewport_height` | whole numbers | |

A login, paywall or human check that appears only after the scripts have run holds the site like any
other wall. Nothing of the page is stored.

## The browser a person keeps open

One tab, named by `target_id`, on the pages that `origins` allows. The collector opens addresses in it,
reads the page as it stands, and detaches. It never closes the browser, reads cookies or looks into
another tab. If the tab shows a page outside `origins`, the read is refused.

* `[human_browser.navigation]`: every request and redirect of the tab's page stops until the collector has
  checked the site's hosts, stop rules, terms and robots, and its turn at the host has come. A refused
  one is never sent and the tab stays where it was. Frames and pictures inside the page are not checked.
  Time spent waiting for a turn does not count against `timeout_seconds`.
* `[human_browser.downloads]`: a PDF or DOCX by a click (`actions`), by its address
  (`navigation_content_types`), or shown in the page (`inline`). The bytes are taken as the tab receives
  them: no second request, nothing on the person's disk. The file's own bytes decide its format. A link
  that opens a new window can't be followed. With `navigation`, neither can one with a `download`
  attribute: give its address, without a selector.
* `[[human_browser.pagination]]`: `source_url` is reached by clicking `selector` on `navigation_url`.
  The selector must fit exactly one element. Needs `navigation`, and no `downloads`.
* `[human_browser.tor_verification]`: before every page, the browser's own command line must name the Tor
  proxy and no other way out, and `probe_url` must answer `"IsTor": true` over the network. Start that
  browser with `--enable-automation`, or it doesn't show its command line. The recipe says
  `route = "tor"` and lists the probe's host among the site's `hosts`, and `--tor-proxy` serves
  robots.txt. A site that says `route = "tor"` is refused in a browser that does not prove it, and the
  other way round.

### Asking the person

`assistance_reasons` lists the walls a person may be asked about: `login_wall`, `challenge_not_solved`,
`paywall`. The collector shows what stopped it, waits up to `assistance_timeout_seconds`, and goes on
only after `resume` for exactly that request. In a checked browser it then opens the page afresh. No
password or code is ever asked for.

| `[human_assistance]` | Settings | Use |
| --- | --- | --- |
| `ghimera.terminal-assistance/1` | `max_response_bytes` (73 or more), `max_response_attempts` (1 or more) | asks in the terminal the collector was started from |
| `ghimera.assistance-directory/1` | `directory`, an absolute path that only this user can read | for a service. `ghimera-native assistance --dir DIR` lists what waits; add `--resume REQUEST` or `--decline REQUEST` |

A request that nobody answered in time holds the site, by default for 6 hours. With a directory, a late
`--resume` ends that hold: the next visit goes ahead.

## Records

An item keeps a short note: which browser, which settings, and the digest of the page or file. With
`--records FILE` the run's log also holds each move before it was made, the full record of each page,
file, click, request for help and Tor proof, and each rendered page with its files.
`ghimera-native run-log` checks all of it again against the settings in the log's header: a move
without its entry, a changed page, or a capture counted twice ends with an error. A rendered page whose
record is over `journal.max_record_bytes` is named in the log and not kept.

The records have the shapes of the Python version. This collector writes `ghimera-devtools/1` as its driver
and `ghimera-devtools-response-stream/1` for files, where the Python version writes its patchright
release. The collector reads both. The Python version refuses these names until they are added to its models.
