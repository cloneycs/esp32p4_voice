#!/usr/bin/env python3
"""Voice assistant WebSocket server.

This module owns the service lifecycle and command-line interface.  The
SenseVoice-specific audio buffering and HTTP logic lives in
``websocket_audio_sensevoice.py``.

The ESP32 connects to this server and sends binary PCM messages (signed
16-bit little-endian, 16 kHz, mono).  Each completed utterance is transcribed
through SenseVoice's ``POST /api/v1/asr`` endpoint.

Start the SenseVoice API first:

    cd D:\\MLprojects\\SenseVoice\\SenseVoice
    python api.py

Then run this server:

    python -m pip install -r tools/requirements-websocket-sensevoice.txt
    python tools/voiceassistant_server.py
"""

from __future__ import annotations

import argparse
import asyncio
import logging
from typing import Optional, Sequence

if __package__:
    from .websocket_audio_receiver import WebSocketAudioReceiver
    from .websocket_audio_sensevoice import LANGUAGES, WebSocketAudioSenseVoice
else:
    from websocket_audio_receiver import WebSocketAudioReceiver
    from websocket_audio_sensevoice import LANGUAGES, WebSocketAudioSenseVoice


LOGGER = logging.getLogger("voiceassistant_server")


def _parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Receive PCM audio from the ESP32 over WebSocket and transcribe "
            "each utterance with SenseVoice."
        )
    )
    parser.add_argument("--host", default="0.0.0.0", help="listen address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8765, help="listen port (default: 8765)")
    parser.add_argument("--path", default="/", help="WebSocket request path (default: /)")
    parser.add_argument(
        "--api-url",
        default="http://127.0.0.1:50000/api/v1/asr",
        help="SenseVoice ASR endpoint, or its server base URL",
    )
    parser.add_argument(
        "--language",
        choices=LANGUAGES,
        default="auto",
        help="recognition language (default: auto)",
    )
    parser.add_argument(
        "--sample-rate", type=int, default=16000, help="PCM sample rate in Hz (default: 16000)"
    )
    parser.add_argument(
        "--channels", type=int, default=1, help="PCM channel count (default: 1)"
    )
    parser.add_argument(
        "--idle-timeout",
        type=float,
        default=0.8,
        metavar="SECONDS",
        help="receive gap that ends an utterance (default: 0.8)",
    )
    parser.add_argument(
        "--max-utterance-seconds",
        type=float,
        default=25.0,
        metavar="SECONDS",
        help="force a split for continuous speech after this duration (default: 25)",
    )
    parser.add_argument(
        "--min-utterance-seconds",
        type=float,
        default=0.2,
        metavar="SECONDS",
        help="discard shorter silence-terminated fragments (default: 0.2)",
    )
    parser.add_argument(
        "--max-pending",
        type=int,
        default=4,
        help="number of waiting recognition requests before dropping the oldest (default: 4)",
    )
    parser.add_argument(
        "--request-timeout",
        type=float,
        default=60.0,
        metavar="SECONDS",
        help="SenseVoice HTTP request timeout (default: 60)",
    )
    parser.add_argument("--verbose", action="store_true", help="enable debug logging")
    args = parser.parse_args(argv)

    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")
    if args.path and not args.path.startswith("/"):
        parser.error("--path must start with '/'")
    if args.sample_rate <= 0:
        parser.error("--sample-rate must be greater than zero")
    if args.channels <= 0:
        parser.error("--channels must be greater than zero")
    if args.idle_timeout <= 0:
        parser.error("--idle-timeout must be greater than zero")
    if args.max_utterance_seconds <= 0:
        parser.error("--max-utterance-seconds must be greater than zero")
    if args.min_utterance_seconds < 0:
        parser.error("--min-utterance-seconds cannot be negative")
    if args.min_utterance_seconds > args.max_utterance_seconds:
        parser.error("--min-utterance-seconds cannot exceed --max-utterance-seconds")
    if args.max_pending <= 0:
        parser.error("--max-pending must be greater than zero")
    if args.request_timeout <= 0:
        parser.error("--request-timeout must be greater than zero")
    try:
        args.api_url = WebSocketAudioSenseVoice.normalize_api_url(args.api_url)
    except ValueError as exc:
        parser.error(str(exc))
    return args


async def _run(args: argparse.Namespace) -> None:
    assistant = WebSocketAudioSenseVoice(
        args.api_url,
        request_timeout=args.request_timeout,
        sample_rate=args.sample_rate,
        channels=args.channels,
        language=args.language,
        idle_timeout=args.idle_timeout,
        max_utterance_seconds=args.max_utterance_seconds,
        min_utterance_seconds=args.min_utterance_seconds,
        max_pending=args.max_pending,
    )
    assistant.start()
    receiver = WebSocketAudioReceiver(args.host, args.port, assistant.add_audio, path=args.path)

    try:
        await receiver.run_forever()
    finally:
        receiver.stop()
        for connection in list(receiver._connections):
            try:
                await connection.close(1001, "server shutting down")
            except Exception:
                LOGGER.debug("Could not close WebSocket connection cleanly", exc_info=True)
        await assistant.close()
        LOGGER.info(
            "Stopped: audio_bytes=%d utterances=%d succeeded=%d failed=%d "
            "dropped_short=%d dropped_backlog=%d",
            assistant.accepted_bytes,
            assistant.submitted_utterances,
            assistant.transcribed_utterances,
            assistant.failed_utterances,
            assistant.short_fragments_dropped,
            assistant.backlog_utterances_dropped,
        )


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = _parse_args(argv)
    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)-5s %(message)s",
    )
    logging.getLogger("websockets").setLevel(logging.WARNING)
    LOGGER.info("Using SenseVoice API at %s", args.api_url)
    try:
        asyncio.run(_run(args))
    except KeyboardInterrupt:
        print("\nStopped by user.")
        return 130
    except (OSError, RuntimeError, ValueError) as exc:
        LOGGER.error("%s", exc)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
