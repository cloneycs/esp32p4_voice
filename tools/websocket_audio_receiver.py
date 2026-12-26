"""WebSocket transport for receiving binary audio messages."""

from __future__ import annotations

import asyncio
import inspect
import logging
from typing import Any, Awaitable, Callable, Optional, Union
from urllib.parse import urlsplit

from websockets.asyncio.server import ServerConnection, serve


LOGGER = logging.getLogger("websocket_audio.receiver")
AudioCallback = Callable[[bytes], Union[None, Awaitable[None]]]


class WebSocketAudioReceiver:
    """Receive binary audio messages and forward them to a callback.

    This class has no knowledge of audio devices.  The callback may be a
    regular function or an async function; passing ``AudioPlayer.enqueue``
    connects reception to automatic playback.
    """

    def __init__(
        self,
        host: str,
        port: int,
        on_audio: AudioCallback,
        *,
        path: str = "/",
        max_message_size: int = 16 * 1024 * 1024,
        ping_interval: Optional[float] = 20.0,
        ping_timeout: Optional[float] = 20.0,
        logger: Optional[logging.Logger] = None,
    ) -> None:
        if not 0 <= port <= 65535:
            raise ValueError("port must be between 0 and 65535")
        if not callable(on_audio):
            raise TypeError("on_audio must be callable")
        if max_message_size <= 0:
            raise ValueError("max_message_size must be greater than zero")

        self.host = host
        self.port = port
        self.path = path or "/"
        self._on_audio = on_audio
        self._max_message_size = max_message_size
        self._ping_interval = ping_interval
        self._ping_timeout = ping_timeout
        self._logger = logger or LOGGER
        self._stop_event = asyncio.Event()
        self._server: Optional[Any] = None
        self._connections: set[ServerConnection] = set()
        self.received_messages = 0
        self.received_bytes = 0
        self.invalid_messages = 0

    async def run_forever(self) -> None:
        """Listen for connections until :meth:`stop` is called or cancelled."""
        self._stop_event = asyncio.Event()
        async with serve(
            self._handle_connection,
            self.host,
            self.port,
            ping_interval=self._ping_interval,
            ping_timeout=self._ping_timeout,
            max_size=self._max_message_size,
            compression=None,
        ) as server:
            self._server = server
            addresses = ", ".join(
                f"ws://{sock.getsockname()[0]}:{sock.getsockname()[1]}{self.path}"
                for sock in (server.sockets or [])
                if sock.family.name in ("AF_INET", "AF_INET6")
            )
            self._logger.info("WebSocket audio server listening on %s", addresses or self.host)
            await self._stop_event.wait()
        self._server = None

    def stop(self) -> None:
        """Ask :meth:`run_forever` to shut down."""
        self._stop_event.set()

    async def _handle_connection(self, connection: ServerConnection) -> None:
        request = getattr(connection, "request", None)
        request_path = urlsplit(getattr(request, "path", "/")).path or "/"
        if request_path != self.path:
            await connection.close(1008, "unexpected WebSocket path")
            self._logger.warning(
                "Rejected WebSocket connection with path %r (expected %r)",
                request_path,
                self.path,
            )
            return

        remote = self._remote_name(connection)
        self._connections.add(connection)
        self._logger.info("ESP32 connected from %s", remote)
        try:
            async for message in connection:
                if isinstance(message, str):
                    self._logger.info("Ignored text message from %s: %.200s", remote, message)
                    continue

                self.received_messages += 1
                self.received_bytes += len(message)
                try:
                    result = self._on_audio(message)
                    if inspect.isawaitable(result):
                        await result
                except Exception as exc:
                    self.invalid_messages += 1
                    self._logger.error(
                        "Could not enqueue audio from %s: %s",
                        remote,
                        exc,
                    )
        finally:
            self._connections.discard(connection)
            self._logger.info("ESP32 disconnected: %s", remote)

    @staticmethod
    def _remote_name(connection: ServerConnection) -> str:
        peer = connection.remote_address
        if isinstance(peer, tuple) and len(peer) >= 2:
            return f"{peer[0]}:{peer[1]}"
        return str(peer)
