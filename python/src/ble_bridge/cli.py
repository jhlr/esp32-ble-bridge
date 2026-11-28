"""`blebridge`: run the bridge, or talk to a running one."""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import sys
import threading
from pathlib import Path
from typing import Any

from aiohttp import web

from . import mcp_server
from .client import DEFAULT_URL, BridgeDown, Client
from .link import BleConnector, LinkError, scan
from .server import create_app
from .session import Session

SECRET_ENV = "BLEBRIDGE_OTA_SECRET"


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="blebridge", description=__doc__)
    parser.add_argument("--url", help=f"bridge address (default {DEFAULT_URL}, or $BLEBRIDGE_URL)")
    sub = parser.add_subparsers(dest="action", required=True)

    sub.add_parser("scan", help="list nearby devices")
    serve = sub.add_parser("serve", help="connect to a device and expose it on localhost")
    serve.add_argument("--name", help="advertised device name")
    serve.add_argument("--address", help="device address (a UUID on macOS)")
    serve.add_argument("--port", type=int, default=8765)
    serve.add_argument("--log", type=Path, help="log file (default ~/.cache/blebridge/<port>.log)")
    serve.add_argument("--ota-secret-file", type=Path, help=f"allow flashing with the secret in this file (or set ${SECRET_ENV})")

    sub.add_parser("info", help="what the device says about itself")
    sub.add_parser("data", help="latest telemetry")
    send = sub.add_parser("send", help="run a command and print its output")
    send.add_argument("command", nargs="+")
    send.add_argument("--timeout", type=float, default=10.0)
    sub.add_parser("stop", help="interrupt the running command")
    log = sub.add_parser("log", help="print the device output")
    log.add_argument("-f", "--follow", action="store_true")
    expect = sub.add_parser("expect", help="wait for a regular expression in the output (exit 1 on timeout)")
    expect.add_argument("pattern")
    expect.add_argument("--timeout", type=float, default=10.0)
    flash = sub.add_parser("flash", help="update the firmware through the running bridge")
    flash.add_argument("firmware", type=Path)
    sub.add_parser("console", help="interactive console")
    sub.add_parser("mcp", help="MCP server on stdio")
    return parser


async def _serve(args: argparse.Namespace) -> None:
    secret = os.environ.get(SECRET_ENV, "")
    if args.ota_secret_file:
        secret = args.ota_secret_file.read_text(encoding="utf-8").strip()
    log_path: Path = args.log or Path.home() / ".cache" / "blebridge" / f"{args.port}.log"
    session = Session(BleConnector(args.name, args.address), log_path)
    runner = web.AppRunner(create_app(session, secret))
    await runner.setup()
    try:
        await web.TCPSite(runner, "127.0.0.1", args.port).start()
        print(f"bridge on http://127.0.0.1:{args.port}, log in {log_path} (Ctrl+C quits)", flush=True)
        link = asyncio.create_task(session.run())
        echo = asyncio.create_task(_echo(session))
        try:
            await link
        finally:
            link.cancel()
            echo.cancel()
            await asyncio.gather(link, echo, return_exceptions=True)
    finally:
        await runner.cleanup()
        session.log.close()


async def _echo(session: Session) -> None:
    offset = 0
    while True:
        await session.log.wait(offset, 3600)
        text, offset = session.log.since(offset), session.log.end
        print(text, end="", flush=True)


async def _scan() -> int:
    found = await scan()
    for device, name in found:
        print(f"{name}\t{device.address}")
    if not found:
        print("no device found", file=sys.stderr)
    return 0 if found else 1


def _report(result: dict[str, Any]) -> int:
    if output := result.get("output"):
        print(output, end="" if output.endswith("\n") else "\n")
    if result.get("ok") is False:
        print(f"error: {result.get('error', 'failed')}", file=sys.stderr)
        return 1
    return 0


class _Tail:
    """Prints the device output from an offset on, remembering how far it got."""

    def __init__(self, client: Client, offset: int) -> None:
        self._client = client
        self._offset = offset

    async def step(self, wait: float = 0.0) -> None:
        page = await self._client.log(self._offset, wait)
        print(page["text"], end="", flush=True)
        self._offset = page["next"]

    async def follow(self) -> None:
        while True:
            await self.step(30.0)


async def _console(client: Client) -> None:
    status = await client.status()
    print(f"{status['device'] or 'no device yet'}. Type commands ('help' lists them), Ctrl+D quits.")
    lines: asyncio.Queue[str | None] = asyncio.Queue()
    loop = asyncio.get_running_loop()

    def read_stdin() -> None:
        for line in sys.stdin:
            loop.call_soon_threadsafe(lines.put_nowait, line.strip())
        loop.call_soon_threadsafe(lines.put_nowait, None)

    threading.Thread(target=read_stdin, daemon=True).start()

    async def run_one(command: str) -> None:
        result = await client.send(command, 600.0)
        if result.get("ok") is False:
            print(f"error: {result.get('error')}", flush=True)

    tail = _Tail(client, status["next"])
    follower = asyncio.create_task(tail.follow())
    sends: set[asyncio.Task[None]] = set()
    try:
        while (line := await lines.get()) is not None:
            if line:  # sent in the background, so that "stop" can be typed while a command runs
                task = asyncio.create_task(run_one(line))
                sends.add(task)
                task.add_done_callback(sends.discard)
        await asyncio.gather(*sends)  # end of input: finish what was asked
    finally:
        for task in (follower, *sends):
            task.cancel()
        await asyncio.gather(follower, *sends, return_exceptions=True)
    await tail.step()


async def _client_action(args: argparse.Namespace) -> int:
    client = Client(args.url)
    if args.action == "send":
        return _report(await client.send(" ".join(args.command), args.timeout))
    if args.action == "stop":
        return _report(await client.send("stop"))
    if args.action == "info":
        info = await client.info()
        if info.get("ok") is False:
            return _report(info)
        print(json.dumps(info, indent=2, ensure_ascii=False))
    elif args.action == "data":
        print(json.dumps(await client.data(), indent=2, ensure_ascii=False))
    elif args.action == "log":
        tail = _Tail(client, 0)
        await tail.step()
        if args.follow:
            await tail.follow()
    elif args.action == "expect":
        result = await client.expect(args.pattern, args.timeout)
        if result["ok"]:
            print(result["match"])
        else:
            print(f"error: {result.get('error') or f'no match after {args.timeout:g} s'}", file=sys.stderr)
        return 0 if result["ok"] else 1
    elif args.action == "flash":
        code = _report(await client.flash(str(args.firmware.resolve())))
        if code == 0:
            print("firmware accepted, the device is restarting")
        return code
    elif args.action == "console":
        await _console(client)
    return 0


async def _run(args: argparse.Namespace) -> int:
    if args.action == "scan":
        return await _scan()
    if args.action == "serve":
        await _serve(args)
        return 0
    if args.action == "mcp":
        await mcp_server.serve(args.url)
        return 0
    return await _client_action(args)


def main() -> None:
    args = _parser().parse_args()
    try:
        sys.exit(asyncio.run(_run(args)))
    except KeyboardInterrupt:
        sys.exit(130)
    except (BridgeDown, LinkError, OSError, re.error) as error:
        sys.exit(f"error: {error}")


if __name__ == "__main__":
    main()
