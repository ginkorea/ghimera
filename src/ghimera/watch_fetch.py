"""The watch's one HTTP GET: a real browser's TLS and headers, public addresses only, bounded.

Requests go out with curl_cffi's browser impersonation (the same
``impersonation_profile`` the collector recipe uses), so the TLS handshake,
HTTP/2 settings and default headers are a real browser's. Redirects are
followed by hand, one hop at a time, and every hop's host must resolve only
to public addresses. Bodies are read to ``max_body_bytes`` and cut there
(``truncated``). No proxy is inherited, no cookie jar is kept between
requests, and only the cookies a site declares (with its reason) are sent.
"""

import asyncio
import ipaddress
import socket
import time
from collections.abc import Mapping
from dataclasses import dataclass, field
from typing import Any, Protocol
from urllib.parse import urljoin, urlsplit


@dataclass(frozen=True)
class FetchedResponse:
    url: str
    final_url: str
    status: int
    headers: Mapping[str, str]
    body: bytes
    elapsed_seconds: float
    truncated: bool = False
    hops: tuple[str, ...] = field(default=())

    @property
    def content_type(self) -> str:
        return self.headers.get("content-type", "").split(";")[0].strip().lower()


class FetchError(Exception):
    """A request that produced no HTTP response (DNS, TCP, TLS, timeout, guard)."""


class WatchTransport(Protocol):
    async def get(
        self,
        url: str,
        headers: Mapping[str, str],
        cookies: Mapping[str, str],
        *,
        timeout: float,
        max_bytes: int,
        max_redirects: int,
    ) -> FetchedResponse: ...

    async def close(self) -> None: ...


async def public_only(host: str, port: int) -> None:
    """Refuse a host that resolves to any non-public address."""
    loop = asyncio.get_running_loop()
    try:
        infos = await loop.getaddrinfo(host, port, type=socket.SOCK_STREAM)
    except socket.gaierror as error:
        raise FetchError(f"dns: {host}: {error}") from None
    for info in infos:
        address = ipaddress.ip_address(info[4][0])
        if not address.is_global:
            raise FetchError(f"guard: {host} resolves to non-public {address}")


class CurlWatchTransport:
    def __init__(self, impersonation_profile: str, *, accept_language: str = "") -> None:
        from curl_cffi.requests import AsyncSession

        self._profile = impersonation_profile
        self._accept_language = accept_language
        self._session: Any = AsyncSession(impersonate=impersonation_profile)

    async def close(self) -> None:
        await self._session.close()

    async def get(
        self,
        url: str,
        headers: Mapping[str, str],
        cookies: Mapping[str, str],
        *,
        timeout: float,
        max_bytes: int,
        max_redirects: int,
    ) -> FetchedResponse:
        started = time.monotonic()
        current = url
        hops: list[str] = []
        sent = dict(headers)
        if self._accept_language and "accept-language" not in {k.lower() for k in sent}:
            sent["Accept-Language"] = self._accept_language
        for _ in range(max_redirects + 1):
            parts = urlsplit(current)
            if parts.scheme not in ("http", "https") or not parts.hostname:
                raise FetchError(f"guard: {current} is not an http(s) URL")
            await public_only(
                parts.hostname, parts.port or (443 if parts.scheme == "https" else 80)
            )
            try:
                response = await self._session.get(
                    current,
                    headers=sent,
                    cookies=dict(cookies) or None,
                    timeout=timeout,
                    allow_redirects=False,
                    stream=True,
                    discard_cookies=True,
                )
            except Exception as error:  # curl_cffi raises its own RequestException family
                raise FetchError(f"{type(error).__name__}: {str(error)[:200]}") from None
            try:
                status = int(response.status_code)
                received = {key.lower(): value for key, value in response.headers.items()}
                if status in (301, 302, 303, 307, 308) and received.get("location"):
                    hops.append(current)
                    current = urljoin(current, received["location"])
                    for name in ("If-None-Match", "If-Modified-Since"):
                        sent.pop(name, None)
                    continue
                body = bytearray()
                truncated = False
                async for chunk in response.aiter_content():
                    room = max_bytes - len(body)
                    body.extend(chunk[:room])
                    if len(chunk) > room:
                        truncated = True
                        break
            except FetchError:
                raise
            except Exception as error:
                raise FetchError(f"{type(error).__name__}: {str(error)[:200]}") from None
            finally:
                await response.aclose()
            return FetchedResponse(
                url,
                current,
                status,
                received,
                bytes(body),
                time.monotonic() - started,
                truncated,
                tuple(hops),
            )
        raise FetchError(f"redirects: more than {max_redirects} hops from {url}")
