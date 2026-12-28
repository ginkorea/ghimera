"""Independent source bytes. Run from the checkout to verify the committed inventory."""

import hashlib
import io
import json
import struct
import wave
import zipfile
import zlib
from pathlib import Path

ROOT = Path(__file__).parent / "fixtures/artifacts"
URL = "https://example.org/port"
OLD = "Historic harbour"
CAPTURE = "2020-01-02T03:04:05Z"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def packed(data):
    # The pinned imports and WARC offsets must be identical with zlib and zlib-ng.
    # Identify their stored gzip members by the uncompressed input.
    member = ROOT / "gzip" / f"{sha(data)}.gz"
    if member.is_file():
        source = member.read_bytes()
        assert zlib.decompress(source, 31) == data
        return source
    encoder = zlib.compressobj(6, zlib.DEFLATED, 31)
    return encoder.compress(data) + encoder.flush()


def bulk_import(total):
    data = b"".join(
        json.dumps({"id": str(i), "value": f"Port {i}"}).encode() + b"\n" for i in range(total)
    )
    source = packed(data)
    digest = sha(source)
    inventory = ROOT.parent / "resilience.json"
    for expected in json.loads(inventory.read_bytes())["imports"]:
        if expected["rows"] == total:
            assert digest == expected["sha256"], digest
    return data, source, digest


def warc(index=1, text=OLD, *, revisit=0, url=URL):
    payload = text.encode()
    block = b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\n" + (b"" if revisit else payload)
    ref = (
        f"WARC-Refers-To: <urn:uuid:00000000-0000-4000-8000-{revisit:012d}>\r\n" if revisit else ""
    )
    lines = (
        "WARC/1.1\r\n"
        f"WARC-Type: {'revisit' if revisit else 'response'}\r\n"
        f"WARC-Record-ID: <urn:uuid:00000000-0000-4000-8000-{index:012d}>\r\n"
        f"WARC-Date: 2020-01-02T03:04:{4 + index:02d}Z\r\n"
        f"WARC-Target-URI: {url}\r\n{ref}"
        f"WARC-Payload-Digest: sha256:{sha(payload)}\r\n"
        f"WARC-Block-Digest: sha256:{sha(block)}\r\n"
        "Content-Type: application/http; msgtype=response\r\n"
        f"Content-Length: {len(block)}\r\n\r\n"
    )
    return lines.encode() + block + b"\r\n\r\n"


def office(book=True, label="Harbour"):
    ns = "http://schemas.openxmlformats.org/"
    rel = ns + "officeDocument/2006/relationships"
    kind = "spreadsheetml" if book else "presentationml"
    main = ns + kind + "/2006/main"
    prefix = "xl" if book else "ppt"
    file = prefix + ("/workbook.xml" if book else "/presentation.xml")
    files = {}
    types = ""

    def relationships(part, targets):
        links = "".join(
            f'<Relationship Id="rId{i}" Type="{rel}/{role}" Target="{target}"/>'
            for i, (role, target) in enumerate(targets, 1)
        )
        files[part] = (
            f'<Relationships xmlns="{ns}package/2006/relationships">{links}</Relationships>'
        )

    def add(path, xml, typ):
        nonlocal types
        types += (
            f'<Override PartName="/{path}" ContentType="application'
            f'/vnd.openxmlformats-officedocument.{kind}.{typ}+xml"/>'
        )
        files[path] = xml

    relationships("_rels/.rels", [("officeDocument", file)])
    if book:
        add(
            file,
            (
                f'<workbook xmlns="{main}" xmlns:r="{rel}"><sheets><sheet name="Ports"'
                f' sheetId="1" r:id="rId1"/><sheet name="Private" sheetId="2" state="hidden"'
                f' r:id="rId2"/></sheets></workbook>'
            ),
            "sheet.main",
        )
        relationships(
            "xl/_rels/workbook.xml.rels",
            [
                ("worksheet", "worksheets/sheet3.xml"),
                ("worksheet", "worksheets/sheet9.xml"),
                ("sharedStrings", "sharedStrings.xml"),
            ],
        )
        add(
            "xl/sharedStrings.xml",
            f'<sst xmlns="{main}"><si><t>항구</t></si></sst>',
            "sharedStrings",
        )
        add(
            "xl/worksheets/sheet3.xml",
            (
                f'<worksheet xmlns="{main}"><sheetData><row r="1"><c r="A1" t="s"><v>0</v><'
                f'/c></row><row r="2"><c r="A2"><v>3</v></c><c r="B2"><f>A2*2</f><v>6</v></c>'
                f'<c r="D2"/></row></sheetData><mergeCells count="1"><mergeCell ref="A1:B1"/>'
                f"</mergeCells></worksheet>"
            ),
            "worksheet",
        )
        add(
            "xl/worksheets/sheet9.xml",
            (
                f'<worksheet xmlns="{main}"><sheetData><row r="1"><c r="A1" t="inlineStr">'
                f"<is><t>Restricted</t></is></c></row></sheetData></worksheet>"
            ),
            "worksheet",
        )
    else:
        add(
            file,
            (
                f'<p:presentation xmlns:p="{main}" xmlns:r="{rel}"><p:sldIdLst><p:sldId'
                f' id="256" r:id="rId1"/></p:sldIdLst></p:presentation>'
            ),
            "presentation.main",
        )
        relationships("ppt/_rels/presentation.xml.rels", [("slide", "slides/slide7.xml")])
        add(
            "ppt/slides/slide7.xml",
            (
                f'<p:sld xmlns:p="{main}" xmlns:a="{ns}drawingml/2006/main"><p:cSld>'
                f'<p:spTree><p:nvGrpSpPr><p:cNvPr id="1" name=""/><p:cNvGrpSpPr/><p:nvPr/><'
                f'/p:nvGrpSpPr><p:grpSpPr/><p:sp><p:nvSpPr><p:cNvPr id="8" name="Title"/>'
                f"<p:cNvSpPr/><p:nvPr/></p:nvSpPr><p:spPr/><p:txBody><a:bodyPr/><a:p><a:r>"
                f"<a:t>{label}</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld></p:sld>"
            ),
            "slide",
        )
    files["[Content_Types].xml"] = (
        f'<Types xmlns="{ns}package/2006/content-types"><Default Extension="rels"'
        f' ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
        f'<Default Extension="xml" ContentType="application/xml"/>{types}</Types>'
    )
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as archive:
        for path, xml in files.items():
            archive.writestr(zipfile.ZipInfo(path), xml)
    return out.getvalue()


def samples():
    a = packed(warc())
    b = packed(warc(2, revisit=1))
    cdx = (
        f" CDX N b a m s k S V g\norg,example)/port 20200102030405 {URL} text/plain 200 "
        f"{sha(OLD.encode())} {len(a)} 0 history.warc.gz\n"
    )
    cdxj = (
        "org,example)/port 20200102030405 "
        + json.dumps(dict(url=URL, offset="0", length=str(len(a)), filename="history.warc.gz"))
        + "\n"
    )
    audio = io.BytesIO()
    with wave.open(audio, "wb") as track:
        track.setparams((1, 2, 8000, 0, "NONE", "not compressed"))
        track.writeframes(struct.pack("<h", 0) * 800)
    files = {
        name: (ROOT / name).read_bytes()
        for name in ("init.mp4", "part0.m4s", "part1.m4s", "movie.m3u8")
    }
    files.update(
        {
            "history.warc.gz": a + b,
            "index.cdx": cdx.encode(),
            "alternate.cdxj": cdxj.encode(),
            "old.warc": warc() + warc(2, revisit=1),
            "sheet.xlsx": office(),
            "talk.pptx": office(False),
            "updated.pptx": office(False, "New harbour"),
            "table.html": (
                "<table><tr><th rowspan='2'>港</th><td>East</td></tr><tr><td>West</td></tr></table>"
            ).encode(),
            "ports.csv": b'id,name\r\n1,"East, port"\r\n2,"West\nbay"\r\n',
            "ports.jsonl.gz": packed(b'{"id":3,"name":"South"}\n{"id":3,"name":"South"}\n'),
            "audio.wav": audio.getvalue(),
            "video.mp4": files["init.mp4"] + files["part0.m4s"] + files["part1.m4s"],
            "ko.vtt": "WEBVTT\n\n00:00:00.000 --> 00:00:01.000\n항구\n".encode(),
            "en.srt": b"1\n00:00:00,500 --> 00:00:01,000\nPort\n",
            "corrected.srt": b"1\n00:00:00,500 --> 00:00:01,000\nHarbour\n",
            "transcript.txt": b"Published account",
        }
    )
    files["release.json"] = json.dumps(
        dict(
            release="R1",
            parts=[
                dict(path=p, sha256=sha(files[p]), format=p.split(".")[1])
                for p in ("ports.csv", "ports.jsonl.gz")
            ],
        )
    ).encode()
    return files


if __name__ == "__main__":
    frozen = json.loads((ROOT / "inventory.json").read_text())
    assert frozen["sha256"] == {k: sha(v) for k, v in samples().items()}
    imports = json.loads((ROOT.parent / "resilience.json").read_bytes())["imports"]
    for entry in imports:
        rows = b"".join(
            json.dumps({"id": str(i), "value": f"Port {i}"}).encode() + b"\n"
            for i in range(entry["rows"])
        )
        assert sha(packed(rows)) == entry["sha256"]
