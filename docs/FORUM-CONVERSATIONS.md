# Forums are read as conversations

## The problem with one item per thread, and with one item per post

In Ghimera 0.4.20, a 5ch thread was one item whose body was the text of the `/l50` view:
post 1 and the **last fifty** posts, flattened into one string. Posts 2..N-50 are never
read, a reply's `>>12` points at a post that is not there, and the author of each post, its
daily ID and the order of speaking are lost in the flattening. PTT is one item per article
with the pushes (推/噓/→) flattened into the body the same way.

Splitting into one item per post fixes authorship but makes it
worse in the other direction: a post reading `>>12 それな` or `推 真的` is meaningless alone,
and relevance, stance and narratives downstream would each read it alone.

So the **reading unit is the conversation**: the thread with every post in order, the reply
graph, who said what under which daily ID, and how it grew. Per-post items exist (CI and
narratives need one record per speaker act), but every post item names its conversation and
carries the posts it answers, so no reader ever holds a post without its context.

## What is collected

| | 5ch | PTT |
|---|---|---|
| conversation | a thread: `/test/read.cgi/<board>/<key>/` (all posts, up to 1000) | an article page: the article plus every push |
| post | a numbered response (`<div class="post" data-id="N">`) | post 0 = the article; posts 1..n = pushes in order |
| post number | the response number, stable for the life of the thread (a deleted post stays as a placeholder and keeps its number) | the push's position; its **id** is a digest of (user, time, text), so a moderator deleting a push never renumbers the others |
| author | name as typed (`名無しさん` is everyone: no author), trip (`◆…`), cap (`★`), daily ID (`ID:KZ7wCmed`, per board per day) | user id and nickname (`reader1 (合成人)`); a push's user id |
| time | `<time datetime>` with offset | article `ctime` in Asia/Taipei; a push's `MM/DD HH:MM`, its year inferred from the article's |
| reply edges | `>>N`, `>>N-M`, `>>N,M` anchors in the post body | every push answers the article (parent = post 0); a `Re:` article names the conversation it answers by title |
| growth | incremental revisits use `/<key>/<last+1>-n` once all preceding posts have been seen; gaps trigger a full read | a revisit reads the page again; new pushes are those whose ids are unseen |
| identity evidence | the e-mail field is omitted | address literals are replaced with `[ip]` in conversation text and excerpts. A private destination can retain source-published origin evidence. |

The conversation's id **is** today's thread item id (`<source>.<watch>.<sha256(watch\nsite:key)[:32]>`,
with the key `army/1795831950` or `Gossiping/M.1796….A.208`), so the cutover keeps every id.

## On the wire (`ghimera.external-item/2`)

### Restricted origin evidence

A private PTT conversation recipe may set `retain_origin_evidence = true`. Generate that recipe from a Watch/1 file or an existing Watch/2 file with `native/tools/upgrade_spec.py --dialect bbs_article --retain-origin-evidence`. Use `--dialect numbered_board` for numbered posts without protected origin capture. Both layouts accept the original Watch/2 dialect spellings. The Watch/2 conversion updates each `[sites.conversation]` table and preserves the other recipe settings. For standing collection, pass `--ptt-origin-evidence private-spool` and a local `--out` directory owned by the collector with mode 0700. This keeps original responses only for rows carrying restricted PTT evidence. A downstream shipper needs its own approval to export those rows and originals. The broader `--raw-store` option still enables original retention for deployments that use it. Missions use their private evidence directory. Recipes without the site opt-in continue to deliver address-redacted records.

Each post retains its authored links, and the thread item exposes the opener's links. The PTT reader includes links from push anchors and plain text, omits the article's own URL, and leaves address-bearing URLs out of its link fields. A correction to a link destination advances the post and thread versions under their existing IDs.

On that route, `provider_record.ptt_origin` holds the platform's article footer lines and push metadata cells. Each entry identifies the exact post and account, the source URL and capture instant, and the publication time when available. `provider_record.raw` identifies the original response behind the delivered version by digest and spool key. The carrier belongs to the protected ingestion path. The reader validates addresses, resolves any derived location, and binds the evidence to the corresponding post. Public conversation objects, excerpts, and graphs use the reader's projected data.

### The conversation item (one per thread, versioned as it grows)

`thread.post_kind = "thread_start"`, `item_kind = "forum_thread"`. `text` is the whole
conversation as a reader sees it, every post in order, numbered:

```
>>1 名無しさん ID:KZ7wCmed 2026-11-28T11:12:30+09:00
前スレ：港の話 ★46 …

>>2 名無しさん ID:Qd3xP0aa 2026-11-28T11:15:02+09:00
>>1 乙
```

and the `conversation` block carries the structure:

```json
"conversation": {
  "conversation_id": "forum_web.fivech.6c08…",
  "platform": "5ch", "board": "harbour", "thread_key": "harbour/1795831950",
  "canonical_url": "https://forum.example.test/test/read.cgi/harbour/1795831950/",
  "title": "港の話 ★47",
  "post_count": 997, "complete": true, "closed": false,
  "posts": [
    {"n": 1, "post_id": "army/1795831950#1",
     "author": {"name": "名無しさん", "anonymous": true, "daily_id": "KZ7wCmed"},
     "posted_at": "2026-11-28T11:12:30+09:00", "text": "前スレ：…",
     "replies_to": [], "links": ["https://www.example.com/"]},
    {"n": 2, "post_id": "army/1795831950#2",
     "author": {"name": "名無しさん", "anonymous": true, "daily_id": "Qd3xP0aa"},
     "posted_at": "2026-11-28T11:15:02+09:00", "text": ">>1 乙", "replies_to": [1]}
  ],
  "participants": {"posts": 997, "distinct_daily_ids": 214, "named": 3},
  "growth": {"previous_version": 2, "previous_post_count": 950, "new_from": 951,
             "first_seen_at": "2026-11-28T02:20:00Z"}
}
```

* **Every version is a whole snapshot.** A version never carries "posts since last time";
  a reader holding version 3 holds the conversation. The record path already supersedes a
  posting through its versions, so the latest version is the conversation as of its fetch.
* `complete` is false when the snapshot is bounded (`max_posts`, default 1000; a PTT
  article with more pushes keeps the article and the newest pushes and says so with
  `omitted`, the count left out) or when a post the conversation has had could not be read.
* `closed` is true when the thread can grow no more. A closed thread with all its posts
  observed stops using its scheduled revisits.
* `replies_to` holds post numbers in this conversation. The edges are only ever in that
  direction (a post names what it answers); "who answered me" is their inverse and is not
  stored twice.
* `growth.new_from` is the first post number new in this version, so a reader can mark
  what changed without diffing.

### Post items and revisions

Emitted when a post is first seen. Content changes, newly observed reply targets, and repairs
to a saved reply projection advance its version under the same item ID. For an explicit
5ch reply marker with a numbered same-thread permalink, the permalink determines the
target. Plain markers and ranges still supply local reply numbers. A numbered permalink
into another thread on the same host supplies `thread.quoted_id` and a passive link.
The collector also supplies `provider_record.quoted_thread_item_id`, calculated with the
current site's item ID rule. A reader can use it to look up the quoted post collected by
that same watch and verify its provider post ID. The quote link alone schedules no fetch.
`context.replies_to` holds only local targets. A permalink correction can advance the
post and thread versions even when the visible text stays the same. The post kind can
distinguish a standalone quote, a reply, a PTT push, or the thread's opener.

The authored-link projection keeps HTTP and HTTPS URLs of up to 8,192 bytes with no credentials in the URL. The post keeps visible anchor text, including telephone and email labels. Incremental reads apply the same link rule to posts loaded from the saved snapshot.

```json
{"item_id": "forum_web.fivech.6c08….p12", "text": ">>10 それはない",
 "author": {"name": "名無しさん", "id": "KZ7wCmed@2026-11-28", "scope": "5ch.io"},
 "thread": {"post_id": "army/1795831950#12", "root_id": "army/1795831950#1",
            "parent_id": "army/1795831950#10", "post_kind": "reply"},
 "context": {"conversation_id": "forum_web.fivech.6c08…", "conversation_version": 2,
             "n": 12, "replies_to": [10],
             "answered": [{"n": 10, "author": "名無しさん ID:Qd3xP0aa",
                           "text": ">>3 桟橋の工事は…"}],
             "opening": {"n": 1, "title": "港の話 ★47", "text": "前スレ：…"}}}
```

* `item_id` = `<conversation id>.p<n>` (5ch) or `<conversation id>.c<digest16>` (PTT push;
  `.p0` for the article).
* The first explicit 5ch reply supplies `thread.parent_id` even before the target arrives.
  `context.replies_to` keeps every parsed reference. `context.answered` carries observed
  target text for up to 8 posts at 2,000 characters each. `context.opening` appears once
  the actual opener is observed. Before then the partial summary carries the thread root ID
  and omits the opener's author and post ID.
* Author keys. 5ch has no accounts: a **daily ID** is a per-board, per-day pseudonym, so its
  stable id is `<daily_id>@<JST day>` with `scope` `5ch.io`; a trip (`◆abc`) is a
  self-chosen persistent pseudonym and becomes `trip:◆abc`; a cap (`★`) is a site-issued
  handle. `名無しさん` and the board's default name are no author name at all. PTT user ids are
  accounts: `id` = the user id, `scope` = `ptt.cc`.

### Why not only the conversation, or only posts

* Only conversations: CI and narratives need a record per speaker act with its own author;
  one record per thread erases every speaker but the first.
* Only posts: every downstream reader would rebuild the thread by joining, and a reader that
  does not join reads `推 真的` alone.
* Both, linked, with the answered posts inline: relevance and stance read a post *with* what
  it answers; narrative readers take the conversation; CI reads posts and the
  `replies_to` graph.

## What readers do with it, in one paragraph

Relevance and stance families read a post item's `text` together with `context.answered`
and `context.opening` (the thread's subject); narrative discovery reads conversation items
(one document per thread, latest version); CI builds its interaction graph from post items'
`author` and `thread.parent_id`, and its exposure from the conversation's order and times.
Translation runs over both. A count of "posts about X" counts post items, never conversation
versions.

## Bounds and costs

* 5ch: a full thread is about 1-2 MB of HTML. The collector reads it on first sight and on
  scheduled revisits while the saved sequence has gaps. Once posts 1 through the latest
  observed post are present, incremental revisits read only the new posts
  (`/<last+1>-n`, typically a few KB). A snapshot of 1000 posts is about 300 KB of JSON, about
  60 KB gzip.
* PTT: one page per read; a hot article can carry several thousand pushes, bounded by
  `max_posts`.
* Revisits follow the site's `revisit_after_seconds`. A closed 5ch thread with a gap can
  use its remaining scheduled revisits.
* With `follow_growth_seconds` set, a 5ch thread is also read after its scheduled revisits. The
  board list shows a post count beside each title. A count above what was read queues the
  thread, and a run reads up to `growth_reads_per_run` queued threads per board, the longest
  unread first and each at most once per interval. A read costs one request and usually
  returns only the new posts. The queue is saved, so a thread keeps its place when a board
  goes quiet, and a list that overstates a thread causes one read rather than a repeat.
* A thread known from before its posts were kept starts at the count the board first shows. Its
  first growth read saves the whole conversation and delivers post items only for later posts.
  The thread item is whole, and a new reply still carries the text it answers.
* Feeds without a post count, such as the headline feed, keep only the scheduled revisits.

## The recipe (`ghimera.watch/1` superset)

```toml
[sites.conversation]
dialect = "5ch"            # or "ptt"
post_items = "new"         # "new" (default): one item per post, once; "none": conversations only
max_posts = 1000
incremental = true         # 5ch: revisits read /<last+1>-n
follow_growth_seconds = 10800   # 5ch, optional: read a grown thread again, at most this often
growth_reads_per_run = 20       # per board, with follow_growth_seconds
```

A site without `[sites.conversation]` is read exactly as before. The table is left out of
the spec's canonical form when absent, so every approved spec keeps its digest.

## Any other forum: `[sites.thread]`

5ch and PTT keep their own readers, for partial downloads and protected addresses. Every other forum or
comment page is described in its site file and read by one general reader (`RecipeForum` in
`native/src/forum.cpp`). Its conversations have `platform = "forum"` and the same shape as above.

* A post is known by the site's own `id`. Its number is the site's when `numbered = true`; otherwise it is
  the order in which the post was first read, and it never changes afterwards.
* A thread's first page is read on every visit, then the visit goes on from the last page it knew. Pages that
  do not fit in `pages_per_visit` are read by the next run; until then the conversation says `complete: false`.
* Votes and other `counts` are kept as read. A change in them alone never sends a post again.
* A page with no posts is remembered and read again on the site's revisit schedule, not on every run.
