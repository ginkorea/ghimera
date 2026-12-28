"""Parser-only reading for watches: links from list pages and feeds, fields from items.

lxml (libxml2) does the parsing; nothing here fetches, executes script or
calls a model. A site's selectors are tried first; when they yield nothing,
the generic reading takes page metadata and the ``article``/``main``/``body``
text, and the item says which it was. PDFs are read with pypdfium2 when it is
installed; otherwise the item keeps the title and date the list page gave it
(``link_only``). Text keeps its original language and script.
"""

import io
import re
import zipfile
from collections.abc import Callable, Iterator, Sequence
from dataclasses import dataclass
from functools import lru_cache
from itertools import chain
from typing import Any, Literal
from urllib.parse import urldefrag, urljoin

from ghimera._compatibility import contracts
from ghimera.watch_dates import ParsedDate, date_in_url, parse_date

Element = Any  # lxml.html.HtmlElement; lxml ships no annotations the strict build reads
Selector = Callable[[Element], list[Any]]

_DROPPED = (
    "script",
    "style",
    "noscript",
    "template",
    "iframe",
    "svg",
    "form",
    "button",
    "nav",
    "footer",
)
_BLOCKS = frozenset(
    {
        "address",
        "article",
        "aside",
        "blockquote",
        "br",
        "caption",
        "dd",
        "div",
        "dl",
        "dt",
        "figcaption",
        "figure",
        "h1",
        "h2",
        "h3",
        "h4",
        "h5",
        "h6",
        "header",
        "hr",
        "li",
        "main",
        "ol",
        "p",
        "pre",
        "section",
        "table",
        "td",
        "th",
        "tr",
        "ul",
    }
)
_GENERIC_BODY = ("[itemprop=articleBody]", "article", "main", "#content", "#main", "body")
_META_TITLE = ("meta[property='og:title']", f"meta[name='{contracts['card_title']}']")
_META_DATE = (
    "meta[property='article:published_time']",
    "meta[name='pubdate']",
    "meta[name='publishdate']",
    "meta[name='PubDate']",
    "meta[itemprop=datePublished]",
    "meta[name='date']",
    "time[datetime]",
    "meta[property='og:updated_time']",
)
_META_AUTHOR = ("meta[name='author']", "meta[property='article:author']")
_CHARSET = re.compile(rb"""<meta[^>]+charset\s*=\s*["']?([A-Za-z0-9_.:-]+)""", re.I)
_XML_DECLARATION = re.compile(r"^\s*<\?xml[^>]*\?>")
_MAX_LINKS = 200

# Characters whose Traditional and Simplified forms differ, in frequent words.
_TRADITIONAL = set(
    "們國這會說對時發來經與灣為個後開關學長現機點東業實從動軍戰黨衛艦報記員問題區華處進義總書層裡網場電體係將並應無兩見計當議產頭邊條隊導權選舉號"
)
_SIMPLIFIED = set(
    "们国这会说对时发来经与湾为个后开关学长现机点东业实从动军战党卫舰报记员问题区华处进义总书层里网场电体系将并应无两见计当议产头边条队导权选举号"
)
_SIMPLIFIED -= _TRADITIONAL


@lru_cache(maxsize=512)
def compile_selector(text: str) -> Selector:
    from lxml import etree

    if text.startswith("xpath:"):
        try:
            compiled = etree.XPath(text[6:])
        except etree.XPathSyntaxError as error:
            raise ValueError(f"xpath does not compile: {error}") from None
        return lambda element: list(compiled(element))
    try:
        from lxml.cssselect import CSSSelector
    except ImportError:  # pragma: no cover - the html extra installs cssselect
        raise ValueError("CSS selectors need the html extra (cssselect)") from None
    try:
        css = CSSSelector(text)
    except Exception as error:  # cssselect raises SelectorSyntaxError and ExpressionError
        raise ValueError(f"css does not compile: {error}") from None
    return lambda element: list(css(element))


def decode(body: bytes, content_type_header: str) -> str:
    charset = ""
    for part in content_type_header.split(";")[1:]:
        if part.strip().lower().startswith("charset="):
            charset = part.split("=", 1)[1].strip().strip("\"'")
    if not charset:
        found = _CHARSET.search(body[:4096])
        if found:
            charset = found.group(1).decode("ascii", "replace")
    name = charset.lower() or "utf-8"
    if name in ("gb2312", "gbk", "gb_2312-80", "x-gbk"):
        name = "gb18030"
    if name in ("big5", "big-5"):
        name = "big5hkscs"
    try:
        return body.decode(name, errors="replace")
    except LookupError:
        return body.decode("utf-8", errors="replace")


def html_document(text: str) -> Element:
    from lxml import html

    cleaned = _XML_DECLARATION.sub("", text, count=1)
    if not cleaned.strip():
        cleaned = "<html></html>"
    return html.document_fromstring(cleaned)


def _text_of(element: Element) -> str:
    """Block-aware text: a newline at block boundaries, whitespace collapsed per line."""
    pieces: list[str] = []

    def walk(node: Element) -> None:
        tag = node.tag if isinstance(node.tag, str) else ""
        if tag in _DROPPED:
            if node.tail:
                pieces.append(node.tail)
            return
        block = tag.lower() in _BLOCKS
        if block:
            pieces.append("\n")
        if node.text and isinstance(node.tag, str):
            pieces.append(node.text)
        for child in node:
            walk(child)
        if block:
            pieces.append("\n")
        if node.tail and node is not element:
            pieces.append(node.tail)

    walk(element)
    lines = (" ".join(line.split()) for line in "".join(pieces).splitlines())
    return "\n".join(line for line in lines if line)


def _read(doc: Element, selectors: Sequence[str], attributes: Sequence[str] = ()) -> str:
    for selector in selectors:
        found = compile_selector(selector)(doc)
        values: list[str] = []
        for node in found:
            if isinstance(node, str):
                values.append(" ".join(node.split()))
                continue
            attribute = next((node.get(name) for name in attributes if node.get(name)), None)
            values.append(" ".join(attribute.split()) if attribute else _text_of(node))
        text = "\n".join(value for value in values if value).strip()
        if text:
            return text
    return ""


def anchors(doc: Element, base_url: str) -> list[tuple[str, str]]:
    """Every anchor's absolute URL (fragment dropped) and text, in page order, once each."""
    seen: set[str] = set()
    found: list[tuple[str, str]] = []
    base = base_url
    for declared in doc.iter("base"):
        if declared.get("href"):
            base = urljoin(base_url, declared.get("href").strip())
            break
    for node in doc.iter("a"):
        href = (node.get("href") or "").strip()
        if not href or href.startswith(("javascript:", "mailto:", "tel:", "#")):
            continue
        url = urldefrag(urljoin(base, href)).url
        if url in seen:
            continue
        seen.add(url)
        found.append((url, " ".join(node.text_content().split())))
    return found


def feed_entries(body: bytes) -> list[tuple[str, str, str]]:
    """(url, title, date text) from RSS 2.0, Atom, a sitemap URL set or a sitemap index."""
    from lxml import etree

    head = body[:4096].lower()
    if b"<!doctype" in head or b"<!entity" in head:
        raise ValueError("feed declares a DTD or entity; refused")
    parser = etree.XMLParser(
        resolve_entities=False, no_network=True, load_dtd=False, huge_tree=False, recover=False
    )
    root = etree.fromstring(body, parser=parser)

    def local(node: Element) -> str:
        tag = node.tag if isinstance(node.tag, str) else ""
        return tag.rsplit("}", 1)[-1].lower()

    def child_text(node: Element, *names: str) -> str:
        for child in node:
            if local(child) in names and (child.text or "").strip():
                return str(child.text).strip()
        return ""

    entries: list[tuple[str, str, str]] = []
    for node in root.iter():
        name = local(node)
        if name == "item":
            link = child_text(node, "link") or child_text(node, "guid")
            if link:
                entries.append(
                    (
                        link,
                        child_text(node, "title"),
                        child_text(node, "pubdate", "date", "published", "updated"),
                    )
                )
        elif name == "entry":
            href = ""
            for child in node:
                if local(child) == "link" and child.get("rel", "alternate") == "alternate":
                    href = child.get("href", "")
                    break
            if href:
                entries.append(
                    (href, child_text(node, "title"), child_text(node, "published", "updated"))
                )
        elif name in ("url", "sitemap"):
            loc = child_text(node, "loc")
            if loc:
                entries.append((loc, "", child_text(node, "lastmod")))
    return entries


def pointer_urls(text: str, pattern: str) -> list[str]:
    compiled = re.compile(pattern)
    return [token for token in re.findall(r"https?://\S+", text) if compiled.search(token)]


def index_rows(
    body: bytes,
    delimiter: str,
    column: int,
    *,
    max_bytes: int = 512 << 20,
) -> Iterator[str]:
    """Column ``column`` of each delimited row; a zip is read member by member."""
    if body[:4] in {b"PK\x03\x04", b"PK\x05\x06"}:
        try:
            with zipfile.ZipFile(io.BytesIO(body)) as archive:
                members = archive.infolist()
                if sum(member.file_size for member in members) > max_bytes:
                    raise ValueError("expanded index exceeds the byte limit")
                for member in members:
                    with archive.open(member) as handle:
                        for raw in io.TextIOWrapper(handle, encoding="utf-8", errors="replace"):
                            cells = raw.rstrip("\r\n").split(delimiter)
                            if len(cells) > column and cells[column].startswith("http"):
                                yield cells[column]
        except (zipfile.BadZipFile, OSError, RuntimeError, EOFError) as error:
            raise ValueError("invalid ZIP index") from error
        return
    for raw in body.decode("utf-8", errors="replace").splitlines():
        cells = raw.split(delimiter)
        if len(cells) > column and cells[column].startswith("http"):
            yield cells[column]


@lru_cache(maxsize=1)
def _detector() -> Any:
    try:
        from lingua import Language, LanguageDetectorBuilder
    except ImportError:
        return None
    wanted = (
        "CHINESE",
        "JAPANESE",
        "ENGLISH",
        "KOREAN",
        "RUSSIAN",
        "VIETNAMESE",
        "INDONESIAN",
        "MALAY",
        "TAGALOG",
        "THAI",
        "FRENCH",
        "GERMAN",
        "SPANISH",
    )
    languages = [getattr(Language, name) for name in wanted if hasattr(Language, name)]
    return LanguageDetectorBuilder.from_languages(*languages).build()


_ISO = {
    "CHINESE": "zh",
    "JAPANESE": "ja",
    "ENGLISH": "en",
    "KOREAN": "ko",
    "RUSSIAN": "ru",
    "VIETNAMESE": "vi",
    "INDONESIAN": "id",
    "MALAY": "ms",
    "TAGALOG": "tl",
    "THAI": "th",
    "FRENCH": "fr",
    "GERMAN": "de",
    "SPANISH": "es",
}


def chinese_script(text: str) -> str:
    traditional = sum(1 for ch in text if ch in _TRADITIONAL)
    simplified = sum(1 for ch in text if ch in _SIMPLIFIED)
    if traditional == simplified:
        return "zh"
    return "zh-Hant" if traditional > simplified else "zh-Hans"


def detect_language(text: str) -> tuple[str, Literal["detected", "undetermined"]]:
    sample = text[:3000]
    if len(sample.strip()) < 20:
        return "und", "undetermined"
    detector = _detector()
    if detector is None:
        return "und", "undetermined"
    found = detector.detect_language_of(sample)
    if found is None:
        return "und", "undetermined"
    code = _ISO.get(found.name, found.name.lower())
    if code == "zh":
        code = chinese_script(sample)
    return code, "detected"


@dataclass(frozen=True)
class ExtractedItem:
    title: str
    published: ParsedDate | None
    author: str
    body: str
    language: str
    language_source: Literal["declared", "detected", "undetermined"]
    links: tuple[str, ...]
    method: Literal["selectors", "generic", "pdf", "link_only", "records"]


def _pdf_uri_links(document: Any, page: Any, links: list[str], budget: int) -> int:
    from ctypes import byref, c_int, create_string_buffer

    from pypdfium2 import raw

    position, annotation = c_int(), raw.FPDF_LINK()
    for used in range(budget):
        if len(links) >= 200 or not raw.FPDFLink_Enumerate(
            page.raw, byref(position), byref(annotation)
        ):
            return used
        action = raw.FPDFLink_GetAction(annotation)
        if not action or raw.FPDFAction_GetType(action) != raw.PDFACTION_URI:
            continue
        size = raw.FPDFAction_GetURIPath(document.raw, action, None, 0)
        if not 1 < size <= 8193:
            continue
        uri = create_string_buffer(size)
        if raw.FPDFAction_GetURIPath(document.raw, action, uri, size) != size:
            continue
        try:
            value = uri.value.decode("utf-8")
        except UnicodeDecodeError:
            continue
        if value.startswith(("http://", "https://")) and value not in links:
            links.append(value)
    return budget


def _pdf_text(body: bytes, *, links: list[str] | None = None) -> str | None:
    try:
        import pypdfium2
    except ImportError:
        return None
    try:
        document = pypdfium2.PdfDocument(body)
    except Exception:  # pypdfium2.PdfiumError and malformed input
        return None
    try:
        pages = []
        annotation_budget = 2_000
        for index in range(len(document)):
            page = document[index]
            textpage = page.get_textpage()
            pages.append(textpage.get_text_range())
            textpage.close()
            if links is not None and annotation_budget:
                annotation_budget -= _pdf_uri_links(document, page, links, annotation_budget)
            page.close()
        lines = (" ".join(line.split()) for line in "\n".join(pages).splitlines())
        return "\n".join(line for line in lines if line)
    finally:
        document.close()


def language_of(
    declared: str, text: str
) -> tuple[str, Literal["declared", "detected", "undetermined"]]:
    if declared:
        return declared, "declared"
    return detect_language(text)


def extract_item(
    body: bytes,
    content_type_header: str,
    url: str,
    *,
    link_text: str,
    date_hint: str,
    extraction: Any,
) -> ExtractedItem:
    """Fields of one item page. ``extraction`` is a :class:`~ghimera.watch_types.Extraction`."""
    zone = str(extraction.timezone)
    content_type = content_type_header.split(";")[0].strip().lower()
    if content_type == "application/pdf" or body[:5] == b"%PDF-":
        text = _pdf_text(body)
        published = (
            parse_date(link_text, zone)
            or parse_date(date_hint, zone)
            or date_in_url(url, zone)
            or (parse_date(text[:2000], zone) if text else None)
        )
        language, source = language_of(str(extraction.language), text or link_text)
        return ExtractedItem(
            link_text,
            published,
            "",
            text or "",
            language,
            source,
            (),
            "pdf" if text else "link_only",
        )
    doc = html_document(decode(body, content_type_header))
    used_selectors = False
    title = _read(doc, extraction.title)
    used_selectors |= bool(title)
    if not title:
        title = (
            _read(doc, _META_TITLE, ("content",)) or _read(doc, ("title",)) or _read(doc, ("h1",))
        )
    for pattern in extraction.title_strip:
        title = re.sub(pattern, "", title).strip()
    if not title:
        title = link_text
    published_text = _read(doc, extraction.published, ("datetime", "content"))
    published = parse_date(published_text, zone) if published_text else None
    used_selectors |= published is not None
    # Title, date and author are read first; ``drop`` removes chrome from the body only.
    if published is None:
        meta = _read(doc, _META_DATE, ("content", "datetime"))
        published = parse_date(meta, zone) if meta else None
    author = _read(doc, extraction.author)
    for selector in extraction.drop:
        for node in compile_selector(selector)(doc):
            if not isinstance(node, str) and node.getparent() is not None:
                node.drop_tree()
    body_text = _read(doc, extraction.body)
    used_selectors |= bool(body_text)
    if not body_text:
        body_text = _read(doc, _GENERIC_BODY)
    if published is None and extraction.published_pattern:
        found = re.search(
            extraction.published_pattern, _text_of(doc.body if doc.body is not None else doc)
        )
        if found:
            published = parse_date(found.group(0), zone)
    if published is None:
        published = (
            parse_date(date_hint, zone) or parse_date(link_text, zone) or date_in_url(url, zone)
        )
    if not author and extraction.author_pattern:
        page_text = _text_of(doc.body if doc.body is not None else doc)
        found = re.search(extraction.author_pattern, body_text) or re.search(
            extraction.author_pattern, page_text
        )
        if found:
            author = (found.groupdict().get("author") or found.group(0)).strip()
    for pattern in extraction.body_redact:
        body_text = re.sub(pattern, extraction.redact_with, body_text)
    if not author:
        author = _read(doc, _META_AUTHOR, ("content",))
    links: list[str] = []
    page_base = next(
        (urljoin(url, node.get("href").strip()) for node in doc.iter("base") if node.get("href")),
        url,
    )
    scopes = [doc]
    for selector in extraction.body:
        hits = [node for node in compile_selector(selector)(doc) if not isinstance(node, str)]
        if hits:
            scopes = hits
            break
    for node in chain.from_iterable(scope.iter("a", "img") for scope in scopes):
        target = node.get("href") or node.get("src") or ""
        if target and not target.startswith(("javascript:", "mailto:", "#", "data:")):
            absolute = urljoin(page_base, target)
            if absolute not in links:
                links.append(absolute)
        if len(links) >= _MAX_LINKS:
            break
    language, source = language_of(str(extraction.language), body_text or title)
    return ExtractedItem(
        title,
        published,
        author,
        body_text,
        language,
        source,
        tuple(links),
        "selectors" if used_selectors else "generic",
    )
