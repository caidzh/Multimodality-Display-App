import json
from pathlib import Path
import re
import wave

import pytest

from hd_epic_processor.constants import INPUT_TYPES
from hd_epic_processor.errors import EpisodeValidationError
from hd_epic_processor.media import extract_audio_segment, extract_video_segment, write_y4m
from hd_epic_processor.packager import generate_mock_episode
from hd_epic_processor.validator import validate_episode, validate_event, validate_manifest


def _read_events(episode: Path) -> list[dict]:
    return [json.loads(line) for line in (episode / "timeline.jsonl").read_text(encoding="utf-8").splitlines()]


def _write_events(episode: Path, events: list[dict]) -> None:
    (episode / "timeline.jsonl").write_text(
        "".join(json.dumps(event, sort_keys=True) + "\n" for event in events), encoding="utf-8"
    )


def test_generated_episode_validates_and_exercises_exact_types(episode_dir: Path) -> None:
    report = validate_episode(episode_dir, require_all_input_types=True)
    assert report.event_count == 7
    assert {event["type"] for event in report.events} == set(INPUT_TYPES)
    assert report.manifest["input_types"] == list(INPUT_TYPES)


def test_primary_video_metadata_describes_replayed_camera(episode_dir: Path) -> None:
    primary = validate_episode(episode_dir).manifest["primary_video"]
    assert primary["role"] == "egocentric_camera_input"
    assert primary["path"] == "video/primary.y4m"
    assert primary["container"] == "y4m"
    assert primary["codec"] == "rawvideo"
    assert primary["time_base"] == "1/1000000000"
    assert primary["start_pts_ns"] == 0


def test_generated_assets_have_real_file_signatures(episode_dir: Path) -> None:
    assert (episode_dir / "video" / "primary.y4m").read_bytes().startswith(b"YUV4MPEG2 ")
    assert (episode_dir / "prompt_videos" / "demonstration.y4m").read_bytes().startswith(b"YUV4MPEG2 ")
    assert (episode_dir / "images" / "synthetic_target.png").read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
    with wave.open(str(episode_dir / "audio" / "synthetic_prompt.wav"), "rb") as stream:
        assert stream.getnchannels() == 1
        assert stream.getsampwidth() == 2
        assert stream.getframerate() == 16_000


def test_synthetic_provenance_cannot_be_mistaken_for_ground_truth(episode_dir: Path) -> None:
    manifest = json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["provenance"]["source_type"] == "synthetic"
    assert manifest["provenance"]["authentic_hd_epic_ground_truth"] is False
    assert "not authentic HD-EPIC" in manifest["provenance"]["description"]


def test_timeline_is_sorted_by_source_pts(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    timestamps = [event["source_pts_ns"] for event in events]
    assert timestamps == sorted(timestamps)
    events[1]["source_pts_ns"], events[2]["source_pts_ns"] = (
        events[2]["source_pts_ns"],
        events[1]["source_pts_ns"],
    )
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="out of source_pts_ns order"):
        validate_episode(episode_dir)


def test_missing_asset_is_rejected(episode_dir: Path) -> None:
    (episode_dir / "images" / "synthetic_target.png").unlink()
    with pytest.raises(EpisodeValidationError, match="does not exist"):
        validate_episode(episode_dir)


def test_asset_path_traversal_is_rejected(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    image = next(event for event in events if event["type"] == "IMAGE")
    image["payload"]["path"] = "../outside.png"
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="unsafe path component"):
        validate_episode(episode_dir)


def test_asset_path_empty_component_is_rejected(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    image = next(event for event in events if event["type"] == "IMAGE")
    image["payload"]["path"] = "images//synthetic_target.png"
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="empty path component"):
        validate_episode(episode_dir)


def test_timeline_symlink_cannot_escape_episode(episode_dir: Path, tmp_path: Path) -> None:
    timeline = episode_dir / "timeline.jsonl"
    outside = tmp_path / "outside.jsonl"
    outside.write_bytes(timeline.read_bytes())
    timeline.unlink()
    try:
        timeline.symlink_to(outside)
    except OSError as exc:
        pytest.skip(f"symlinks unavailable: {exc}")
    with pytest.raises(EpisodeValidationError, match="resolves outside"):
        validate_episode(episode_dir)


def test_invalid_uv_bbox_is_rejected(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    bbox = next(event for event in events if event["role"] == "target_bbox")
    bbox["payload"]["geometry"] = [0.7, 0.2, 0.3, 0.8]
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="xmin < xmax"):
        validate_episode(episode_dir)


def test_video_pixel_geometry_must_fit_primary_dimensions(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    bbox = next(event for event in events if event["role"] == "target_bbox")
    bbox["payload"]["coordinate_space"] = "video_pixel"
    bbox["payload"]["geometry"] = [20, 10, 161, 80]
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match=r"primary video dimensions \(160x90\)"):
        validate_episode(episode_dir)


def test_video_pixel_geometry_accepts_optional_depth_without_using_it_as_y(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    point = next(event for event in events if event["role"] == "gaze_point")
    point["payload"]["coordinate_space"] = "video_pixel"
    point["payload"]["geometry"] = [100, 50, 10_000]
    _write_events(episode_dir, events)
    validate_episode(episode_dir)


def test_empty_text_is_rejected(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    text = next(event for event in events if event["type"] == "TEXT")
    text["payload"]["text"] = ""
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="payload.text"):
        validate_episode(episode_dir)


def test_event_duration_must_be_positive(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    events[1]["duration_ns"] = 0
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="duration_ns must be >= 1"):
        validate_episode(episode_dir)


def test_event_numeric_limits_match_cpp_reader(episode_dir: Path) -> None:
    event = next(event for event in _read_events(episode_dir) if event["type"] == "TEXT")
    event["priority"] = 1 << 31
    event["duration_ns"] = 1 << 63
    errors = validate_event(event)
    assert any("priority must be <= 2147483647" in error for error in errors)
    assert any("duration_ns must be <= 9223372036854775807" in error for error in errors)


def test_event_time_range_cannot_overflow_int64(episode_dir: Path) -> None:
    event = next(event for event in _read_events(episode_dir) if event["type"] == "TEXT")
    event["source_pts_ns"] = (1 << 63) - 2
    event["duration_ns"] = 2
    assert any("time range exceeds" in error for error in validate_event(event))


def test_prompt_videos_must_not_overlap(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    original = next(event for event in events if event["type"] == "PROMPT_VIDEO")
    overlap = json.loads(json.dumps(original))
    overlap["event_id"] = "event-overlap"
    overlap["trace_id"] = "trace-overlap"
    overlap["source_pts_ns"] = 1_500_000_000
    overlap["duration_ns"] = 500_000_000
    events.append(overlap)
    events.sort(key=lambda event: event["source_pts_ns"])
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="PROMPT_VIDEO overlaps"):
        validate_episode(episode_dir)


def test_mask_annotation_requires_and_checks_mask_path(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    annotation = next(event for event in events if event["type"] == "ANNOTATION")
    annotation["payload"] = {
        "primitive": "mask",
        "coordinate_space": "video_uv",
        "geometry": [],
        "label": "missing mask",
        "mask_path": "masks/missing.png",
    }
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="masks/missing.png"):
        validate_episode(episode_dir)


@pytest.mark.parametrize(
    ("primitive", "geometry"),
    [
        ("point", [0.2, 0.3, 0.4]),
        ("anchor", [0.2, 0.3]),
        ("arrow", [0.1, 0.2, 0.8, 0.9]),
        ("polyline", [0.1, 0.2, 0.3, 0.4, 0.5, 0.6]),
        ("region", [0.1, 0.2, 0.5, 0.3, 0.3, 0.6]),
    ],
)
def test_supported_annotation_geometry_lengths(primitive: str, geometry: list[float]) -> None:
    event = {
        "schema_version": 1,
        "event_id": "geometry",
        "trace_id": "geometry",
        "type": "ANNOTATION",
        "role": "test",
        "source_pts_ns": 0,
        "duration_ns": 1,
        "priority": 0,
        "payload": {
            "primitive": primitive,
            "coordinate_space": "video_uv",
            "geometry": geometry,
            "label": "geometry",
        },
    }
    assert validate_event(event) == []


def test_region_requires_three_point_pairs() -> None:
    event = {
        "schema_version": 1,
        "event_id": "short-region",
        "trace_id": "short-region",
        "type": "ANNOTATION",
        "role": "test",
        "source_pts_ns": 0,
        "duration_ns": 1,
        "priority": 0,
        "payload": {
            "primitive": "region",
            "coordinate_space": "video_uv",
            "geometry": [0.1, 0.2, 0.3, 0.4],
            "label": "invalid region",
        },
    }
    assert any("invalid length for region" in error for error in validate_event(event))


def test_invalid_primary_metadata_is_rejected(episode_dir: Path) -> None:
    manifest = json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    manifest["primary_video"]["role"] = "ordinary_movie"
    errors = validate_manifest(manifest)
    assert "primary_video.role must be egocentric_camera_input" in errors


def test_manifest_media_enums_are_case_sensitive(episode_dir: Path) -> None:
    manifest = json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    manifest["primary_video"]["container"] = "Y4M"
    assert any("container must be mp4 or y4m" in error for error in validate_manifest(manifest))


def test_manifest_numeric_limits_match_cpp_reader(episode_dir: Path) -> None:
    manifest = json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    manifest["primary_video"]["width"] = 1 << 31
    manifest["primary_video"]["duration_ns"] = 1 << 63
    errors = validate_manifest(manifest)
    assert any("primary_video.width must be <= 2147483647" in error for error in errors)
    assert any("primary_video.duration_ns must be <= 9223372036854775807" in error for error in errors)


@pytest.mark.parametrize(
    ("container", "field", "error_field"),
    [
        (None, "schema_version", "schema_version"),
        ("primary_video", "width", "primary_video.width"),
        ("primary_video", "height", "primary_video.height"),
        ("primary_video", "start_pts_ns", "primary_video.start_pts_ns"),
        ("primary_video", "duration_ns", "primary_video.duration_ns"),
    ],
)
@pytest.mark.parametrize("value", [False, True])
def test_manifest_integer_fields_reject_booleans(
    episode_dir: Path,
    container: str | None,
    field: str,
    error_field: str,
    value: bool,
) -> None:
    manifest = json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    target = manifest if container is None else manifest[container]
    target[field] = value
    assert f"{error_field} must be an integer" in validate_manifest(manifest)


@pytest.mark.parametrize("field", ["schema_version", "source_pts_ns", "duration_ns", "priority"])
@pytest.mark.parametrize("value", [False, True])
def test_event_integer_fields_reject_booleans(episode_dir: Path, field: str, value: bool) -> None:
    event = next(event for event in _read_events(episode_dir) if event["type"] == "TEXT")
    event[field] = value
    assert f"event.{field} must be an integer" in validate_event(event)


@pytest.mark.parametrize("field", ["sample_rate_hz", "channels"])
@pytest.mark.parametrize("value", [False, True])
def test_audio_payload_integer_fields_reject_booleans(
    episode_dir: Path, field: str, value: bool
) -> None:
    event = next(event for event in _read_events(episode_dir) if event["type"] == "AUDIO")
    event["payload"][field] = value
    assert f"event.payload.{field} must be an integer" in validate_event(event)


def test_manifest_rejects_y4m_above_cpu_frame_limit(episode_dir: Path) -> None:
    manifest = json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    manifest["primary_video"]["width"] = 20_000
    manifest["primary_video"]["height"] = 20_000
    assert any("Y4M dimensions exceed the CPU limit" in error for error in validate_manifest(manifest))


def test_timeline_path_matches_published_portable_pattern(episode_dir: Path) -> None:
    manifest = json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    manifest["timeline_path"] = "timeline space.jsonl"
    assert any("portable letters" in error for error in validate_manifest(manifest))


def test_event_media_enums_are_case_sensitive(episode_dir: Path) -> None:
    prompt = next(event for event in _read_events(episode_dir) if event["type"] == "PROMPT_VIDEO")
    prompt["payload"]["container"] = "Y4M"
    assert any("container must be mp4 or y4m" in error for error in validate_event(prompt))


def test_generator_never_overwrites_existing_directory(tmp_path: Path) -> None:
    target = tmp_path / "existing"
    target.mkdir()
    marker = target / "keep.txt"
    marker.write_text("user data", encoding="utf-8")
    with pytest.raises(FileExistsError, match="refusing to overwrite"):
        generate_mock_episode(target, media_backend="stdlib")
    assert marker.read_text(encoding="utf-8") == "user data"


@pytest.mark.parametrize(
    ("extractor", "suffix"),
    [(extract_video_segment, ".mp4"), (extract_audio_segment, ".wav")],
)
def test_media_extractors_never_overwrite_existing_output(tmp_path: Path, extractor, suffix: str) -> None:
    source = tmp_path / "source.bin"
    output = tmp_path / f"existing{suffix}"
    source.write_bytes(b"source")
    output.write_bytes(b"keep")
    with pytest.raises(FileExistsError, match="refusing to overwrite"):
        extractor(source, output, start_seconds=0, duration_seconds=1)
    assert output.read_bytes() == b"keep"


def test_generator_defaults_to_cpu_decodable_y4m(tmp_path: Path) -> None:
    report = generate_mock_episode(tmp_path / "default-episode")
    assert report.manifest["provenance"]["media_generation_backend"] == "stdlib"
    assert report.manifest["primary_video"]["path"].endswith(".y4m")


def test_y4m_frame_count_covers_non_integral_duration(tmp_path: Path) -> None:
    video = write_y4m(
        tmp_path / "partial-frame.y4m",
        width=2,
        height=2,
        frame_rate=10,
        duration_ns=251_000_000,
    )
    assert video.read_bytes().count(b"FRAME\n") == 3


def test_primary_timeline_asset_must_match_manifest(episode_dir: Path) -> None:
    events = _read_events(episode_dir)
    primary = next(event for event in events if event["type"] == "PRIMARY_VIDEO")
    primary["payload"]["asset_path"] = "prompt_videos/demonstration.y4m"
    _write_events(episode_dir, events)
    with pytest.raises(EpisodeValidationError, match="asset_path must match"):
        validate_episode(episode_dir)


def test_duplicate_manifest_keys_are_rejected(episode_dir: Path) -> None:
    manifest_path = episode_dir / "manifest.json"
    contents = manifest_path.read_text(encoding="utf-8")
    manifest_path.write_text(contents.replace('"schema_version": 1,', '"schema_version": 1,\n  "schema_version": 1,', 1), encoding="utf-8")
    with pytest.raises(EpisodeValidationError, match="duplicate JSON object key: schema_version"):
        validate_episode(episode_dir)


def test_duplicate_timeline_keys_are_rejected(episode_dir: Path) -> None:
    timeline_path = episode_dir / "timeline.jsonl"
    contents = timeline_path.read_text(encoding="utf-8")
    timeline_path.write_text(contents.replace('"event_id":"event-000001",', '"event_id":"event-000001","event_id":"duplicate",', 1), encoding="utf-8")
    with pytest.raises(EpisodeValidationError, match="duplicate JSON object key: event_id"):
        validate_episode(episode_dir)


def test_nonstandard_json_nan_is_rejected(episode_dir: Path) -> None:
    timeline_path = episode_dir / "timeline.jsonl"
    contents = timeline_path.read_text(encoding="utf-8")
    timeline_path.write_text(contents.replace('"priority":0', '"priority":NaN', 1), encoding="utf-8")
    with pytest.raises(EpisodeValidationError, match="non-standard JSON numeric constant: NaN"):
        validate_episode(episode_dir)


def test_published_json_schemas_validate_generated_episode(episode_dir: Path) -> None:
    jsonschema = pytest.importorskip("jsonschema")
    schemas = Path(__file__).resolve().parents[1] / "schemas"
    manifest_schema = json.loads((schemas / "manifest.schema.json").read_text(encoding="utf-8"))
    assert manifest_schema["$schema"].endswith("2020-12/schema")
    re.compile(manifest_schema["properties"]["timeline_path"]["pattern"])
    event_schema = json.loads((schemas / "timeline-event.schema.json").read_text(encoding="utf-8"))
    assert event_schema["properties"]["type"]["enum"] == list(INPUT_TYPES)
    jsonschema.Draft202012Validator.check_schema(manifest_schema)
    jsonschema.Draft202012Validator.check_schema(event_schema)
    jsonschema.Draft202012Validator(manifest_schema).validate(
        json.loads((episode_dir / "manifest.json").read_text(encoding="utf-8"))
    )
    event_validator = jsonschema.Draft202012Validator(event_schema)
    for event in _read_events(episode_dir):
        event_validator.validate(event)

    invalid_text = next(event for event in _read_events(episode_dir) if event["type"] == "TEXT")
    invalid_text["payload"] = {}
    with pytest.raises(jsonschema.ValidationError):
        event_validator.validate(invalid_text)

    oversized_priority = next(event for event in _read_events(episode_dir) if event["type"] == "TEXT")
    oversized_priority["priority"] = 1 << 31
    with pytest.raises(jsonschema.ValidationError):
        event_validator.validate(oversized_priority)
