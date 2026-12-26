#!/usr/bin/env python3
"""Command-line entry point for receiving and playing WebSocket audio.

The implementation is split by responsibility:

* ``websocket_audio_receiver.py`` contains ``WebSocketAudioReceiver``.
* ``audio_player.py`` contains ``AudioPlayer``.

This module only parses arguments, connects the two objects, and runs the
service.  The ESP32 firmware in this project sends binary PCM (signed 16-bit
little-endian, 16 kHz, mono) to port 8765.

Example:

    python -m pip install -r tools/requirements-websocket-audio.txt
    python tools/websocket_audio_player.py
"""

from __future__ import annotations

import argparse
import asyncio
import logging
from typing import Optional, Sequence

if __package__:
    from .audio_player import AudioPlayer
    from .websocket_audio_receiver import WebSocketAudioReceiver
else:
    from audio_player import AudioPlayer
    from websocket_audio_receiver import WebSocketAudioReceiver


LOGGER = logging.getLogger("websocket_audio")


def _parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Listen for WebSocket audio from the ESP32 and play it automatically. "
            "Raw binary messages default to PCM s16le, 16 kHz, mono."
        )
    )
    parser.add_argument("--host", default="0.0.0.0", help="listen address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8765, help="listen port (default: 8765)")
    parser.add_argument("--path", default="/", help="WebSocket request path (default: /)")
    parser.add_argument(
        "--sample-rate",
        type=int,
        default=16000,
        help="raw PCM sample rate in Hz (default: 16000)",
    )
    parser.add_argument(
        "--channels",
        type=int,
        default=1,
        help="raw PCM channel count (default: 1)",
    )
    parser.add_argument(
        "--queue-size",
        type=int,
        default=32,
        help="maximum queued audio messages before dropping the oldest (default: 32)",
    )
    parser.add_argument(
        "--device",
        type=int,
        default=None,
        help="output device index from python -m sounddevice (default: system output)",
    )
    parser.add_argument("--verbose", action="store_true", help="enable debug logging")
    args = parser.parse_args(argv)

    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")
    if args.sample_rate <= 0:
        parser.error("--sample-rate must be greater than zero")
    if args.channels <= 0:
        parser.error("--channels must be greater than zero")
    if args.queue_size <= 0:
        parser.error("--queue-size must be greater than zero")
    if args.path and not args.path.startswith("/"):
        parser.error("--path must start with '/'")
    return args


async def _run(args: argparse.Namespace) -> None:
    player = AudioPlayer(
        sample_rate=args.sample_rate,
        channels=args.channels,
        queue_size=args.queue_size,
        device=args.device,
    )
    player.start()
    receiver = WebSocketAudioReceiver(
        args.host,
        args.port,
        player.enqueue,
        path=args.path,
    )
    try:
        await receiver.run_forever()
    finally:
        receiver.stop()
        for connection in list(receiver._connections):
            await connection.close(1001, "server shutting down")
        player.close()
        LOGGER.info(
            "Stopped: messages=%d bytes=%d invalid=%d dropped_chunks=%d dropped_bytes=%d",
            receiver.received_messages,
            receiver.received_bytes,
            receiver.invalid_messages,
            player.dropped_chunks,
            player.dropped_bytes,
        )


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = _parse_args(argv)
    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)-5s %(message)s",
    )
    logging.getLogger("websockets").setLevel(logging.WARNING)
    try:
        asyncio.run(_run(args))
    except KeyboardInterrupt:
        print("\nStopped by user.")
        return 130
    except (OSError, RuntimeError) as exc:
        LOGGER.error("%s", exc)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
