# Forums are read as conversations (D6)

Owner, 9 Dec 2026: *"forums need to look at how to read it because you need the full
conversation to make sense of it."* This is the design, written before the code.

## The problem with one item per thread, and with one item per post

Today (Ghimera 0.4.20) a 5ch thread is one item whose body is the text of the `/l50` view:
post 1 and the **last fifty** posts, flattened into one string. Posts 2..N-50 are never
read, a reply's `>>12` points at a post that is not there, and the author of each post, its
daily ID and the order of speaking are lost in the flattening. PTT is one item per article
with the pushes (推/噓/→) flattened into the body the same way.

Splitting into one item per post (plan D6 as first written) fixes authorship but makes it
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
| author | name as typed (`名無しさん` is everyone: no author), trip (`◆…`), cap (`★`), daily ID (`ID:KZ7wCmed`, per board per day) | user id and nickname (`jimmy5680 (還想飛的企鵝)`); a push's user id |
| time | `<time datetime>` with offset | article `ctime` in Asia/Taipei; a push's `MM/DD HH:MM`, its year inferred from the article's |
| reply edges | `>>N`, `>>N-M`, `>>N,M` anchors in the post body | every push answers the article (parent = post 0); a `Re:` article names the conversation it answers by title |
| growth | a revisit reads only the new posts: `/<key>/<last+1>-n` | a revisit reads the page again; new pushes are those whose ids are unseen |
| never kept | the e-mail field (Cloudflare-obfuscated `mailto:`; often `sage`, sometimes an address) | poster and pusher IP addresses (`[ip]`; the bracketed place name stays) |

The conversation's id **is** today's thread item id (`<source>.<watch>.<sha256(watch\nsite:key)[:32]>`,
with the key `army/1795831950` or `Gossiping/M.1796….A.208`), so the cutover keeps every id.

## On the wire (`taipan.external-item/2`)

### The conversation item (one per thread, versioned as it grows)

`thread.post_kind = "thread_start"`, `item_kind = "forum_thread"`. `text` is the whole
conversation as a reader sees it, every post in order, numbered:

```
>>1 名無し三等兵 ID:KZ7wCmed 2026-11-28T11:12:30+09:00
前スレ：イラン情勢(ip無し) ★46 …

>>2 名無し三等兵 ID:Qd3xP0aa 2026-11-28T11:15:02+09:00
>>1 乙
```

and the `conversation` block carries the structure:

```json
"conversation": {
  "conversation_id": "forum_web.fivech.6c08…",
  "platform": "5ch", "board": "army", "thread_key": "army/1795831950",
  "canonical_url": "https://mevius.5ch.io/test/read.cgi/army/1795831950/",
  "title": "イラン情勢(ip無し) ★47",
  "post_count": 997, "complete": true, "closed": false,
  "posts": [
    {"n": 1, "post_id": "army/1795831950#1",
     "author": {"name": "名無し三等兵", "anonymous": true, "daily_id": "KZ7wCmed"},
     "posted_at": "2026-11-28T11:12:30+09:00", "text": "前スレ：…",
     "replies_to": [], "links": ["https://www.aljazeera.com/"]},
    {"n": 2, "post_id": "army/1795831950#2",
     "author": {"name": "名無し三等兵", "anonymous": true, "daily_id": "Qd3xP0aa"},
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
* `closed` is true when the thread can grow no more (5ch: 1000 posts, or past the board's
  limit; the revisit schedule stops early).
* `replies_to` holds post numbers in this conversation. The edges are only ever in that
  direction (a post names what it answers); "who answered me" is their inverse and is not
  stored twice.
* `growth.new_from` is the first post number new in this version, so a reader can mark
  what changed without diffing.

### The post items (one per post, emitted once)

Emitted when a post is first seen; a new version only when **that post** changes (5ch
deletes a post to `あぼーん`; a PTT article is edited). `thread.post_kind` is `reply` (5ch,
a PTT `Re:` article), `comment` (a PTT push) or `thread_start` (post 1 / post 0 also exists
as a post item, so CI sees the opener as a speaker act).

```json
{"item_id": "forum_web.fivech.6c08….p12", "text": ">>10 それはない",
 "author": {"name": "名無し三等兵", "id": "KZ7wCmed@2026-11-28", "scope": "5ch.io"},
 "thread": {"post_id": "army/1795831950#12", "root_id": "army/1795831950#1",
            "parent_id": "army/1795831950#10", "post_kind": "reply"},
 "context": {"conversation_id": "forum_web.fivech.6c08…", "conversation_version": 2,
             "n": 12, "replies_to": [10],
             "answered": [{"n": 10, "author": "名無し三等兵 ID:Qd3xP0aa",
                           "text": ">>3 ホルムズ海峡の封鎖は…"}],
             "opening": {"n": 1, "title": "イラン情勢(ip無し) ★47", "text": "前スレ：…"}}}
```

* `item_id` = `<conversation id>.p<n>` (5ch) or `<conversation id>.c<digest16>` (PTT push;
  `.p0` for the article).
* `context.answered` carries the text of every post this one replies to (bounded: 8 posts,
  2,000 characters each), and `context.opening` the thread's title and first post (bounded).
  A reader of one post therefore always has what it answers and what the thread is about,
  and `conversation_id` + `conversation_version` name the snapshot holding the rest.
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
  it answers; narratives and Daybook read the conversation; CI reads posts and the
  `replies_to` graph.

## Downstream, in one paragraph for the platform

Relevance and stance families read a post item's `text` together with `context.answered`
and `context.opening` (the thread's subject); narrative discovery reads conversation items
(one document per thread, latest version); CI builds its interaction graph from post items'
`author` and `thread.parent_id`, and its exposure from the conversation's order and times.
Translation runs over both. A count of "posts about X" counts post items, never conversation
versions.

## Bounds and costs

* 5ch: a full thread is about 1-2 MB of HTML; first sight reads it whole, every revisit
  reads only the new posts (`/<last+1>-n`, typically a few KB). A snapshot of 1000 posts is
  about 300 KB of JSON, about 60 KB gzip.
* PTT: one page per read; a hot article can carry several thousand pushes, bounded by
  `max_posts`.
* Revisits follow the site's `revisit_after_seconds` (5ch today: 30 min, 1 h, 3 h, 6 h, 24 h);
  a closed thread stops being revisited.

## The recipe (`ghimera.watch/1` superset)

```toml
[sites.conversation]
dialect = "5ch"            # or "ptt"
post_items = "new"         # "new" (default): one item per post, once; "none": conversations only
max_posts = 1000
incremental = true         # 5ch: revisits read /<last+1>-n
```

A site without `[sites.conversation]` is read exactly as before. The table is left out of
the spec's canonical form when absent, so every approved spec keeps its digest.
