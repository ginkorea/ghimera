"""A worker for tests: canned search answers and a canned attended browser. Nothing is fetched."""
import hashlib
import json
import sys

PAGES = {
    "https://site.test/members/1": "<html><h1>Seen in a browser</h1>"
    "<article><p>Text the person's browser shows.</p></article></html>",
}
for line in sys.stdin:
    ask = json.loads(line)
    out = {"schema": "ghimera.worker/1", "id": ask["id"], "ok": True}
    if ask["op"] == "hello":
        out["ops"] = ["hello", "ground_search", "attended_page"]
    elif ask["op"] == "ground_search":
        out["provider"] = "test/1"
        out["leads"] = [{"url": "https://site.test/news/7", "title": "Seven"},
                        {"url": "https://elsewhere.test/news/8", "title": "Eight"},
                        {"url": "https://site.test/about", "title": "About"}]
    elif ask["url"] in PAGES:
        html = PAGES[ask["url"]]
        out.update(html=html, final_url=ask["url"],
                   evidence={
                        "acquisition": "browser_dom",
                        "dom_sha256": hashlib.sha256(html.encode()).hexdigest(),
                    })
    else:
        out["barrier"] = "login_wall"
    print(json.dumps(out), flush=True)
