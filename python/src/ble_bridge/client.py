"""Client of the local HTTP API, used by the CLI and the MCP server."""

from __future__ import annotations

import os
from typing import Any

import aiohttp

DEFAULT_URL = "http://127.0.0.1:8765"


class BridgeDown(Exception):
    """No bridge is listening."""


class Client:
    def __init__(self, url: str | None = None) -> None:
        self.url = (url or os.environ.get("BLEBRIDGE_URL") or DEFAULT_URL).rstrip("/")

    async def _request(self, method: str, path: str, *, limit: float, **kwargs: Any) -> dict[str, Any]:
        try:
            async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=limit)) as http:
                async with http.request(method, self.url + path, **kwargs) as response:
                    body: dict[str, Any] = await response.json()
                    return body
        except (aiohttp.ContentTypeError, ValueError) as error:
            raise BridgeDown(f"{self.url} answered, but it is not a bridge ({error})") from error
        except (aiohttp.ClientError, TimeoutError) as error:
            raise BridgeDown(f"no bridge at {self.url} ({error}); start it with: blebridge serve") from error

    async def status(self) -> dict[str, Any]:
        return await self._request("GET", "/status", limit=10)

    async def info(self) -> dict[str, Any]:
        return await self._request("GET", "/info", limit=10)

    async def data(self) -> dict[str, Any]:
        return await self._request("GET", "/data", limit=10)

    async def log(self, since: int = 0, wait: float = 0.0) -> dict[str, Any]:
        return await self._request("GET", "/log", limit=wait + 10, params={"since": str(since), "wait": str(wait)})

    async def send(self, command: str, timeout: float = 10.0) -> dict[str, Any]:
        # An ordinary command may queue behind a running one, so the HTTP limit is generous.
        return await self._request("POST", "/send", limit=timeout + 600, json={"command": command, "timeout": timeout})

    async def expect(self, pattern: str, timeout: float = 10.0, since: int | None = None) -> dict[str, Any]:
        body = {"pattern": pattern, "timeout": timeout, "since": since}
        return await self._request("POST", "/expect", limit=timeout + 10, json=body)

    async def flash(self, path: str) -> dict[str, Any]:
        return await self._request("POST", "/flash", limit=900, json={"path": path})
