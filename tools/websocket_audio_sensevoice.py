"""SenseVoice transcription for streaming WebSocket PCM audio.

This module contains the reusable :class:`WebSocketAudioSenseVoice` class.
Transport ownership, command-line handling, and service lifecycle belong to
``voiceassistant_server.py``.
"""

from __future__ import annotations

import asyncio
import json
import logging
import time
import uuid
import wave
from dataclasses import dataclass
from io import BytesIO
from typing import Any, Callable, Mapping, Optional
from urllib.error import HTTPError, URLError
from urllib.parse import urlsplit, urlunsplit
from urllib.request import Request, urlopen


LANGUAGES = ("auto", "zh", "en", "yue", "ja", "ko", "nospeech")
LOGGER = logging.getLogger("websocket_audio_sensevoice")


class WebSocketAudioSenseVoice:
    """Buffer PCM messages, split utterances, and send them to SenseVoice.

    ``add_audio`` is synchronous and cheap, so it can be passed directly to
    ``WebSocketAudioReceiver``.  HTTP requests run in a background worker and
    use ``asyncio.to_thread`` so network or inference latency does not stop
    WebSocket message reception.
    """

    @dataclass(frozen=True)
    class Transcription:
        """Text fields returned by the SenseVoice API."""

        text: str
        clean_text: str
        raw_text: str
        payload: Mapping[str, Any]

    class SenseVoiceApiError(RuntimeError):
        """Raised when the SenseVoice HTTP API cannot transcribe an utterance."""

    @dataclass(frozen=True)
    class _Utterance:
        sequence: int
        pcm: bytes
        sample_rate: int
        channels: int
        duration_seconds: float
        reason: str

    def __init__(
        self,
        api_url: str,
        *,
        request_timeout: float = 60.0,
        sample_rate: int = 16000,
        channels: int = 1,
        language: str = "auto",
        idle_timeout: float = 0.8,
        max_utterance_seconds: float = 25.0,
        min_utterance_seconds: float = 0.2,
        max_pending: int = 4,
        on_result: Optional[Callable[[Transcription], None]] = None,
    ) -> None:
        if request_timeout <= 0:
            raise ValueError("request_timeout must be greater than zero")
        if sample_rate <= 0:
            raise ValueError("sample_rate must be greater than zero")
        if channels <= 0:
            raise ValueError("channels must be greater than zero")
        if language not in LANGUAGES:
            raise ValueError(f"unsupported language {language!r}")
        if idle_timeout <= 0:
            raise ValueError("idle_timeout must be greater than zero")
        if min_utterance_seconds < 0:
            raise ValueError("min_utterance_seconds cannot be negative")
        if max_utterance_seconds <= 0:
            raise ValueError("max_utterance_seconds must be greater than zero")
        if min_utterance_seconds > max_utterance_seconds:
            raise ValueError("minimum utterance duration exceeds maximum duration")
        if max_pending <= 0:
            raise ValueError("max_pending must be greater than zero")

        self.api_url = self.normalize_api_url(api_url)
        self.request_timeout = request_timeout
        self.sample_rate = sample_rate
        self.channels = channels
        self.language = language
        self.idle_timeout = idle_timeout
        self.max_utterance_seconds = max_utterance_seconds
        self.min_utterance_seconds = min_utterance_seconds
        self.on_result = on_result

        self._frame_size = 2 * channels
        self._max_bytes = max(
            self._frame_size,
            int(sample_rate * max_utterance_seconds) * self._frame_size,
        )
        self._min_bytes = int(sample_rate * min_utterance_seconds) * self._frame_size
        self._pcm = bytearray()
        self._started = False
        self._closed = False
        self._next_sequence = 0
        self._idle_generation = 0
        self._idle_task: Optional[asyncio.Task[None]] = None
        self._queue: asyncio.Queue[Optional[WebSocketAudioSenseVoice._Utterance]] = (
            asyncio.Queue(maxsize=max_pending)
        )
        self._worker_task: Optional[asyncio.Task[None]] = None

        self.accepted_bytes = 0
        self.submitted_utterances = 0
        self.transcribed_utterances = 0
        self.failed_utterances = 0
        self.short_fragments_dropped = 0
        self.backlog_utterances_dropped = 0

    @staticmethod
    def normalize_api_url(value: str) -> str:
        """Accept either a server base URL or the complete ASR endpoint URL."""
        parts = urlsplit(value.strip())
        if parts.scheme not in ("http", "https") or not parts.netloc:
            raise ValueError("API URL must start with http:// or https://")

        path = parts.path.rstrip("/")
        if not path:
            path = "/api/v1/asr"
        return urlunsplit((parts.scheme, parts.netloc, path, parts.query, parts.fragment))

    def start(self) -> None:
        """Start the background recognition worker."""
        if self._closed:
            raise RuntimeError("assistant is closed")
        if self._started:
            return
        self._started = True
        self._worker_task = asyncio.create_task(
            self._recognition_worker(), name="sensevoice-recognition"
        )

    def add_audio(self, pcm: bytes) -> None:
        """Add one binary WebSocket PCM message to the current utterance."""
        if self._closed:
            raise RuntimeError("assistant is closed")
        if not self._started:
            self.start()
        if not pcm:
            return

        self._pcm.extend(pcm)
        self.accepted_bytes += len(pcm)

        while len(self._pcm) >= self._max_bytes:
            chunk = bytes(self._pcm[: self._max_bytes])
            del self._pcm[: self._max_bytes]
            self._enqueue_utterance(chunk, "max-duration")

        if self._pcm:
            self._reset_idle_timer()
        else:
            self._cancel_idle_timer()

    async def close(self, *, flush: bool = True) -> None:
        """Flush the last utterance, wait for requests, and stop the worker."""
        if self._closed:
            return
        self._closed = True
        self._cancel_idle_timer()
        if flush:
            self._flush_pending("shutdown")
        else:
            self._pcm.clear()

        if not self._started:
            return
        await self._queue.join()
        self._queue.put_nowait(None)
        if self._worker_task is not None:
            await self._worker_task

    def _reset_idle_timer(self) -> None:
        self._cancel_idle_timer()
        self._idle_generation += 1
        generation = self._idle_generation
        self._idle_task = asyncio.create_task(
            self._flush_after_idle(generation), name="sensevoice-idle-flush"
        )

    def _cancel_idle_timer(self) -> None:
        task = self._idle_task
        self._idle_task = None
        if task is not None and task is not asyncio.current_task():
            task.cancel()

    async def _flush_after_idle(self, generation: int) -> None:
        try:
            await asyncio.sleep(self.idle_timeout)
        except asyncio.CancelledError:
            return

        if self._closed or generation != self._idle_generation:
            return
        self._idle_task = None
        self._flush_pending("silence")

    def _flush_pending(self, reason: str) -> None:
        if not self._pcm:
            return
        pcm = bytes(self._pcm)
        self._pcm.clear()
        usable = len(pcm) - (len(pcm) % self._frame_size)
        if usable < len(pcm):
            LOGGER.debug(
                "Discarding %d trailing byte(s) of an incomplete PCM frame",
                len(pcm) - usable,
            )
        if usable > 0:
            self._enqueue_utterance(pcm[:usable], reason)

    def _enqueue_utterance(self, pcm: bytes, reason: str) -> None:
        sequence = self._next_sequence
        self._next_sequence += 1
        if reason == "silence" and len(pcm) < self._min_bytes:
            self.short_fragments_dropped += 1
            LOGGER.debug(
                "Discarding short utterance #%d: %.3f seconds",
                sequence,
                len(pcm) / (self.sample_rate * self._frame_size),
            )
            return

        utterance = self._Utterance(
            sequence=sequence,
            pcm=pcm,
            sample_rate=self.sample_rate,
            channels=self.channels,
            duration_seconds=len(pcm) / (self.sample_rate * self._frame_size),
            reason=reason,
        )
        try:
            self._queue.put_nowait(utterance)
        except asyncio.QueueFull:
            discarded = self._queue.get_nowait()
            self._queue.task_done()
            if discarded is not None:
                self.backlog_utterances_dropped += 1
                LOGGER.warning(
                    "Recognition backlog is full; dropped oldest utterance #%d",
                    discarded.sequence,
                )
            self._queue.put_nowait(utterance)
        self.submitted_utterances += 1

    async def _recognition_worker(self) -> None:
        while True:
            utterance = await self._queue.get()
            if utterance is None:
                self._queue.task_done()
                return

            started = time.monotonic()
            LOGGER.debug(
                "Transcribing utterance #%d: %.2fs, %d bytes (%s)",
                utterance.sequence,
                utterance.duration_seconds,
                len(utterance.pcm),
                utterance.reason,
            )
            try:
                transcription = await asyncio.to_thread(
                    self._recognize, utterance
                )
            except Exception as exc:
                self.failed_utterances += 1
                LOGGER.error(
                    "Utterance #%d recognition failed: %s",
                    utterance.sequence,
                    exc,
                )
            else:
                self.transcribed_utterances += 1
                elapsed = time.monotonic() - started
                current = transcription.text.replace("\r", " ").replace("\n", " ")
                LOGGER.info(
                    "Utterance #%d [%.2fs audio, %.2fs request]: %s",
                    utterance.sequence,
                    utterance.duration_seconds,
                    elapsed,
                    current or "<empty>",
                )
                if self.on_result is not None:
                    try:
                        self.on_result(transcription)
                    except Exception:
                        LOGGER.exception("on_result callback failed")
            finally:
                self._queue.task_done()

    def _recognize(self, utterance: _Utterance) -> Transcription:
        wav = self._pcm_to_wav(
            utterance.pcm, utterance.sample_rate, utterance.channels
        )
        boundary = f"----websocket-audio-{uuid.uuid4().hex}"
        body = self._multipart_body(boundary, wav)
        request = Request(
            self.api_url,
            data=body,
            method="POST",
            headers={
                "Accept": "application/json",
                "Content-Type": f"multipart/form-data; boundary={boundary}",
                "Content-Length": str(len(body)),
            },
        )

        try:
            with urlopen(request, timeout=self.request_timeout) as response:
                response_body = response.read()
        except HTTPError as exc:
            detail = exc.read(2048).decode("utf-8", errors="replace").strip()
            suffix = f": {detail}" if detail else ""
            raise self.SenseVoiceApiError(
                f"SenseVoice returned HTTP {exc.code}{suffix}"
            ) from exc
        except (URLError, OSError) as exc:
            reason = getattr(exc, "reason", exc)
            raise self.SenseVoiceApiError(
                f"could not reach SenseVoice at {self.api_url}: {reason}"
            ) from exc

        try:
            payload = json.loads(response_body)
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            preview = response_body[:300].decode("utf-8", errors="replace")
            raise self.SenseVoiceApiError(
                f"SenseVoice returned invalid JSON: {preview!r}"
            ) from exc

        if not isinstance(payload, dict):
            raise self.SenseVoiceApiError(
                "SenseVoice JSON response must be an object"
            )
        return self._transcription_from_payload(payload)

    @staticmethod
    def _pcm_to_wav(pcm: bytes, sample_rate: int, channels: int) -> bytes:
        frame_size = 2 * channels
        usable = len(pcm) - (len(pcm) % frame_size)
        if usable <= 0:
            raise ValueError("PCM data does not contain a complete 16-bit frame")

        output = BytesIO()
        with wave.open(output, "wb") as wav_file:
            wav_file.setnchannels(channels)
            wav_file.setsampwidth(2)
            wav_file.setframerate(sample_rate)
            wav_file.writeframes(pcm[:usable])
        return output.getvalue()

    def _multipart_body(self, boundary: str, wav: bytes) -> bytes:
        marker = boundary.encode("ascii")
        parts = [
            b"--" + marker + b"\r\n",
            b'Content-Disposition: form-data; name="files"; filename="utterance.wav"\r\n',
            b"Content-Type: audio/wav\r\n\r\n",
            wav,
            b"\r\n--" + marker + b"\r\n",
            b'Content-Disposition: form-data; name="lang"\r\n\r\n',
            self.language.encode("ascii"),
            b"\r\n--" + marker + b"--\r\n",
        ]
        return b"".join(parts)

    def _transcription_from_payload(
        self, payload: Mapping[str, Any]
    ) -> Transcription:
        result = payload.get("result")
        if isinstance(result, list):
            item = result[0] if result else {}
        elif isinstance(result, dict):
            item = result
        else:
            item = {}

        if not isinstance(item, Mapping):
            raise self.SenseVoiceApiError(
                "SenseVoice result item must be an object"
            )

        def text_field(name: str) -> str:
            value = item.get(name, "")
            return value if isinstance(value, str) else str(value)

        text = text_field("text")
        clean_text = text_field("clean_text") or text
        raw_text = text_field("raw_text") or clean_text
        return self.Transcription(
            text=text or clean_text or raw_text,
            clean_text=clean_text,
            raw_text=raw_text,
            payload=payload,
        )
