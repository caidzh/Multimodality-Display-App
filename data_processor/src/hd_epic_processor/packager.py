"""Package synthetic or adapted data into a self-contained v1 episode."""

from __future__ import annotations

from dataclasses import asdict, dataclass
import json
from pathlib import Path
import tempfile
from typing import Any, Mapping

from .constants import INPUT_TYPES, SCHEMA_VERSION, InputType
from .media import GeneratedMedia, generate_mock_media
from .validator import ValidationReport, validate_episode


@dataclass(frozen=True)
class MockEpisodeConfig:
    """Small defaults intended for CPU-only tests and source control hygiene."""

    episode_id: str = "synthetic_kitchen_replay_001"
    primary_width: int = 160
    primary_height: int = 90
    frame_rate: int = 10
    duration_ns: int = 3_000_000_000
    prompt_width: int = 96
    prompt_height: int = 54
    prompt_duration_ns: int = 1_000_000_000
    audio_duration_ns: int = 800_000_000

    def validate(self) -> None:
        dimensions = (self.primary_width, self.primary_height, self.prompt_width, self.prompt_height)
        if any(value <= 0 or value % 2 for value in dimensions):
            raise ValueError("mock YUV420 video dimensions must be positive even integers")
        if self.frame_rate <= 0:
            raise ValueError("frame_rate must be positive")
        if self.duration_ns < 2_500_000_000:
            raise ValueError("mock duration must be at least 2.5 seconds to contain all events")
        if not 0 < self.prompt_duration_ns <= self.duration_ns - 1_250_000_000:
            raise ValueError("prompt duration must fit from its event start within the primary video")
        if not 0 < self.audio_duration_ns <= self.duration_ns - 500_000_000:
            raise ValueError("audio duration must fit from its event start within the primary video")


def _relative(root: Path, path: Path) -> str:
    return path.relative_to(root).as_posix()


def _event(
    sequence: int,
    event_type: InputType,
    role: str,
    source_pts_ns: int,
    duration_ns: int,
    payload: Mapping[str, Any],
    *,
    priority: int = 1,
) -> dict[str, Any]:
    event_id = f"event-{sequence:06d}"
    return {
        "schema_version": SCHEMA_VERSION,
        "event_id": event_id,
        "trace_id": f"synthetic-experiment-01-{event_id}",
        "type": event_type.value,
        "role": role,
        "source_pts_ns": source_pts_ns,
        "duration_ns": duration_ns,
        "priority": priority,
        "payload": dict(payload),
    }


def _build_timeline(root: Path, media: GeneratedMedia, config: MockEpisodeConfig) -> list[dict[str, Any]]:
    events = [
        _event(
            1,
            InputType.PRIMARY_VIDEO,
            "egocentric_camera_input",
            0,
            config.duration_ns,
            {"asset_path": _relative(root, media.primary.path), "media_role": "egocentric_camera_input"},
            priority=0,
        ),
        _event(
            2,
            InputType.TEXT,
            "instruction",
            250_000_000,
            1_750_000_000,
            {
                "text": "Synthetic demo: place the highlighted item in the target area.",
                "presentation": "both",
                "synthetic": True,
            },
            priority=2,
        ),
        _event(
            3,
            InputType.ANNOTATION,
            "target_bbox",
            400_000_000,
            1_400_000_000,
            {
                "primitive": "bbox",
                "coordinate_space": "video_uv",
                "geometry": [0.22, 0.28, 0.55, 0.72],
                "label": "synthetic target",
                "synthetic": True,
            },
            priority=2,
        ),
        _event(
            4,
            InputType.AUDIO,
            "prerecorded_tts_prompt",
            500_000_000,
            config.audio_duration_ns,
            {
                "path": _relative(root, media.audio_path),
                "codec": "pcm_s16le",
                "sample_rate_hz": media.audio_sample_rate_hz,
                "channels": media.audio_channels,
                "synthetic": True,
            },
            priority=2,
        ),
        _event(
            5,
            InputType.ANNOTATION,
            "gaze_point",
            700_000_000,
            1_000_000_000,
            {
                "primitive": "point",
                "coordinate_space": "video_uv",
                "geometry": [0.63, 0.44],
                "label": "synthetic gaze point",
                "synthetic": True,
            },
            priority=3,
        ),
        _event(
            6,
            InputType.IMAGE,
            "target_object_crop",
            1_000_000_000,
            1_500_000_000,
            {
                "path": _relative(root, media.image_path),
                "format": "png",
                "placement": "fixed_prompt_panel",
                "synthetic": True,
            },
            priority=1,
        ),
        _event(
            7,
            InputType.PROMPT_VIDEO,
            "action_demonstration",
            1_250_000_000,
            config.prompt_duration_ns,
            {
                "path": _relative(root, media.prompt.path),
                "container": media.prompt.container,
                "codec": media.prompt.codec,
                "placement": "picture_in_picture",
                "audio_enabled": False,
                "synthetic": True,
            },
            priority=1,
        ),
    ]
    return sorted(events, key=lambda item: (item["source_pts_ns"], item["event_id"]))


def _write_episode(root: Path, config: MockEpisodeConfig, media_backend: str, ffmpeg_executable: str) -> None:
    media = generate_mock_media(
        root,
        primary_width=config.primary_width,
        primary_height=config.primary_height,
        frame_rate=config.frame_rate,
        primary_duration_ns=config.duration_ns,
        prompt_width=config.prompt_width,
        prompt_height=config.prompt_height,
        prompt_duration_ns=config.prompt_duration_ns,
        audio_duration_ns=config.audio_duration_ns,
        backend=media_backend,
        ffmpeg_executable=ffmpeg_executable,
    )
    manifest = {
        "schema_version": SCHEMA_VERSION,
        "episode_id": config.episode_id,
        "provenance": {
            "source_type": "synthetic",
            "authentic_hd_epic_ground_truth": False,
            "description": (
                "Legally redistributable generated test media and synthetic events; "
                "not authentic HD-EPIC footage, annotations, gaze, narration, or audio."
            ),
            "media_generation_backend": media.backend,
        },
        "input_types": list(INPUT_TYPES),
        "timeline_path": "timeline.jsonl",
        "primary_video": {
            "type": InputType.PRIMARY_VIDEO.value,
            "role": "egocentric_camera_input",
            "path": _relative(root, media.primary.path),
            "container": media.primary.container,
            "codec": media.primary.codec,
            "width": media.primary.width,
            "height": media.primary.height,
            "frame_rate": float(media.primary.frame_rate),
            "time_base": "1/1000000000",
            "start_pts_ns": 0,
            "duration_ns": media.primary.duration_ns,
            "camera_model": {"projection": "unknown_or_pinhole", "intrinsics_available": False},
        },
    }
    timeline = _build_timeline(root, media, config)
    (root / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    (root / "timeline.jsonl").write_text(
        "".join(json.dumps(event, separators=(",", ":"), sort_keys=True) + "\n" for event in timeline),
        encoding="utf-8",
    )
    source_metadata = {
        "schema_version": SCHEMA_VERSION,
        "source": "synthetic_generator",
        "authentic_hd_epic_ground_truth": False,
        "generator_config": asdict(config),
        "notice": "No HD-EPIC dataset bytes were downloaded or used.",
    }
    (root / "metadata" / "synthetic_source.json").write_text(
        json.dumps(source_metadata, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )


def generate_mock_episode(
    output_dir: str | Path,
    *,
    config: MockEpisodeConfig | None = None,
    media_backend: str = "stdlib",
    ffmpeg_executable: str = "ffmpeg",
) -> ValidationReport:
    """Atomically generate and validate one complete six-input mock episode.

    Existing targets are never overwritten. This prevents a typo from deleting
    local dataset files or a previously processed episode.
    """

    settings = config or MockEpisodeConfig()
    settings.validate()
    destination = Path(output_dir).expanduser().absolute()
    if destination.exists():
        raise FileExistsError(f"refusing to overwrite existing output: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f".{destination.name}.building-", dir=destination.parent) as temporary:
        staging = Path(temporary) / "episode"
        staging.mkdir()
        _write_episode(staging, settings, media_backend, ffmpeg_executable)
        validate_episode(staging, require_all_input_types=True)
        staging.rename(destination)
    return validate_episode(destination, require_all_input_types=True)
