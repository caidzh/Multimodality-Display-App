import json

import pytest

from hd_epic_processor.errors import AnnotationAdapterError
from hd_epic_processor.hd_epic import (
    SegmentSelection,
    load_annotation_records,
    movement_to_bbox_events,
    narration_to_text_event,
    select_overlapping_events,
)
from hd_epic_processor.timestamps import TimestampNormalizer


def test_load_json_mapping_records(tmp_path) -> None:
    source = tmp_path / "narrations.json"
    source.write_text(json.dumps({"n1": {"narration": "open drawer"}}), encoding="utf-8")
    assert load_annotation_records(source) == [{"narration": "open drawer"}]


def test_load_json_video_groups(tmp_path) -> None:
    source = tmp_path / "grouped.json"
    source.write_text(
        json.dumps({"P01-01": [{"narration": "open"}, {"narration": "close"}]}), encoding="utf-8"
    )
    assert [row["narration"] for row in load_annotation_records(source)] == ["open", "close"]


def test_load_official_narration_csv(tmp_path) -> None:
    source = tmp_path / "narrations.csv"
    source.write_text(
        "video_id,narration,start_timestamp,end_timestamp\nP01-01,open drawer,00:00:02.000,00:00:03.250\n",
        encoding="utf-8",
    )
    records = load_annotation_records(source)
    assert records[0]["video_id"] == "P01-01"


def test_adapt_official_narration_row() -> None:
    row = {
        "video_id": "P01-01",
        "narration": "open the drawer",
        "start_timestamp": "00:00:02.000",
        "end_timestamp": "00:00:03.250",
    }
    event = narration_to_text_event(row, TimestampNormalizer(1_000_000_000), event_id="narration-1")
    assert event["type"] == "TEXT"
    assert event["source_pts_ns"] == 1_000_000_000
    assert event["duration_ns"] == 1_250_000_000
    assert event["payload"]["source_annotation_kind"] == "hd_epic_narration"


def test_adapt_official_movement_assoc_mask_info_bbox() -> None:
    record = {
        "assoc_info": {
            "time_segment": ["00:00:00.500", "00:00:01.000"],
            "mask_info": [{"frame_number": 15, "bbox": [20, 10, 100, 50], "fixture": "drawer"}],
        }
    }
    events = movement_to_bbox_events(
        record,
        TimestampNormalizer(0),
        video_width=200,
        video_height=100,
        frame_rate=30,
    )
    assert len(events) == 1
    assert events[0]["source_pts_ns"] == 500_000_000
    assert events[0]["payload"]["geometry"] == [0.1, 0.1, 0.5, 0.5]
    assert events[0]["payload"]["label"] == "drawer"


def test_movement_bbox_outside_frame_is_rejected() -> None:
    record = {"mask_info": {"frame_number": 0, "bbox": [-1, 0, 10, 10]}}
    with pytest.raises(AnnotationAdapterError, match="outside"):
        movement_to_bbox_events(
            record,
            TimestampNormalizer(0),
            video_width=100,
            video_height=100,
            frame_rate=30,
        )


def test_segment_selector_clips_and_rebases_events() -> None:
    events = [
        {"event_id": "a", "source_pts_ns": 9, "duration_ns": 3},
        {"event_id": "b", "source_pts_ns": 12, "duration_ns": 5},
        {"event_id": "c", "source_pts_ns": 20, "duration_ns": 1},
    ]
    selected = select_overlapping_events(events, SegmentSelection("video", start_ns=10, duration_ns=5))
    assert [(item["event_id"], item["source_pts_ns"], item["duration_ns"]) for item in selected] == [
        ("a", 0, 2),
        ("b", 2, 3),
    ]


@pytest.mark.parametrize(
    "selection",
    [
        ("", 0, 1),
        ("video", -1, 1),
        ("video", 0, 0),
        ("video", 0, True),
    ],
)
def test_segment_selection_rejects_invalid_ranges(selection) -> None:
    with pytest.raises(ValueError):
        SegmentSelection(*selection)


def test_segment_selector_rejects_invalid_generic_event_duration() -> None:
    with pytest.raises(AnnotationAdapterError, match="duration must be positive"):
        select_overlapping_events(
            [{"event_id": "bad", "source_pts_ns": 0, "duration_ns": 0}],
            SegmentSelection("video", start_ns=0, duration_ns=5),
        )
