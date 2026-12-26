#!/usr/bin/env python3
"""Standalone WebSocket server for verifying the ESP32 firmware connection.

The script intentionally uses only the Python standard library. It implements
the RFC 6455 server handshake and the subset of the protocol needed to verify a
device connection, including masked client frames, Ping/Pong, text, binary,
fragmented messages and close frames.

Typical usage:

    python tools/verify_websocket.py
    python tools/verify_websocket.py --once

The ESP32 project currently connects to ws://<PC_IP>:8765/.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import hashlib
import socket
import struct
import sys
import time
from dataclasses import dataclass, field
from datetime import datetime
from typing import Dict, Optional, Sequence, Tuple


WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
DEFAULT_WELCOME = '{"type":"hello","source":"esp32p4_voice-verifier"}'

OP_CONTINUATION = 0x0
OP_TEXT = 0x1
OP_BINARY = 0x2
OP_CLOSE = 0x8
OP_PING = 0x9
OP_PONG = 0xA


def log(remote: str, level: str, message: str) -> None:
    timestamp = datetime.now().strftime("%H:%M:%S.%f")[:-3]
    print(f"{timestamp} {level:<5} [{remote}] {message}", flush=True)


def local_ipv4_addresses() -> Sequence[str]:
    addresses = set()

    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            # UDP connect only asks the routing table for the preferred source
            # address; it does not send a packet.
            sock.connect(("8.8.8.8", 80))
            addresses.add(sock.getsockname()[0])
        finally:
            sock.close()
    except OSError:
        pass

    try:
        for address in socket.gethostbyname_ex(socket.gethostname())[2]:
            if not address.startswith("127."):
                addresses.add(address)
    except OSError:
        pass

    return sorted(addresses)


def token_present(header_value: str, expected: str) -> bool:
    return expected in {
        token.strip().lower() for token in header_value.split(",") if token.strip()
    }


@dataclass
class ParserState:
    pending_pong: Optional[asyncio.Future] = None
    fragmented_opcode: Optional[int] = None
    fragmented_payload: bytearray = field(default_factory=bytearray)


@dataclass
class ConnectionStats:
    remote: str
    handshake: bool = False
    path: str = ""
    connected_at: float = field(default_factory=time.monotonic)
    frames: int = 0
    text_messages: int = 0
    binary_messages: int = 0
    pings_received: int = 0
    pongs_received: int = 0
    close_code: Optional[int] = None


class ProtocolError(Exception):
    def __init__(self, code: int, reason: str) -> None:
        super().__init__(reason)
        self.code = code
        self.reason = reason


def summary_preview(data: bytes, limit: int, binary: bool) -> str:
    if binary:
        shown = data[:limit].hex(" ")
    else:
        shown = data[:limit].decode("utf-8", errors="backslashreplace")

    suffix = f" ... ({len(data)} bytes total)" if len(data) > limit else ""
    return f"{shown!r}{suffix}"


async def write_http_error(
    writer: asyncio.StreamWriter,
    status: str,
    message: str,
    extra_headers: Optional[Sequence[str]] = None,
) -> None:
    headers = [
        f"HTTP/1.1 {status}",
        "Connection: close",
        "Content-Type: text/plain; charset=utf-8",
        f"Content-Length: {len(message.encode('utf-8'))}",
        "Server: esp32p4-voice-ws-verifier/1.0",
    ]
    if extra_headers:
        headers.extend(extra_headers)

    response = "\r\n".join(headers) + "\r\n\r\n" + message
    writer.write(response.encode("utf-8"))
    await writer.drain()


async def perform_handshake(
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
    remote: str,
    args: argparse.Namespace,
) -> Tuple[bool, str]:
    try:
        raw_request = await asyncio.wait_for(
            reader.readuntil(b"\r\n\r\n"), timeout=args.handshake_timeout
        )
    except asyncio.TimeoutError:
        log(remote, "ERROR", "HTTP upgrade handshake timed out")
        return False, ""
    except asyncio.IncompleteReadError:
        log(remote, "ERROR", "TCP connection closed before the HTTP handshake")
        return False, ""
    except asyncio.LimitOverrunError:
        await write_http_error(writer, "431 Request Header Fields Too Large", "Headers too large")
        return False, ""

    if len(raw_request) > args.max_header_size:
        await write_http_error(writer, "431 Request Header Fields Too Large", "Headers too large")
        return False, ""

    try:
        request_text = raw_request.decode("latin-1")
        request_line, *header_lines = request_text.split("\r\n")
        method, target, version = request_line.split(" ", 2)
    except (UnicodeDecodeError, ValueError):
        await write_http_error(writer, "400 Bad Request", "Malformed HTTP request")
        return False, ""

    headers: Dict[str, str] = {}
    for line in header_lines:
        if not line:
            continue
        if ":" not in line:
            await write_http_error(writer, "400 Bad Request", "Malformed HTTP header")
            return False, ""
        name, value = line.split(":", 1)
        lname = name.strip().lower()
        headers[lname] = f"{headers[lname]}, {value.strip()}" if lname in headers else value.strip()

    path = target.split("?", 1)[0] or "/"
    if method != "GET" or version != "HTTP/1.1":
        await write_http_error(writer, "400 Bad Request", "Expected GET HTTP/1.1")
        return False, path
    if not token_present(headers.get("upgrade", ""), "websocket"):
        await write_http_error(writer, "400 Bad Request", "Missing Upgrade: websocket")
        return False, path
    if not token_present(headers.get("connection", ""), "upgrade"):
        await write_http_error(writer, "400 Bad Request", "Missing Connection: Upgrade")
        return False, path
    if headers.get("sec-websocket-version", "").strip() != "13":
        await write_http_error(
            writer,
            "426 Upgrade Required",
            "Only WebSocket version 13 is supported",
            ["Sec-WebSocket-Version: 13"],
        )
        return False, path
    if args.expect_path and path != args.expect_path:
        await write_http_error(
            writer,
            "404 Not Found",
            f"Expected WebSocket path {args.expect_path!r}, received {path!r}",
        )
        return False, path

    key = headers.get("sec-websocket-key", "").strip()
    try:
        decoded_key = base64.b64decode(key, validate=True)
    except ValueError:
        decoded_key = b""
    if len(decoded_key) != 16:
        await write_http_error(writer, "400 Bad Request", "Invalid Sec-WebSocket-Key")
        return False, path

    accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode("ascii")).digest()).decode("ascii")
    response = (
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Accept: {accept}\r\n"
        "Server: esp32p4-voice-ws-verifier/1.0\r\n"
        "\r\n"
    )
    writer.write(response.encode("ascii"))
    await writer.drain()

    peer = writer.get_extra_info("peername")
    log(remote, "INFO", f"HTTP 101 handshake OK: {method} {target} from {peer}")
    return True, path


async def send_frame(writer: asyncio.StreamWriter, opcode: int, payload: bytes = b"") -> None:
    first_byte = 0x80 | opcode
    length = len(payload)

    if length < 126:
        header = struct.pack("!BB", first_byte, length)
    elif length <= 0xFFFF:
        header = struct.pack("!BBH", first_byte, 126, length)
    else:
        header = struct.pack("!BBQ", first_byte, 127, length)

    writer.write(header + payload)
    await writer.drain()


async def send_close(
    writer: asyncio.StreamWriter,
    code: int,
    reason: str,
) -> None:
    reason_bytes = reason.encode("utf-8")[:123]
    await send_frame(writer, OP_CLOSE, struct.pack("!H", code) + reason_bytes)


async def read_frame(
    reader: asyncio.StreamReader,
    remote: str,
    max_frame_size: int,
) -> Tuple[bool, int, bytes]:
    first, second = await reader.readexactly(2)
    fin = bool(first & 0x80)
    opcode = first & 0x0F

    if first & 0x70:
        raise ProtocolError(1002, "RSV bits are not supported")

    masked = bool(second & 0x80)
    length = second & 0x7F
    if length == 126:
        length = struct.unpack("!H", await reader.readexactly(2))[0]
    elif length == 127:
        length = struct.unpack("!Q", await reader.readexactly(8))[0]
        if length & (1 << 63):
            raise ProtocolError(1002, "Invalid 64-bit frame length")

    if opcode >= OP_CLOSE and (not fin or length > 125):
        raise ProtocolError(1002, "Invalid control frame")
    if length > max_frame_size:
        raise ProtocolError(1009, f"Frame exceeds configured limit ({max_frame_size} bytes)")
    if not masked:
        raise ProtocolError(1002, "Client frames must be masked")

    mask = await reader.readexactly(4)
    payload = bytearray(await reader.readexactly(length))
    for index in range(length):
        payload[index] ^= mask[index & 3]

    return fin, opcode, bytes(payload)


async def handle_message(
    writer: asyncio.StreamWriter,
    remote: str,
    opcode: int,
    payload: bytes,
    stats: ConnectionStats,
    args: argparse.Namespace,
) -> None:
    if opcode == OP_TEXT:
        try:
            payload.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise ProtocolError(1007, "Invalid UTF-8 text message") from exc
        stats.text_messages += 1
        log(
            remote,
            "INFO",
            f"recv TEXT {len(payload)} bytes: {summary_preview(payload, args.preview_bytes, False)}",
        )
    elif opcode == OP_BINARY:
        stats.binary_messages += 1
        log(
            remote,
            "INFO",
            f"recv BINARY {len(payload)} bytes: {summary_preview(payload, args.preview_bytes, True)}",
        )
    else:
        raise ProtocolError(1002, f"Unexpected data opcode {opcode}")

    if args.echo:
        await send_frame(writer, opcode, payload)
        log(remote, "INFO", f"echoed {len(payload)} bytes")


async def receive_loop(
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
    remote: str,
    state: ParserState,
    stats: ConnectionStats,
    args: argparse.Namespace,
) -> None:
    while True:
        fin, opcode, payload = await read_frame(reader, remote, args.max_frame_size)
        stats.frames += 1

        if opcode == OP_CLOSE:
            stats.close_code = struct.unpack("!H", payload[:2])[0] if len(payload) >= 2 else 1005
            reason = payload[2:].decode("utf-8", errors="replace")
            log(remote, "INFO", f"recv CLOSE code={stats.close_code} reason={reason!r}")
            try:
                await send_frame(writer, OP_CLOSE, payload[:125])
            except (ConnectionError, asyncio.CancelledError):
                pass
            return

        if opcode == OP_PING:
            stats.pings_received += 1
            await send_frame(writer, OP_PONG, payload)
            log(remote, "INFO", f"recv PING {len(payload)} bytes; sent PONG")
            continue

        if opcode == OP_PONG:
            stats.pongs_received += 1
            if state.pending_pong is not None and not state.pending_pong.done():
                state.pending_pong.set_result(True)
            log(remote, "INFO", f"recv PONG {len(payload)} bytes; link is alive")
            continue

        if opcode == OP_CONTINUATION:
            if state.fragmented_opcode is None:
                raise ProtocolError(1002, "Unexpected continuation frame")
            state.fragmented_payload.extend(payload)
            if len(state.fragmented_payload) > args.max_message_size:
                raise ProtocolError(1009, "Fragmented message exceeds configured limit")
            if fin:
                complete_opcode = state.fragmented_opcode
                complete_payload = bytes(state.fragmented_payload)
                state.fragmented_opcode = None
                state.fragmented_payload.clear()
                await handle_message(writer, remote, complete_opcode, complete_payload, stats, args)
            continue

        if opcode not in (OP_TEXT, OP_BINARY):
            raise ProtocolError(1002, f"Unknown opcode {opcode}")
        if state.fragmented_opcode is not None:
            raise ProtocolError(1002, "New data frame received during fragmented message")

        if fin:
            await handle_message(writer, remote, opcode, payload, stats, args)
        else:
            state.fragmented_opcode = opcode
            state.fragmented_payload = bytearray(payload)


async def ping_loop(
    writer: asyncio.StreamWriter,
    remote: str,
    state: ParserState,
    args: argparse.Namespace,
) -> None:
    delay = 0.25 if args.initial_ping else args.ping_interval
    while True:
        await asyncio.sleep(delay)
        if writer.is_closing():
            return

        pong_future = asyncio.get_running_loop().create_future()
        state.pending_pong = pong_future
        payload = struct.pack("!d", time.monotonic())
        await send_frame(writer, OP_PING, payload)
        log(remote, "INFO", "sent PING")

        try:
            await asyncio.wait_for(asyncio.shield(pong_future), timeout=args.ping_timeout)
        except asyncio.TimeoutError:
            log(remote, "WARN", f"no PONG received within {args.ping_timeout:.1f}s")
        finally:
            if state.pending_pong is pong_future:
                state.pending_pong = None

        delay = args.ping_interval


async def close_once_connection(
    writer: asyncio.StreamWriter,
    remote: str,
    args: argparse.Namespace,
) -> None:
    await asyncio.sleep(args.once_settle)
    if writer.is_closing():
        return
    log(remote, "INFO", "once mode complete; sending CLOSE")
    try:
        await send_close(writer, 1000, "verification complete")
        await asyncio.sleep(0.5)
    finally:
        writer.close()


async def handle_connection(
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
    args: argparse.Namespace,
) -> ConnectionStats:
    peer = writer.get_extra_info("peername")
    remote = f"{peer[0]}:{peer[1]}" if isinstance(peer, tuple) and len(peer) >= 2 else "unknown"
    stats = ConnectionStats(remote=remote)
    log(remote, "INFO", "TCP connected; waiting for WebSocket upgrade")

    try:
        handshake_ok, path = await perform_handshake(reader, writer, remote, args)
        stats.handshake = handshake_ok
        stats.path = path
        if not handshake_ok:
            return stats

        state = ParserState()
        ping_task: Optional[asyncio.Task] = None
        close_task: Optional[asyncio.Task] = None

        try:
            if args.welcome and not args.no_welcome:
                welcome = args.welcome.encode("utf-8")
                await send_frame(writer, OP_TEXT, welcome)
                log(remote, "INFO", f"sent welcome TEXT {len(welcome)} bytes")

            if args.ping_interval > 0:
                ping_task = asyncio.create_task(ping_loop(writer, remote, state, args))
            if args.once:
                close_task = asyncio.create_task(close_once_connection(writer, remote, args))

            await receive_loop(reader, writer, remote, state, stats, args)
        except ProtocolError as exc:
            log(remote, "ERROR", f"protocol error {exc.code}: {exc.reason}")
            try:
                await send_close(writer, exc.code, exc.reason)
            except (ConnectionError, asyncio.CancelledError):
                pass
        except asyncio.IncompleteReadError:
            log(remote, "WARN", "TCP connection closed without a WebSocket CLOSE frame")
        except (ConnectionResetError, BrokenPipeError):
            log(remote, "WARN", "TCP connection reset")
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            log(remote, "ERROR", f"unexpected connection error: {exc!r}")
            if args.debug:
                raise
        finally:
            for task in (ping_task, close_task):
                if task is not None and not task.done():
                    task.cancel()
            tasks = [task for task in (ping_task, close_task) if task is not None]
            if tasks:
                await asyncio.gather(*tasks, return_exceptions=True)
    finally:
        if not writer.is_closing():
            writer.close()
        try:
            await writer.wait_closed()
        except (ConnectionError, OSError):
            pass

        elapsed = time.monotonic() - stats.connected_at
        if stats.handshake:
            log(
                remote,
                "INFO",
                "handshake verified: "
                f"duration={elapsed:.2f}s frames={stats.frames} "
                f"text={stats.text_messages} binary={stats.binary_messages} "
                f"pongs={stats.pongs_received}",
            )
        else:
            log(remote, "WARN", f"connection rejected or failed after {elapsed:.2f}s")

    return stats


async def serve(args: argparse.Namespace) -> int:
    all_stats = []
    active_writers = set()
    shutdown_event = asyncio.Event()
    pending_handlers = set()

    async def connection_wrapper(
        reader: asyncio.StreamReader,
        writer: asyncio.StreamWriter,
    ) -> None:
        active_writers.add(writer)
        stats = await handle_connection(reader, writer, args)
        active_writers.discard(writer)
        all_stats.append(stats)
        if stats.handshake:
            print("RESULT: WebSocket handshake PASS", flush=True)
        else:
            print("RESULT: WebSocket handshake FAIL", flush=True)

        if args.once and stats.handshake:
            shutdown_event.set()

    server = await asyncio.start_server(
        lambda reader, writer: track_handler(reader, writer),
        host=args.host,
        port=args.port,
        limit=args.max_header_size + 4096,
    )

    def track_handler(
        reader: asyncio.StreamReader,
        writer: asyncio.StreamWriter,
    ) -> None:
        task = asyncio.create_task(connection_wrapper(reader, writer))
        pending_handlers.add(task)
        task.add_done_callback(pending_handlers.discard)

    sockets = server.sockets or []
    log("server", "INFO", f"listening on {args.host}:{args.port}{args.expect_path or '/'}")
    for address in local_ipv4_addresses():
        log("server", "INFO", f"ESP32 target URL: ws://{address}:{args.port}/")
    if args.host in ("0.0.0.0", "::"):
        log("server", "WARN", "Allow Python through the Windows firewall for inbound TCP traffic")

    async with server:
        try:
            if args.once:
                timeout = args.start_timeout if args.start_timeout > 0 else None
                try:
                    await asyncio.wait_for(shutdown_event.wait(), timeout=timeout)
                except asyncio.TimeoutError:
                    log("server", "ERROR", f"no WebSocket connection within {args.start_timeout:.1f}s")
                    return 1
            elif args.duration > 0:
                try:
                    await asyncio.wait_for(shutdown_event.wait(), timeout=args.duration)
                except asyncio.TimeoutError:
                    log("server", "INFO", f"test duration {args.duration:.1f}s elapsed")
            else:
                await shutdown_event.wait()
        finally:
            server.close()
            await server.wait_closed()
            for writer in list(active_writers):
                writer.close()
            if pending_handlers:
                await asyncio.wait(list(pending_handlers), timeout=2.0)

    handshakes = sum(stats.handshake for stats in all_stats)
    pongs = sum(stats.pongs_received for stats in all_stats)
    print(
        f"SUMMARY: connections={len(all_stats)} handshakes={handshakes} pongs={pongs}",
        flush=True,
    )

    if handshakes == 0:
        print("RESULT: FAIL - no valid WebSocket connection was established", flush=True)
        return 1
    if args.require_pong and pongs == 0:
        print("RESULT: FAIL - handshake succeeded but no PONG was received", flush=True)
        return 1

    print("RESULT: PASS - ESP32 WebSocket connection verified", flush=True)
    return 0


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Run a dependency-free WebSocket test server for the ESP32 firmware. "
            "The default bind port matches the current project (8765)."
        )
    )
    parser.add_argument("--host", default="0.0.0.0", help="listen address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8765, help="listen port (default: 8765)")
    parser.add_argument(
        "--expect-path",
        default="/",
        help="required HTTP WebSocket path; set to an empty string to accept any path (default: /)",
    )
    parser.add_argument(
        "--welcome",
        default=DEFAULT_WELCOME,
        help="text message sent immediately after a successful handshake",
    )
    parser.add_argument("--no-welcome", action="store_true", help="do not send a welcome message")
    parser.add_argument(
        "--ping-interval",
        type=float,
        default=15.0,
        help="seconds between server Ping frames; 0 disables Ping (default: 15)",
    )
    parser.add_argument(
        "--initial-ping",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="send the first Ping 0.25s after connecting (default: enabled)",
    )
    parser.add_argument(
        "--ping-timeout",
        type=float,
        default=3.0,
        help="seconds to wait for each Pong (default: 3)",
    )
    parser.add_argument(
        "--require-pong",
        action="store_true",
        help="return a failure exit code unless at least one Pong is received",
    )
    parser.add_argument("--echo", action="store_true", help="echo received text/binary messages")
    parser.add_argument(
        "--once",
        action="store_true",
        help="verify one connection, close it, and exit with a status code",
    )
    parser.add_argument(
        "--once-settle",
        type=float,
        default=1.5,
        help="seconds to keep a successful --once connection open (default: 1.5)",
    )
    parser.add_argument(
        "--start-timeout",
        type=float,
        default=30.0,
        help="seconds to wait for the first connection in --once mode; 0 waits forever",
    )
    parser.add_argument(
        "--duration",
        type=float,
        default=0,
        help="stop after this many seconds; 0 runs until Ctrl+C (default: 0)",
    )
    parser.add_argument(
        "--handshake-timeout",
        type=float,
        default=5.0,
        help="seconds allowed for the HTTP upgrade (default: 5)",
    )
    parser.add_argument(
        "--max-header-size",
        type=int,
        default=16 * 1024,
        help="maximum HTTP header size (default: 16384)",
    )
    parser.add_argument(
        "--max-frame-size",
        type=int,
        default=16 * 1024 * 1024,
        help="maximum individual frame size (default: 16 MiB)",
    )
    parser.add_argument(
        "--max-message-size",
        type=int,
        default=32 * 1024 * 1024,
        help="maximum fragmented message size (default: 32 MiB)",
    )
    parser.add_argument(
        "--preview-bytes",
        type=int,
        default=128,
        help="bytes shown from received messages (default: 128)",
    )
    parser.add_argument("--debug", action="store_true", help="show unexpected exception tracebacks")
    args = parser.parse_args(argv)

    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")
    if args.ping_interval < 0:
        parser.error("--ping-interval must be >= 0")
    if args.ping_timeout <= 0:
        parser.error("--ping-timeout must be > 0")
    if args.once_settle < 0:
        parser.error("--once-settle must be >= 0")
    if args.duration < 0 or args.start_timeout < 0:
        parser.error("duration and start-timeout must be >= 0")
    if args.max_frame_size <= 0 or args.max_message_size <= 0:
        parser.error("frame/message limits must be > 0")

    return args


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    try:
        return asyncio.run(serve(args))
    except KeyboardInterrupt:
        print("\nStopped by user.", flush=True)
        return 130
    except OSError as exc:
        print(f"ERROR: cannot start WebSocket server: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
