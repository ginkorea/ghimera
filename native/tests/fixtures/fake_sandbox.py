#!/usr/bin/python3
"""Stands where bubblewrap and Chromium stand: the pipe on 3 and 4, the sandbox's own report on 5.

It "runs" a page by asking for each src="..." in it and writing the answers into the page. Words in the
page choose what goes wrong: ENDLESS, NOISY, MOVES. In a work folder named shared it owns up to this machine's network.
"""
import base64
import json
import os
import re
import sys
from urllib.parse import urljoin

out, buffer, page, address = 4, b"", "", ""
shared = any("/shared" in argument for argument in sys.argv)
os.write(5, json.dumps({"child-pid": os.getpid(), "net-namespace": os.stat("/proc/self/ns/net").st_ino if shared else 7}).encode())
os.close(5)
with open("/dev/null") as null:
    os.dup2(null.fileno(), 0)


def send(message):
    data = json.dumps(message).encode() + b"\0"
    while data:
        data = data[os.write(out, data):]


def receive():
    global buffer
    while b"\0" not in buffer:
        part = os.read(3, 65536)
        if not part:
            sys.exit(0)
        buffer += part
    message, _, rest = buffer.partition(b"\0")
    buffer = rest
    return json.loads(message)


def event(method, **params):
    send({"method": method, "params": params, "sessionId": "S"})


def ask(number, url, kind, method="GET", before=None):
    """Stops a request as Chromium does; returns (status, headers, body) or None when it was failed."""
    event("Network.requestWillBeSent", requestId=f"N{number}", type=kind)
    more = {"redirectedRequestId": before} if before else {}
    event("Fetch.requestPaused", requestId=f"R{number}", networkId=f"N{number}", resourceType="XHR" if kind == "Fetch" else kind,
          request={"url": url, "method": method}, **more)
    while True:
        said = receive()
        send({"id": said["id"], "result": {}, "sessionId": "S"})
        if said["method"] == "Fetch.failRequest":
            return None
        if said["method"] == "Fetch.fulfillRequest":
            given = said["params"]
            return given["responseCode"], {h["name"]: h["value"] for h in given["responseHeaders"]}, base64.b64decode(given["body"]).decode()


def run(url):
    global page, address
    address = url
    _, _, page = ask(0, url, "Document")
    if "NOISY" in page:
        os.write(2, b"x" * 4000)
    number = 0
    for kind, target in re.findall(r'(script|fetch|post|image) src="([^"]+)"', page):
        number += 1
        answer = ask(number, target, kind.capitalize() if kind != "post" else "Fetch", "POST" if kind == "post" else "GET")
        while answer and answer[0] in (301, 302):
            before, target = f"R{number}", urljoin(target, answer[1]["location"])
            number += 1
            answer = ask(number, target, kind.capitalize(), before=before)
        page += "[%s]" % (answer[2] if answer else "refused")
    if "MOVES" in page:
        address = url + "?moved"


while True:
    command = receive()
    name, params, result = command["method"], command.get("params", {}), {}
    if name == "Target.getTargets":
        result = {"targetInfos": [{"targetId": "T", "type": "page", "url": "about:blank"}]}
    elif name == "Target.attachToTarget":
        result = {"sessionId": "S"}
    elif name == "Page.getFrameTree":
        result = {"frameTree": {"frame": {"id": "T", "url": address}}}
    elif name == "Page.createIsolatedWorld":
        result = {"executionContextId": 1}
    elif name == "Runtime.callFunctionOn":
        if "outerHTML" in params["functionDeclaration"]:
            text = page.encode()
            most = params["arguments"][0]["value"]
            value = {"url": address, "content_type": "text/html", "text": base64.b64encode(text[:most]).decode(), "complete": len(text) <= most}
        else:
            value = "ENDLESS" not in page
        result = {"result": {"value": value}}
    elif name == "Page.navigate":
        run(params["url"])
        event("Page.domContentEventFired")
    send({"id": command["id"], "result": result, "sessionId": "S"})
