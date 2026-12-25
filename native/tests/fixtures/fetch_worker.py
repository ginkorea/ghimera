"""A worker for tests: renders a page to the text its own body names. Nothing is fetched or run."""
import base64
import hashlib
import json
import sys

LOGIN = "<html><form><input type='password'></form><p>Sign in to continue</p></html>"
DIGEST = "0" * 64
for line in sys.stdin:
    ask = json.loads(line)
    out = {"schema": "ghimera.worker/1", "id": ask["id"], "ok": True}
    if ask["op"] == "hello":
        out["ops"] = ["hello", "render"]
    else:
        body = base64.b64decode(ask["body_b64"])
        html = LOGIN if b"becomes a login" in body else body.decode()
        out.update(html=html, source_sha256=hashlib.sha256(body).hexdigest(),
                   html_sha256=hashlib.sha256(html.encode()).hexdigest(), resources=0, resources_refused=0,
                   config_digest=DIGEST, browser_sha256=DIGEST, driver_revision="test/1")
    print(json.dumps(out), flush=True)
