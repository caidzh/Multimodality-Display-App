"""Local media extraction plus small, legally redistributable mock assets."""

from __future__ import annotations

from dataclasses import dataclass
import math
from pathlib import Path
import shutil
import struct
import subprocess
import wave
import zlib

from .errors import MediaGenerationError


@dataclass(frozen=True)
class VideoAsset:
    path: Path
    container: str
    codec: str
    width: int
    height: int
    frame_rate: int
    duration_ns: int


@dataclass(frozen=True)
class GeneratedMedia:
    primary: VideoAsset
    prompt: VideoAsset
    image_path: Path
    audio_path: Path
    audio_sample_rate_hz: int
    audio_channels: int
    backend: str


def find_ffmpeg(executable: str = "ffmpeg") -> str | None:
    """Return a system FFmpeg path without downloading or installing anything."""

    return shutil.which(executable)


def _run_ffmpeg(arguments: list[str], *, executable: str = "ffmpeg") -> None:
    ffmpeg = find_ffmpeg(executable)
    if ffmpeg is None:
        raise MediaGenerationError(
            "FFmpeg is not installed; select the stdlib backend for valid Y4M mock video"
        )
    command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin", "-n", *arguments]
    try:
        completed = subprocess.run(command, check=False, capture_output=True, text=True)
    except OSError as exc:
        raise MediaGenerationError(f"could not run FFmpeg: {exc}") from exc
    if completed.returncode != 0:
        detail = completed.stderr.strip() or f"exit status {completed.returncode}"
        raise MediaGenerationError(f"FFmpeg failed: {detail}")


def extract_video_segment(
    source: str | Path,
    output: str | Path,
    *,
    start_seconds: float,
    duration_seconds: float,
    executable: str = "ffmpeg",
) -> Path:
    """Extract a local video interval to H.264 MP4 through system FFmpeg."""

    source_path = Path(source)
    output_path = Path(output)
    if not source_path.is_file():
        raise FileNotFoundError(source_path)
    if output_path.suffix.lower() != ".mp4":
        raise ValueError("video segment output must use an .mp4 extension")
    if start_seconds < 0 or duration_seconds <= 0:
        raise ValueError("segment start must be non-negative and duration must be positive")
    if output_path.exists():
        raise FileExistsError(f"refusing to overwrite existing output: {output_path}")
    output_path.parent.mkdir(parents=True, exist_ok=True)
    _run_ffmpeg(
        [
            "-ss",
            str(start_seconds),
            "-i",
            str(source_path),
            "-t",
            str(duration_seconds),
            "-map",
            "0:v:0",
            "-an",
            "-c:v",
            "libx264",
            "-pix_fmt",
            "yuv420p",
            "-movflags",
            "+faststart",
            str(output_path),
        ],
        executable=executable,
    )
    return output_path


def extract_audio_segment(
    source: str | Path,
    output: str | Path,
    *,
    start_seconds: float,
    duration_seconds: float,
    sample_rate_hz: int = 16_000,
    executable: str = "ffmpeg",
) -> Path:
    """Extract local source audio to portable mono PCM WAV."""

    source_path = Path(source)
    output_path = Path(output)
    if not source_path.is_file():
        raise FileNotFoundError(source_path)
    if output_path.suffix.lower() != ".wav":
        raise ValueError("audio segment output must use a .wav extension")
    if start_seconds < 0 or duration_seconds <= 0 or sample_rate_hz <= 0:
        raise ValueError("invalid audio segment settings")
    if output_path.exists():
        raise FileExistsError(f"refusing to overwrite existing output: {output_path}")
    output_path.parent.mkdir(parents=True, exist_ok=True)
    _run_ffmpeg(
        [
            "-ss",
            str(start_seconds),
            "-i",
            str(source_path),
            "-t",
            str(duration_seconds),
            "-map",
            "0:a:0",
            "-vn",
            "-ac",
            "1",
            "-ar",
            str(sample_rate_hz),
            "-c:a",
            "pcm_s16le",
            str(output_path),
        ],
        executable=executable,
    )
    return output_path


def write_y4m(
    path: str | Path,
    *,
    width: int,
    height: int,
    frame_rate: int,
    duration_ns: int,
    visual_variant: int = 0,
) -> Path:
    """Write a valid, tiny 8-bit YUV420 Y4M stream using stdlib only."""

    if width <= 0 or height <= 0 or width % 2 or height % 2:
        raise ValueError("YUV420 width and height must be positive even integers")
    if frame_rate <= 0 or duration_ns <= 0:
        raise ValueError("frame rate and duration must be positive")
    # FileVideoSource emits a frame for every PTS strictly below duration_ns.
    # Ceiling division keeps the bytes and declared timeline consistent when
    # the duration is not an exact multiple of the frame period.
    frame_count = max(1, (duration_ns * frame_rate + 999_999_999) // 1_000_000_000)
    output = Path(path)
    output.parent.mkdir(parents=True, exist_ok=True)
    header = f"YUV4MPEG2 W{width} H{height} F{frame_rate}:1 Ip A1:1 C420jpeg\n".encode("ascii")
    chroma_width = width // 2
    chroma_height = height // 2
    with output.open("wb") as handle:
        handle.write(header)
        for frame in range(frame_count):
            handle.write(b"FRAME\n")
            phase = (frame * 7 + visual_variant * 41) % 220
            luminance = bytearray(width * height)
            for y in range(height):
                row = y * width
                for x in range(width):
                    checker = 28 if ((x // 16) + (y // 12) + frame // 3) % 2 else 0
                    luminance[row + x] = 16 + ((x * 3 + y * 2 + phase + checker) % 220)
            u_value = 80 + ((frame * 3 + visual_variant * 17) % 96)
            v_value = 80 + ((frame * 5 + visual_variant * 29) % 96)
            handle.write(luminance)
            handle.write(bytes([u_value]) * (chroma_width * chroma_height))
            handle.write(bytes([v_value]) * (chroma_width * chroma_height))
    return output


def _png_chunk(kind: bytes, payload: bytes) -> bytes:
    return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)


def write_png(path: str | Path, *, width: int = 96, height: int = 64) -> Path:
    """Write a valid RGB PNG image without Pillow."""

    if width <= 0 or height <= 0:
        raise ValueError("PNG dimensions must be positive")
    scanlines = bytearray()
    for y in range(height):
        scanlines.append(0)  # PNG filter: None
        for x in range(width):
            inside = width // 4 <= x < width * 3 // 4 and height // 4 <= y < height * 3 // 4
            if inside:
                scanlines.extend((245, 177, 44))
            else:
                scanlines.extend((24 + x * 48 // width, 42 + y * 64 // height, 76))
    signature = b"\x89PNG\r\n\x1a\n"
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    encoded = signature + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", zlib.compress(bytes(scanlines), 9)) + _png_chunk(b"IEND", b"")
    output = Path(path)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(encoded)
    return output


def write_wav(
    path: str | Path,
    *,
    duration_ns: int,
    sample_rate_hz: int = 16_000,
    frequency_hz: float = 523.25,
) -> Path:
    """Write a mono 16-bit PCM synthetic tone with a short fade envelope."""

    if duration_ns <= 0 or sample_rate_hz <= 0 or frequency_hz <= 0:
        raise ValueError("WAV settings must be positive")
    frame_count = max(1, (duration_ns * sample_rate_hz + 999_999_999) // 1_000_000_000)
    output = Path(path)
    output.parent.mkdir(parents=True, exist_ok=True)
    frames = bytearray()
    fade_frames = max(1, min(frame_count // 8, sample_rate_hz // 50))
    for index in range(frame_count):
        fade_in = min(1.0, index / fade_frames)
        fade_out = min(1.0, (frame_count - 1 - index) / fade_frames)
        envelope = max(0.0, min(fade_in, fade_out))
        sample = int(8_000 * envelope * math.sin(2 * math.pi * frequency_hz * index / sample_rate_hz))
        frames.extend(struct.pack("<h", sample))
    with wave.open(str(output), "wb") as stream:
        stream.setnchannels(1)
        stream.setsampwidth(2)
        stream.setframerate(sample_rate_hz)
        stream.writeframes(frames)
    return output


def _write_ffmpeg_video(
    path: Path,
    *,
    width: int,
    height: int,
    frame_rate: int,
    duration_ns: int,
    prompt: bool,
    executable: str,
) -> Path:
    duration_seconds = duration_ns / 1_000_000_000
    source = "testsrc2" if not prompt else "smptebars"
    _run_ffmpeg(
        [
            "-f",
            "lavfi",
            "-i",
            f"{source}=size={width}x{height}:rate={frame_rate}:duration={duration_seconds}",
            "-an",
            "-c:v",
            "libx264",
            "-preset",
            "veryfast",
            "-pix_fmt",
            "yuv420p",
            "-movflags",
            "+faststart",
            str(path),
        ],
        executable=executable,
    )
    return path


def generate_mock_media(
    episode_dir: str | Path,
    *,
    primary_width: int,
    primary_height: int,
    frame_rate: int,
    primary_duration_ns: int,
    prompt_width: int,
    prompt_height: int,
    prompt_duration_ns: int,
    audio_duration_ns: int,
    backend: str = "auto",
    ffmpeg_executable: str = "ffmpeg",
) -> GeneratedMedia:
    """Generate valid mock assets using FFmpeg or the stdlib Y4M fallback.

    ``auto`` prefers H.264 MP4 only when FFmpeg generation succeeds. It cleans
    any partial MP4 before falling back, so file extensions and manifest codec
    declarations always describe the actual bytes.
    """

    normalized_backend = backend.lower()
    if normalized_backend not in {"auto", "ffmpeg", "stdlib"}:
        raise ValueError("backend must be auto, ffmpeg, or stdlib")
    root = Path(episode_dir)
    for relative in ("video", "images", "masks", "prompt_videos", "audio", "metadata"):
        (root / relative).mkdir(parents=True, exist_ok=True)

    selected_backend = normalized_backend
    primary: VideoAsset
    prompt: VideoAsset
    if normalized_backend in {"auto", "ffmpeg"}:
        primary_mp4 = root / "video" / "primary.mp4"
        prompt_mp4 = root / "prompt_videos" / "demonstration.mp4"
        try:
            _write_ffmpeg_video(
                primary_mp4,
                width=primary_width,
                height=primary_height,
                frame_rate=frame_rate,
                duration_ns=primary_duration_ns,
                prompt=False,
                executable=ffmpeg_executable,
            )
            _write_ffmpeg_video(
                prompt_mp4,
                width=prompt_width,
                height=prompt_height,
                frame_rate=frame_rate,
                duration_ns=prompt_duration_ns,
                prompt=True,
                executable=ffmpeg_executable,
            )
            selected_backend = "ffmpeg"
            primary = VideoAsset(primary_mp4, "mp4", "h264", primary_width, primary_height, frame_rate, primary_duration_ns)
            prompt = VideoAsset(prompt_mp4, "mp4", "h264", prompt_width, prompt_height, frame_rate, prompt_duration_ns)
        except MediaGenerationError:
            primary_mp4.unlink(missing_ok=True)
            prompt_mp4.unlink(missing_ok=True)
            if normalized_backend == "ffmpeg":
                raise
            selected_backend = "stdlib"
    if selected_backend == "stdlib":
        primary_y4m = write_y4m(
            root / "video" / "primary.y4m",
            width=primary_width,
            height=primary_height,
            frame_rate=frame_rate,
            duration_ns=primary_duration_ns,
        )
        prompt_y4m = write_y4m(
            root / "prompt_videos" / "demonstration.y4m",
            width=prompt_width,
            height=prompt_height,
            frame_rate=frame_rate,
            duration_ns=prompt_duration_ns,
            visual_variant=1,
        )
        primary = VideoAsset(primary_y4m, "y4m", "rawvideo", primary_width, primary_height, frame_rate, primary_duration_ns)
        prompt = VideoAsset(prompt_y4m, "y4m", "rawvideo", prompt_width, prompt_height, frame_rate, prompt_duration_ns)

    image_path = write_png(root / "images" / "synthetic_target.png")
    sample_rate = 16_000
    audio_path = write_wav(root / "audio" / "synthetic_prompt.wav", duration_ns=audio_duration_ns, sample_rate_hz=sample_rate)
    return GeneratedMedia(primary, prompt, image_path, audio_path, sample_rate, 1, selected_backend)
