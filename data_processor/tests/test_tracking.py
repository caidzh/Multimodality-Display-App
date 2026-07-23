import io
import json
from pathlib import Path
import zipfile

import pytest

from hd_epic_processor.errors import TrackingDataError
from hd_epic_processor.tracking import RemoteZip, write_camera_tracking_data


def test_remote_zip_extracts_only_selected_member(tmp_path: Path) -> None:
    archive_buffer = io.BytesIO()
    with zipfile.ZipFile(archive_buffer, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("0/slam/closed_loop_trajectory.csv", "header\npose\n")
        archive.writestr("0/slam/semidense_observations.csv.gz", b"large excluded member")
    archive_bytes = archive_buffer.getvalue()
    remote = RemoteZip(len(archive_bytes), lambda start, end: archive_bytes[start : end + 1])

    output = tmp_path / "trajectory.csv"
    remote.extract("0/slam/closed_loop_trajectory.csv", output)

    assert output.read_text(encoding="utf-8") == "header\npose\n"
    assert not (tmp_path / "semidense_observations.csv.gz").exists()


def test_remote_zip_rejects_truncated_ranges() -> None:
    archive_buffer = io.BytesIO()
    with zipfile.ZipFile(archive_buffer, "w") as archive:
        archive.writestr("member.txt", "data")
    archive_bytes = archive_buffer.getvalue()

    with pytest.raises(TrackingDataError, match="returned"):
        RemoteZip(len(archive_bytes), lambda start, end: archive_bytes[start:end])


def _write_tracking_sources(root: Path) -> tuple[Path, Path]:
    source = root / "source"
    source.mkdir()
    calibration = {
        "tracking_timestamp_us": 1_000_000,
        "CameraCalibrations": [
            {
                "Calibrated": True,
                "Label": "camera-rgb",
                "Projection": {
                    "Name": "FisheyeRadTanThinPrism",
                    "Params": [100.0, 50.0, 50.0, *([0.0] * 12)],
                },
                "T_Device_Camera": {
                    "Translation": [1.0, 0.0, 0.0],
                    "UnitQuaternion": [1.0, [0.0, 0.0, 0.0]],
                },
            }
        ],
    }
    (source / "online_calibration.jsonl").write_text(json.dumps(calibration) + "\n", encoding="utf-8")
    header = (
        "tracking_timestamp_us,tx_world_device,ty_world_device,tz_world_device,"
        "qx_world_device,qy_world_device,qz_world_device,qw_world_device,quality_score\n"
    )
    rows = [
        "1000000,0,2,3,0,0,0,1,1.0\n",
        "1100000,1,2,3,0,0,0,1,0.9\n",
        "1200000,2,2,3,0,0,0,1,0.8\n",
    ]
    (source / "closed_loop_trajectory.csv").write_text(header + "".join(rows), encoding="utf-8")
    alignment = root / "mp4_to_vrs_time_ns.csv"
    alignment.write_text(
        "mp4_time_ns,relative_vrs_device_time_ns,vrs_device_time_ns\n"
        "0,0,1000000000\n"
        "100000000,100000000,1100000000\n"
        "200000000,200000000,1200000000\n",
        encoding="utf-8",
    )
    return source, alignment


def test_write_camera_tracking_data_aligns_frames_and_composes_camera_pose(tmp_path: Path) -> None:
    source, alignment = _write_tracking_sources(tmp_path)

    report = write_camera_tracking_data(
        source,
        alignment,
        tmp_path / "processed",
        video_width=50,
        video_height=50,
        frame_count=3,
        native_calibration_width=100,
        native_calibration_height=100,
    )

    assert report.valid_pose_count == 3
    assert report.invalid_pose_count == 0
    assert report.maximum_pose_delta_us == 0
    calibration = json.loads(report.calibration_path.read_text(encoding="utf-8"))
    assert calibration["target_projection_parameters"][:3] == [50.0, 25.0, 25.0]
    assert calibration["image_rotation_degrees_cw"] == 90
    assert "natural-view primary video orientation" in calibration["note"]
    poses = [json.loads(line) for line in report.camera_poses_path.read_text(encoding="utf-8").splitlines()]
    assert [pose["frame_index"] for pose in poses] == [0, 1, 2]
    assert poses[1]["T_world_device"]["translation_m"] == [1.0, 2.0, 3.0]
    assert poses[1]["T_world_camera"]["translation_m"] == [2.0, 2.0, 3.0]
    assert poses[1]["T_world_camera"]["quaternion_xyzw"] == [0.0, 0.0, 0.0, 1.0]


def test_write_camera_tracking_data_rejects_frame_count_mismatch(tmp_path: Path) -> None:
    source, alignment = _write_tracking_sources(tmp_path)
    with pytest.raises(TrackingDataError, match="has 3 frames"):
        write_camera_tracking_data(
            source,
            alignment,
            tmp_path / "processed",
            video_width=50,
            video_height=50,
            frame_count=4,
            native_calibration_width=100,
            native_calibration_height=100,
        )
