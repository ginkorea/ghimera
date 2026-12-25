# Put a site live

Six steps, from a config you write to a site that is read on a schedule, and back out again. No C++, no restart. The site,
the names and the times here are made up.

You need to know how your collector was started, because the commands name the same files:

| | Runs as `serve` | Runs as `api` |
|---|---|---|
| the folder of configs | `--specs ./specs` | `--specs ./specs` |
| the decisions file | `--decisions ./decisions.toml` | `--decisions ./decisions.toml` |
| new decisions without a restart | `--reload-decisions` | `--reload-decisions` |
| where golive reaches it | the folder is enough | `--socket ./state/collector.sock`, or the port of `--service` |

Run golive on the machine the collector runs on, as the same user.

## 1. Write the config and the decision

`harbor-news.toml` says what to read and when:

```toml
schema = "ghimera.watch/2"
watch_id = "harbor-news"
title = "Harbor News, local pages"
record_source = "outlet_fetch"
schedule = "15 */2 * * *"              # minute 15 of every second hour
schedule_timezone = "Asia/Tokyo"

[[sites]]
site_id = "harbor-news.local"
hosts = ["www.harbor-news.example"]
seeds = [{ url = "https://www.harbor-news.example/local/", kind = "list" }]
follow = ["/local/[0-9]+\\.html$"]     # the links on the list that are articles
max_items_per_run = 20

[sites.extraction]
language = "ja"
```

`harbor-news-decision.toml` says that you decided to read it. Without a decision nothing is fetched.

```toml
schema = "ghimera.decisions/1"

[[decision]]
id = "harbor-news.2026"
sources = ["outlet_fetch"]
hosts = ["www.harbor-news.example"]
decision = "collect"
robots = "obey"
basis = "Public local news."
decided_by = "owner"
decided_at = "2026-12-24"
```

## 2. Try it

```sh
ghimera-native check harbor-news.toml
ghimera-native try harbor-news.toml --decisions harbor-news-decision.toml
```

`check` finds mistakes in the file. `try` reads a few pages of the site and prints title, address, date and the first lines
of each, with what was refused and why. It stores and sends nothing. Change the config until this looks right: with `api`,
this is the time to get the site part right (see "Change it later").

## 3. Dry run

This contacts no site and changes nothing. It says which files would change and when the site would be read.

With `serve`:

```sh
ghimera-native golive harbor-news.toml --decision harbor-news-decision.toml \
  --specs ./specs --decisions ./decisions.toml --dry-run
```

With `api`, add where the service answers:

```sh
ghimera-native golive harbor-news.toml --decision harbor-news-decision.toml \
  --specs ./specs --decisions ./decisions.toml --api ./state/collector.sock --dry-run
```

Through the service's port instead of its socket, name the variable that holds the token, never the token:

```sh
ghimera-native golive harbor-news.toml --decision harbor-news-decision.toml \
  --specs ./specs --decisions ./decisions.toml \
  --api http://127.0.0.1:8123 --api-token GHIMERA_TOKEN --dry-run
```

## 4. Go live

The same command with `--yes` in place of `--dry-run`:

```sh
ghimera-native golive harbor-news.toml --decision harbor-news-decision.toml \
  --specs ./specs --decisions ./decisions.toml --api ./state/collector.sock --yes
```

It tries the site once more, adds the decision to `decisions.toml`, puts the config into `./specs`, hands it to the service
and reads it back from there. It ends like this:

```
The running service has it now (/srv/ghimera/state/collector.sock, collection bcd1fb0f938f25abf5c22dec2df447ee, digest b5591d2da18f).
First read: 2026-12-24 21:15 UTC (06:15 in Asia/Tokyo), in about 5 minutes.
If the collector is busy then, the site waits for its turn.
The collector was not stopped, restarted or signalled.
```

With `serve`, leave out `--api`. The collector sees the file within a minute.

## 5. Look at the first run

With `serve`, the collector prints one line for each run on its standard output. The line with `"watch_id":"harbor-news"`
has the numbers below.

With `api`, golive printed the command to use:

```sh
curl --unix-socket ./state/collector.sock \
  http://localhost/v1/collections/bcd1fb0f938f25abf5c22dec2df447ee/runs
curl --unix-socket ./state/collector.sock \
  http://localhost/v1/collections/bcd1fb0f938f25abf5c22dec2df447ee/runs/0000000000000001 | python3 -m json.tool
```

The first lists the runs. The second shows one of them, with these under `receipt`:

* `items_new`: what it collected. 0 on the first run means something is wrong.
* `refusals`: what it did not read, and why. `terms_undecided` means it does not know the decision, `robots_disallowed` that
  the site's robots.txt says no.
* `hosts`: requests and errors for each host. A name under `blocked` means the site turned the collector away.

To read the site now and not at its next time (`api`; use a new key each time):

```sh
curl --unix-socket ./state/collector.sock \
  http://localhost/v1/collections/bcd1fb0f938f25abf5c22dec2df447ee/actions \
  -d '{"action":"run_now","idempotency_key":"harbor-news-1"}'
```

Through the port, replace `--unix-socket ./state/collector.sock http://localhost` with
`-H "Authorization: Bearer $GHIMERA_TOKEN" http://127.0.0.1:8123`.

## 6. Undo

First without `--yes`, to see what it would do:

```sh
ghimera-native golive --undo harbor-news --specs ./specs --decisions ./decisions.toml \
  --api ./state/collector.sock --yes
```

A new watch is taken out of the service and the folder, and its decision out of the file unless another watch needs it. A
changed watch gets its version from before. What was taken out stays in `./specs/.golive/harbor-news.json`; what was
collected stays where it is. With `serve`, leave out `--api`.

## Change it later

Edit your copy of the config, not the one in `./specs`, and run the command of step 4 with `--replace harbor-news` added.

With `serve` anything may change. A service run as `api` keeps its place in each site, so on a watch it has had before it
takes a new schedule, pace, limits or title, but no change to a site or to how it is read. This holds after an undo as well.
For that, give the config a new `watch_id` (`harbor-news-2`), put it live, and take the old one out. What the old watch
delivered comes once more under the new name. A `web_news` watch with `publisher_articles = true` is the exception: outlets
can be added, changed and removed when the service runs with `--reload-decisions`.

If the watch is being read at that moment, golive waits up to 300 seconds for the run to end; `--wait 1800` waits longer.
Ctrl-C while it waits leaves everything as it was.

## When it says no

| It says | Do this |
|---|---|
| `No decision lets the collector read this yet` | write the decision of step 1 and name it with `--decision` |
| `the trial found nothing` | go back to step 2. If an empty site is right, add `--anyway` |
| `started without --reload-decisions` | it can't learn a new decision while it runs. Once, at a time that suits you: add the decision to the file, start the service again with `--reload-decisions`, run golive again |
| `reads the folder ..., not ...` or `Name exactly these with --decisions` | name the files the service was started with |
| `an --allow-sources that does not name` | the service may not write this `record_source`; that takes a restart with a longer list |
| `is live already, and this config would change it` | add `--replace` with the name, if you mean it |
| `would change how other live watches are read` | make the decision cover only this site's hosts |
| `The files are as they were before` | the service refused, for the reason on the line above. Nothing is left half done |
| `may NOT be reading this watch now` | the service stopped answering half way. When it answers, run the same command again |
