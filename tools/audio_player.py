"""Threaded PCM audio playback for WebSocket audio tools."""

from __future__ import annotations

import io
import logging
import queue
import threading
import wave
from dataclasses import dataclass
from typing import Any, Callable, Optional


LOGGER = logging.getLogger("websocket_audio.player")


@dataclass(frozen=True)
class _AudioChunk:
    pcm: bytes
    sample_rate: int
    channels: int

    @property
    def format(self) -> tuple[int, int]:
        return self.sample_rate, self.channels


class AudioPlayer:
    """Thread-safe streaming player for 16-bit PCM audio.

    Incoming chunks are put on a bounded queue.  A dedicated worker thread
    writes them to the output device in order, so network reads do not wait
    for playback.  If the queue fills up, the oldest chunk is discarded to
    keep latency bounded instead of playing an ever-growing backlog.

    Raw chunks use the sample rate and channel count passed to the
    constructor.  Complete 16-bit PCM WAV messages are detected automatically
    and may use a different sample rate or channel count.
    """

    def __init__(
        self,
        sample_rate: int = 16000,
        channels: int = 1,
        *,
        queue_size: int = 32,
        device: Optional[int] = None,
        stream_factory: Optional[Callable[..., Any]] = None,
        logger: Optional[logging.Logger] = None,
    ) -> None:
        if sample_rate <= 0:
            raise ValueError("sample_rate must be greater than zero")
        if channels <= 0:
            raise ValueError("channels must be greater than zero")
        if queue_size <= 0:
            raise ValueError("queue_size must be greater than zero")

        self.sample_rate = sample_rate
        self.channels = channels
        self.queue_size = queue_size
        self.device = device
        self._stream_factory = stream_factory
        self._logger = logger or LOGGER

        self._queue: queue.Queue[_AudioChunk] = queue.Queue(maxsize=queue_size)
        self._stop_requested = threading.Event()
        self._failed = threading.Event()
        self._state_lock = threading.Lock()
        self._thread: Optional[threading.Thread] = None
        self._stream: Any = None
        self._stream_format: Optional[tuple[int, int]] = None
        self._running = False
        self._dropped_chunks = 0
        self._dropped_bytes = 0
        self._error: Optional[BaseException] = None

    @property
    def dropped_chunks(self) -> int:
        """Number of oldest queued chunks dropped because playback lagged."""
        with self._state_lock:
            return self._dropped_chunks

    @property
    def dropped_bytes(self) -> int:
        """Number of incomplete PCM frames or dropped queued bytes."""
        with self._state_lock:
            return self._dropped_bytes

    @property
    def error(self) -> Optional[BaseException]:
        """Last playback error, or ``None`` if playback has not failed."""
        with self._state_lock:
            return self._error

    @property
    def is_running(self) -> bool:
        thread = self._thread
        return (
            self._running
            and not self._failed.is_set()
            and thread is not None
            and thread.is_alive()
        )

    def start(self) -> None:
        """Open the audio device and start the playback worker."""
        with self._state_lock:
            if self._running:
                return
            self._stop_requested.clear()
            self._failed.clear()
            self._error = None
            self._dropped_chunks = 0
            self._dropped_bytes = 0
            self._queue = queue.Queue(maxsize=self.queue_size)
            self._stream_format = None

        factory = self._stream_factory
        if factory is None:
            try:
                import sounddevice  # type: ignore[import-not-found]
            except (ImportError, OSError) as exc:
                raise RuntimeError(
                    "Audio playback requires the 'sounddevice' package and a "
                    "working PortAudio library. Install tools/requirements-"
                    "websocket-audio.txt first."
                ) from exc
            factory = sounddevice.RawOutputStream
            self._stream_factory = factory

        try:
            self._open_stream((self.sample_rate, self.channels))
            thread = threading.Thread(
                target=self._playback_worker,
                name="websocket-audio-player",
                daemon=True,
            )
            thread.start()
        except Exception:
            self._close_stream()
            raise

        with self._state_lock:
            self._thread = thread
            self._running = True

    def enqueue(self, audio: bytes) -> None:
        """Queue one binary message for automatic playback."""
        chunk = self._decode_audio(bytes(audio))
        if chunk is None:
            return

        with self._state_lock:
            if not self._running or self._stop_requested.is_set():
                raise RuntimeError("audio player is not running")
            if self._failed.is_set():
                raise RuntimeError(f"audio playback failed: {self._error}")

            try:
                self._queue.put_nowait(chunk)
            except queue.Full:
                try:
                    discarded = self._queue.get_nowait()
                    self._queue.task_done()
                except queue.Empty:
                    discarded = None
                if discarded is not None:
                    self._dropped_chunks += 1
                    self._dropped_bytes += len(discarded.pcm)
                self._queue.put_nowait(chunk)

    def close(self) -> None:
        """Stop playback and release the audio device.

        Pending audio is intentionally discarded.  This method is idempotent.
        """
        with self._state_lock:
            if not self._running and self._thread is None:
                return
            self._running = False
            self._stop_requested.set()
            stream = self._stream
            thread = self._thread

        if stream is not None:
            try:
                # ``abort`` is used instead of ``stop`` so queued device buffers
                # are discarded and a blocked ``write`` returns promptly.
                stream.abort()
            except Exception:
                pass

        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=3.0)
            if thread.is_alive():
                self._logger.warning("Audio playback worker did not stop within 3 seconds")

        self._close_stream()
        with self._state_lock:
            self._thread = None

    def _decode_audio(self, data: bytes) -> Optional[_AudioChunk]:
        if not data:
            return None

        if data.startswith(b"RIFF") and data[8:12] == b"WAVE":
            try:
                with wave.open(io.BytesIO(data), "rb") as wav_file:
                    channels = wav_file.getnchannels()
                    sample_width = wav_file.getsampwidth()
                    sample_rate = wav_file.getframerate()
                    compression = wav_file.getcomptype()
                    pcm = wav_file.readframes(wav_file.getnframes())
            except (wave.Error, EOFError) as exc:
                raise ValueError(f"invalid WAV audio message: {exc}") from exc

            if compression != "NONE" or sample_width != 2:
                raise ValueError(
                    "only uncompressed 16-bit PCM WAV audio is supported "
                    f"(compression={compression}, sample_width={sample_width})"
                )
            if channels <= 0 or sample_rate <= 0:
                raise ValueError("WAV audio has an invalid sample rate or channel count")
            if not pcm:
                return None
            return _AudioChunk(pcm, sample_rate, channels)

        frame_size = self.channels * 2
        usable_size = len(data) - (len(data) % frame_size)
        if usable_size != len(data):
            with self._state_lock:
                self._dropped_bytes += len(data) - usable_size
            self._logger.debug(
                "Ignored %d trailing byte(s) of an incomplete PCM frame",
                len(data) - usable_size,
            )
        if usable_size == 0:
            return None
        return _AudioChunk(data[:usable_size], self.sample_rate, self.channels)

    def _open_stream(self, audio_format: tuple[int, int]) -> None:
        if self._stream is not None:
            self._close_stream()

        sample_rate, channels = audio_format
        factory = self._stream_factory
        if factory is None:
            raise RuntimeError("audio stream factory is not configured")

        kwargs: dict[str, Any] = {
            "samplerate": sample_rate,
            "channels": channels,
            "dtype": "int16",
            "blocksize": 0,
        }
        if self.device is not None:
            kwargs["device"] = self.device
        stream = factory(**kwargs)
        stream.start()
        self._stream = stream
        self._stream_format = audio_format

    def _close_stream(self) -> None:
        stream = self._stream
        self._stream = None
        self._stream_format = None
        if stream is None:
            return
        try:
            stream.stop()
        except Exception:
            pass
        try:
            stream.close()
        except Exception:
            pass

    def _playback_worker(self) -> None:
        while not self._stop_requested.is_set():
            try:
                chunk = self._queue.get(timeout=0.1)
            except queue.Empty:
                continue

            try:
                if chunk.format != self._stream_format:
                    self._open_stream(chunk.format)
                    self._logger.info(
                        "Audio format changed to %d Hz, %d channel(s)",
                        chunk.sample_rate,
                        chunk.channels,
                    )
                self._stream.write(chunk.pcm)
            except Exception as exc:
                if not self._stop_requested.is_set():
                    with self._state_lock:
                        self._error = exc
                    self._failed.set()
                    self._logger.exception("Audio playback failed")
                break
            finally:
                self._queue.task_done()
