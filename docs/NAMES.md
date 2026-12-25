# Your own names for things

The collector has its own names for what it writes and keeps: `ghimera.external-item/2` for an item, `external/` for the
folder that items go to. If the system that reads them already has other names, give those in one file. Every command takes
it:

```bash
ghimera-native serve --names names.toml --specs DIR ...
```

```toml
schema = "ghimera.names/1"
formats = "acme"                       # acme.external-item/2, acme.media-binding/1 and so on
prefix = "feeds/incoming/"             # where items go when --prefix is not given
official_sources = ["press_office"]    # more names a watch may use as record_source
person_rulings = ["ruling-7"]          # --person-ruling has to name one of these

[words]
withheld_person = "held_back"          # the outcome of a picture withheld because it shows a private person
person_held = "social_held"            # the refusal when a source needs --person-ruling and has none
```

| Setting | Without it | What it changes |
|---|---|---|
| `formats` | `ghimera` | the word before the dot in `external-item`, `media-binding`, `external-collector-state`, `terms-decisions`, `web-frontier`, `youtube-quota`, `youtube-comments` and `first-alert-event`, both when they are written and when they are read |
| `prefix` | `external/` | the folder in front of `<record_source>/YYYY/MM/DD/`; one or more folders, each ending in `/` |
| `official_sources` | none | record sources of official publishers, which share one count a day per source |
| `person_rulings` | any words do | a source full of posts by private persons (`bluesky`, `reddit`, `youtube`) is not written to a live store until `--person-ruling` says what was decided; with this list it has to name one of these |
| `[words]` | the collector's own | the two words above |

Formats that only the collector reads keep their `ghimera.` names: recipes, decisions, receipts and settings.

**Keep the names the same for the life of a state file.** Saved items, versions and the digests made from them carry the names
they were written with. A state file that was written under one name is read under that name only.

A file with a mistake is refused before anything starts, and the message says which line is wrong.
