"""Local HTTP API over a Session. Bound to the loopback interface and closed to browsers."""

from __future__ import annotations

import re
from collections.abc import Awaitable, Callable
from pathlib import Path

from aiohttp import web

from . import ota
from .session import Session

SESSION = web.AppKey("session", Session)
SECRET = web.AppKey("ota_secret", str)
_LOOPBACK = {"127.0.0.1", "localhost", "::1"}
_WAIT_MAX = 600.0

Handler = Callable[[web.Request], Awaitable[web.StreamResponse]]


def _error(message: str, status: int = 400) -> web.Response:
    return web.json_response({"ok": False, "error": message}, status=status)


@web.middleware
async def local_only(request: web.Request, handler: Handler) -> web.StreamResponse:
    # A web page could otherwise reach this port: reject browser requests and DNS rebinding.
    if request.url.host not in _LOOPBACK or "Origin" in request.headers:
        return _error("only local, non-browser clients are accepted", 403)
    if request.method == "POST" and request.content_type != "application/json":
        return _error("send application/json", 415)
    try:
        return await handler(request)
    except (ValueError, TypeError, re.error) as error:
        return _error(str(error))


async def _body(request: web.Request) -> dict[str, object]:
    body = await request.json()
    if not isinstance(body, dict):
        raise ValueError("expected a JSON object")
    return body


def _seconds(value: object, default: float) -> float:
    if value is None:
        return default
    if not isinstance(value, int | float | str):
        raise ValueError("expected a number of seconds")
    return min(max(float(value), 0.0), _WAIT_MAX)


async def status(request: web.Request) -> web.Response:
    session = request.app[SESSION]
    manifest = session.manifest
    return web.json_response(
        {
            "connected": session.connected,
            "device": manifest.name if manifest else None,
            "flashing": session.flashing,
            "can_flash": bool(manifest and manifest.ota and request.app[SECRET]),
            "next": session.log.end,
        }
    )


async def info(request: web.Request) -> web.Response:
    manifest = request.app[SESSION].manifest
    if manifest is None:
        return _error("no device description yet (connected?)", 503)
    return web.json_response({"ok": True, **manifest.to_json()})


async def data(request: web.Request) -> web.Response:
    session = request.app[SESSION]
    return web.json_response({"connected": session.connected, "time": session.data_time, "data": session.data})


async def log(request: web.Request) -> web.Response:
    session = request.app[SESSION]
    since = int(request.query.get("since", "0"))
    wait = _seconds(request.query.get("wait"), 0.0)
    if wait:
        await session.log.wait(since, wait)
    return web.json_response({"text": session.log.since(since), "next": session.log.end, "connected": session.connected})


async def send(request: web.Request) -> web.Response:
    body = await _body(request)
    reply = await request.app[SESSION].send(str(body.get("command", "")), _seconds(body.get("timeout"), 10.0))
    return web.json_response(reply.to_json())


async def expect(request: web.Request) -> web.Response:
    body = await _body(request)
    since = body.get("since")
    if since is not None and not isinstance(since, int):
        raise ValueError("since must be an integer offset")
    match, offset = await request.app[SESSION].expect(str(body.get("pattern", "")), _seconds(body.get("timeout"), 10.0), since)
    return web.json_response(
        {
            "ok": match is not None,
            "match": match.group(0) if match else None,
            "groups": list(match.groups()) if match else [],
            "next": offset,
        }
    )


async def flash(request: web.Request) -> web.Response:
    secret = request.app[SECRET]
    if not secret:
        return _error("start the bridge with an OTA secret to allow flashing", 403)
    path = Path(str((await _body(request)).get("path", ""))).expanduser()
    if not path.is_absolute() or not path.is_file():
        return _error(f"not an absolute path to a firmware file: {path}", 404)
    try:
        await request.app[SESSION].flash(path.read_bytes(), secret)
    except ota.OtaError as error:
        return web.json_response({"ok": False, "error": str(error)})
    return web.json_response({"ok": True})


def create_app(session: Session, ota_secret: str = "") -> web.Application:
    app = web.Application(middlewares=[local_only])
    app[SESSION] = session
    app[SECRET] = ota_secret
    app.add_routes(
        [
            web.get("/status", status),
            web.get("/info", info),
            web.get("/data", data),
            web.get("/log", log),
            web.post("/send", send),
            web.post("/expect", expect),
            web.post("/flash", flash),
        ]
    )
    return app
