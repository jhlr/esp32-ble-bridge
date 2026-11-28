"""Append-only text log with absolute offsets, a bounded memory window and an optional file."""

from __future__ import annotations

import asyncio
from pathlib import Path


class Log:
    def __init__(self, path: Path | None = None, window: int = 200_000) -> None:
        self._text = ""
        self._base = 0  # offset of _text[0] since the start
        self._window = window
        self._changed = asyncio.Event()
        self._file = None
        if path:
            path.parent.mkdir(parents=True, exist_ok=True)
            self._file = path.open("a", buffering=1, encoding="utf-8")

    @property
    def end(self) -> int:
        return self._base + len(self._text)

    def append(self, text: str) -> None:
        self._text += text
        excess = len(self._text) - self._window
        if excess > 0:
            self._text = self._text[excess:]
            self._base += excess
        if self._file:
            self._file.write(text)
        changed, self._changed = self._changed, asyncio.Event()
        changed.set()

    def since(self, offset: int) -> str:
        return self._text[max(offset - self._base, 0) :]

    async def wait(self, offset: int, timeout: float) -> bool:
        """Waits until there is text past `offset`; False on timeout."""
        try:
            async with asyncio.timeout(timeout):
                while self.end <= offset:
                    await self._changed.wait()
        except TimeoutError:
            return False
        return True

    async def changed(self) -> None:
        await self._changed.wait()

    def close(self) -> None:
        if self._file:
            self._file.close()
            self._file = None
