"""Download and align the minimal HD-EPIC camera-tracking subset.

The official per-sequence SLAM ZIP files also contain large point-cloud and
observation products.  Annotation following only needs the closed-loop device
trajectory and RGB-camera calibration, so the downloader uses verified HTTP
range requests to extract those members without transferring the whole archive.
"""

from __future__ import annotations

import csv
from dataclasses import dataclass
import hashlib
import json
import math
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import tempfile
from typing import Any, Callable, Iterator, Mapping, Sequence
import urllib.request
import zlib

from .download_guard import DownloadSizeGuard
from .errors import TrackingDataError


DATASET_ROOT = "https://data.bris.ac.uk/datasets/3cqb5b81wk2dc2379fx1mrxh47"
_VIDEO_ID_RE = re.compile(r"^(P\d{2})-\d{8}-\d{6}$")
_MAX_INDEX_BYTES = 4 * 1024 * 1024
_MAX_INDEX_ENTRIES = 10_000
_ZIP_EOCD_BYTES = 65_557
_USER_AGENT = "Multimodality-Display-App/hd-epic-processor"


@dataclass(frozen=True)
class ZipMember:
    name: str
    compression_method: int
    flags: int
    crc32: int
    compressed_size: int
    uncompressed_size: int
    local_header_offset: int


@dataclass(frozen=True)
class TrackingDownloadReport:
    output_dir: Path
    video_id: str
    participant_id: str
    sequence_id: str
    archive_size_bytes: int
    selected_compressed_bytes: int
    extracted_bytes: int


@dataclass(frozen=True)
class CameraTrackingReport:
    calibration_path: Path
    camera_poses_path: Path
    time_alignment_path: Path
    frame_count: int
    valid_pose_count: int
    invalid_pose_count: int
    maximum_pose_delta_us: int
    first_valid_frame_index: int | None
    last_valid_frame_index: int | None


RangeReader = Callable[[int, int], bytes]


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while chunk := handle.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def _safe_member_name(name: str) -> None:
    path = PurePosixPath(name)
    if not name or name.startswith("/") or "\\" in name or any(part in {"", ".", ".."} for part in path.parts):
        raise TrackingDataError(f"unsafe ZIP member path: {name!r}")


class RemoteZip:
    """Read selected members from a non-ZIP64 archive using byte ranges."""

    def __init__(self, archive_size: int, read_range: RangeReader) -> None:
        if archive_size <= 0:
            raise TrackingDataError("remote ZIP size must be positive")
        self.archive_size = archive_size
        self._read_range = read_range
        self.members = self._read_central_directory()

    def _range(self, start: int, end: int) -> bytes:
        if start < 0 or end < start or end >= self.archive_size:
            raise TrackingDataError(f"invalid ZIP byte range {start}-{end}")
        data = self._read_range(start, end)
        expected = end - start + 1
        if len(data) != expected:
            raise TrackingDataError(
                f"ZIP range {start}-{end} returned {len(data)} bytes instead of {expected}"
            )
        return data

    def _read_central_directory(self) -> dict[str, ZipMember]:
        tail_start = max(0, self.archive_size - _ZIP_EOCD_BYTES)
        tail = self._range(tail_start, self.archive_size - 1)
        eocd_offset = tail.rfind(b"PK\x05\x06")
        if eocd_offset < 0:
            raise TrackingDataError("remote ZIP has no end-of-central-directory record")
        try:
            eocd = struct.unpack_from("<4s4H2LH", tail, eocd_offset)
        except struct.error as exc:
            raise TrackingDataError("remote ZIP has a truncated end record") from exc
        disk_number, central_disk, disk_entries, total_entries = eocd[1:5]
        central_size, central_offset = eocd[5:7]
        if disk_number or central_disk or disk_entries != total_entries:
            raise TrackingDataError("multi-disk ZIP archives are unsupported")
        if total_entries == 0xFFFF or central_size == 0xFFFFFFFF or central_offset == 0xFFFFFFFF:
            raise TrackingDataError("ZIP64 archives are unsupported for guarded range extraction")
        if total_entries > _MAX_INDEX_ENTRIES or central_size > _MAX_INDEX_BYTES:
            raise TrackingDataError("remote ZIP central directory exceeds defensive limits")
        if central_size <= 0 or central_offset + central_size > self.archive_size:
            raise TrackingDataError("remote ZIP central directory lies outside the archive")
        central = self._range(central_offset, central_offset + central_size - 1)

        members: dict[str, ZipMember] = {}
        offset = 0
        for _ in range(total_entries):
            if offset + 46 > len(central):
                raise TrackingDataError("remote ZIP central directory is truncated")
            header = struct.unpack_from("<4s6H3L5H2L", central, offset)
            if header[0] != b"PK\x01\x02":
                raise TrackingDataError("remote ZIP contains an invalid central-directory entry")
            flags = header[3]
            method = header[4]
            if flags & 1:
                raise TrackingDataError("encrypted ZIP members are unsupported")
            if method not in {0, 8}:
                raise TrackingDataError(f"unsupported ZIP compression method {method}")
            filename_length, extra_length, comment_length = header[10:13]
            end = offset + 46 + filename_length + extra_length + comment_length
            if end > len(central):
                raise TrackingDataError("remote ZIP central-directory entry is truncated")
            encoding = "utf-8" if flags & 0x800 else "cp437"
            try:
                name = central[offset + 46 : offset + 46 + filename_length].decode(encoding)
            except UnicodeDecodeError as exc:
                raise TrackingDataError("remote ZIP member name is not decodable") from exc
            _safe_member_name(name)
            if name in members:
                raise TrackingDataError(f"duplicate ZIP member: {name}")
            member = ZipMember(
                name=name,
                compression_method=method,
                flags=flags,
                crc32=header[7],
                compressed_size=header[8],
                uncompressed_size=header[9],
                local_header_offset=header[16],
            )
            if member.local_header_offset >= self.archive_size:
                raise TrackingDataError(f"ZIP member header lies outside the archive: {name}")
            members[name] = member
            offset = end
        if offset != len(central):
            raise TrackingDataError("remote ZIP central directory has unexpected trailing bytes")
        return members

    def extract(self, member_name: str, destination: Path) -> None:
        try:
            member = self.members[member_name]
        except KeyError as exc:
            raise TrackingDataError(f"required ZIP member is missing: {member_name}") from exc
        fixed = self._range(member.local_header_offset, member.local_header_offset + 29)
        header = struct.unpack("<4s5H3L2H", fixed)
        if header[0] != b"PK\x03\x04" or header[2] != member.flags or header[3] != member.compression_method:
            raise TrackingDataError(f"ZIP local header disagrees with central directory: {member_name}")
        filename_length, extra_length = header[9:11]
        variable_end = member.local_header_offset + 30 + filename_length + extra_length - 1
        variable = self._range(member.local_header_offset + 30, variable_end)
        encoding = "utf-8" if member.flags & 0x800 else "cp437"
        local_name = variable[:filename_length].decode(encoding)
        if local_name != member_name:
            raise TrackingDataError(f"ZIP local filename mismatch for {member_name}")
        data_offset = variable_end + 1
        if member.compressed_size == 0:
            compressed = b""
        else:
            data_end = data_offset + member.compressed_size - 1
            if data_end >= self.archive_size:
                raise TrackingDataError(f"ZIP member data lies outside the archive: {member_name}")
            compressed = self._range(data_offset, data_end)

        destination.parent.mkdir(parents=True, exist_ok=True)
        crc = 0
        written = 0
        try:
            with destination.open("xb") as output:
                if member.compression_method == 0:
                    output.write(compressed)
                    crc = zlib.crc32(compressed)
                    written = len(compressed)
                else:
                    decompressor = zlib.decompressobj(-15)
                    for start in range(0, len(compressed), 65_536):
                        decoded = decompressor.decompress(compressed[start : start + 65_536])
                        output.write(decoded)
                        crc = zlib.crc32(decoded, crc)
                        written += len(decoded)
                    decoded = decompressor.flush()
                    output.write(decoded)
                    crc = zlib.crc32(decoded, crc)
                    written += len(decoded)
                    if not decompressor.eof or decompressor.unused_data:
                        raise TrackingDataError(f"invalid deflate stream for {member_name}")
            if written != member.uncompressed_size or (crc & 0xFFFFFFFF) != member.crc32:
                raise TrackingDataError(f"size or CRC verification failed for {member_name}")
        except Exception:
            destination.unlink(missing_ok=True)
            raise


def _request(url: str, *, headers: Mapping[str, str] | None = None, method: str | None = None) -> urllib.request.Request:
    combined = {"User-Agent": _USER_AGENT}
    if headers:
        combined.update(headers)
    return urllib.request.Request(url, headers=combined, method=method)


def _read_small_url(url: str, *, maximum_bytes: int, timeout_seconds: float) -> bytes:
    with urllib.request.urlopen(_request(url), timeout=timeout_seconds) as response:
        data = response.read(maximum_bytes + 1)
    if len(data) > maximum_bytes:
        raise TrackingDataError(f"official index exceeds {maximum_bytes} bytes: {url}")
    return data


def _head_archive(url: str, *, timeout_seconds: float) -> tuple[int, str | None]:
    with urllib.request.urlopen(_request(url, method="HEAD"), timeout=timeout_seconds) as response:
        length = response.headers.get("Content-Length")
        accept_ranges = response.headers.get("Accept-Ranges", "").lower()
        etag = response.headers.get("ETag")
    try:
        size = int(length or "")
    except ValueError as exc:
        raise TrackingDataError("official archive did not provide a valid Content-Length") from exc
    if size <= 0 or accept_ranges != "bytes":
        raise TrackingDataError("official archive must advertise a positive size and byte ranges")
    return size, etag


def _http_range_reader(url: str, archive_size: int, timeout_seconds: float) -> RangeReader:
    def read_range(start: int, end: int) -> bytes:
        request = _request(url, headers={"Range": f"bytes={start}-{end}"})
        with urllib.request.urlopen(request, timeout=timeout_seconds) as response:
            status = getattr(response, "status", None)
            content_range = response.headers.get("Content-Range")
            data = response.read()
        expected_range = f"bytes {start}-{end}/{archive_size}"
        if status != 206 or content_range != expected_range:
            raise TrackingDataError(
                f"official server did not honor exact byte range {start}-{end}: "
                f"status={status}, Content-Range={content_range!r}"
            )
        return data

    return read_range


def download_hd_epic_tracking_data(
    video_id: str,
    output_dir: str | Path,
    *,
    maximum_compressed_bytes: int = 64 * 1024 * 1024,
    timeout_seconds: float = 300.0,
) -> TrackingDownloadReport:
    """Download only calibration, closed-loop trajectory, and SLAM summary."""

    match = _VIDEO_ID_RE.fullmatch(video_id)
    if match is None:
        raise ValueError("video_id must match P00-YYYYMMDD-HHMMSS")
    if maximum_compressed_bytes <= 0 or not math.isfinite(timeout_seconds) or timeout_seconds <= 0:
        raise ValueError("download limits and timeout must be positive")
    participant = match.group(1)
    destination = Path(output_dir).expanduser().absolute()
    if destination.exists():
        raise FileExistsError(f"refusing to overwrite existing output: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)

    base = f"{DATASET_ROOT}/SLAM-and-Gaze/{participant}/SLAM/multi"
    mapping_url = f"{base}/vrs_to_multi_slam.json"
    mapping_bytes = _read_small_url(mapping_url, maximum_bytes=1024 * 1024, timeout_seconds=timeout_seconds)
    try:
        mapping = json.loads(mapping_bytes)
    except json.JSONDecodeError as exc:
        raise TrackingDataError("official VRS-to-SLAM index is invalid JSON") from exc
    mapping_key = f"{participant}/{video_id}.vrs"
    sequence = mapping.get(mapping_key) if isinstance(mapping, Mapping) else None
    if not isinstance(sequence, str) or not sequence.isdigit():
        raise TrackingDataError(f"official SLAM index does not contain {video_id}")

    archive_url = f"{base}/{sequence}.zip"
    archive_size, etag = _head_archive(archive_url, timeout_seconds=timeout_seconds)
    remote = RemoteZip(archive_size, _http_range_reader(archive_url, archive_size, timeout_seconds))
    member_names = [
        f"{sequence}/slam/closed_loop_trajectory.csv",
        f"{sequence}/slam/online_calibration.jsonl",
        f"{sequence}/slam/summary.json",
    ]
    selected = []
    for name in member_names:
        if name not in remote.members:
            raise TrackingDataError(f"official archive lacks required member: {name}")
        selected.append(remote.members[name])
    selected_compressed = sum(member.compressed_size for member in selected)
    DownloadSizeGuard(maximum_compressed_bytes).check(
        selected_compressed,
        label=f"minimal tracking members for {video_id}",
    )

    with tempfile.TemporaryDirectory(prefix=f".{destination.name}.downloading-", dir=destination.parent) as temporary:
        staging = Path(temporary) / "tracking"
        staging.mkdir()
        local_names = ["closed_loop_trajectory.csv", "online_calibration.jsonl", "summary.json"]
        for member, local_name in zip(selected, local_names):
            remote.extract(member.name, staging / local_name)
        (staging / "vrs_to_multi_slam.json").write_bytes(mapping_bytes)
        files = {}
        for local_name in [*local_names, "vrs_to_multi_slam.json"]:
            path = staging / local_name
            digest = _sha256_file(path)
            files[local_name] = {"bytes": path.stat().st_size, "sha256": digest}
        download_manifest = {
            "schema_version": 1,
            "source": "HD-EPIC official University of Bristol data repository",
            "video_id": video_id,
            "participant_id": participant,
            "multi_slam_sequence_id": sequence,
            "archive_url": archive_url,
            "archive_size_bytes": archive_size,
            "archive_etag": etag,
            "selected_compressed_bytes": selected_compressed,
            "excluded_large_members": ["semidense_points.csv.gz", "semidense_observations.csv.gz"],
            "files": files,
        }
        (staging / "download_manifest.json").write_text(
            json.dumps(download_manifest, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        staging.rename(destination)

    extracted = sum((destination / name).stat().st_size for name in local_names)
    return TrackingDownloadReport(
        output_dir=destination,
        video_id=video_id,
        participant_id=participant,
        sequence_id=sequence,
        archive_size_bytes=archive_size,
        selected_compressed_bytes=selected_compressed,
        extracted_bytes=extracted,
    )


def _number(value: Any, field: str) -> float:
    try:
        result = float(value)
    except (TypeError, ValueError) as exc:
        raise TrackingDataError(f"{field} must be numeric") from exc
    if not math.isfinite(result):
        raise TrackingDataError(f"{field} must be finite")
    return result


def _vector(value: Any, length: int, field: str) -> list[float]:
    if not isinstance(value, Sequence) or isinstance(value, (str, bytes)) or len(value) != length:
        raise TrackingDataError(f"{field} must contain {length} numbers")
    return [_number(item, field) for item in value]


def _normalize_quaternion_xyzw(value: Sequence[float], field: str) -> tuple[float, float, float, float]:
    x, y, z, w = (_number(item, field) for item in value)
    norm = math.sqrt(x * x + y * y + z * z + w * w)
    if norm < 1e-12:
        raise TrackingDataError(f"{field} has zero norm")
    return x / norm, y / norm, z / norm, w / norm


def _quaternion_multiply(a: Sequence[float], b: Sequence[float]) -> tuple[float, float, float, float]:
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return (
        aw * bx + ax * bw + ay * bz - az * by,
        aw * by - ax * bz + ay * bw + az * bx,
        aw * bz + ax * by - ay * bx + az * bw,
        aw * bw - ax * bx - ay * by - az * bz,
    )


def _rotate_vector(quaternion: Sequence[float], vector: Sequence[float]) -> tuple[float, float, float]:
    x, y, z, w = quaternion
    vx, vy, vz = vector
    tx = 2.0 * (y * vz - z * vy)
    ty = 2.0 * (z * vx - x * vz)
    tz = 2.0 * (x * vy - y * vx)
    return (
        vx + w * tx + (y * tz - z * ty),
        vy + w * ty + (z * tx - x * tz),
        vz + w * tz + (x * ty - y * tx),
    )


def _read_time_alignment(path: Path, expected_frame_count: int) -> list[tuple[int, int, int]]:
    if not path.is_file():
        raise FileNotFoundError(path)
    frames: list[tuple[int, int, int]] = []
    with path.open("r", encoding="utf-8-sig", newline="") as handle:
        reader = csv.DictReader(handle)
        required = {"mp4_time_ns", "vrs_device_time_ns"}
        if not reader.fieldnames or not required.issubset(reader.fieldnames):
            raise TrackingDataError("MP4-to-VRS map is missing required columns")
        previous_mp4 = -1
        previous_vrs = -1
        for frame_index, row in enumerate(reader):
            mp4_ns = int(round(_number(row["mp4_time_ns"], "mp4_time_ns")))
            vrs_ns = int(round(_number(row["vrs_device_time_ns"], "vrs_device_time_ns")))
            if mp4_ns < previous_mp4 or vrs_ns <= previous_vrs:
                raise TrackingDataError("MP4-to-VRS timestamps must be ordered")
            frames.append((frame_index, mp4_ns, vrs_ns))
            previous_mp4, previous_vrs = mp4_ns, vrs_ns
    if len(frames) != expected_frame_count:
        raise TrackingDataError(
            f"MP4-to-VRS map has {len(frames)} frames; video metadata declares {expected_frame_count}"
        )
    return frames


def _read_rgb_calibration(
    path: Path,
    target_vrs_ns: int,
    *,
    native_width: int,
    native_height: int,
    target_width: int,
    target_height: int,
) -> tuple[dict[str, Any], tuple[float, float, float], tuple[float, float, float, float]]:
    if min(native_width, native_height, target_width, target_height) <= 0:
        raise ValueError("calibration and target dimensions must be positive")
    scale_x = target_width / native_width
    scale_y = target_height / native_height
    if not math.isclose(scale_x, scale_y, rel_tol=0.0, abs_tol=1e-9):
        raise TrackingDataError("FisheyeRadTanThinPrism calibration requires isotropic MP4 scaling")
    best: tuple[int, Mapping[str, Any], Mapping[str, Any]] | None = None
    with path.open("r", encoding="utf-8") as handle:
        for line_number, line in enumerate(handle, start=1):
            if not line.strip():
                continue
            try:
                record = json.loads(line)
            except json.JSONDecodeError as exc:
                raise TrackingDataError(f"invalid online calibration JSON at line {line_number}") from exc
            if not isinstance(record, Mapping):
                raise TrackingDataError(f"online calibration line {line_number} must be an object")
            timestamp_us = int(_number(record.get("tracking_timestamp_us"), "tracking_timestamp_us"))
            cameras = record.get("CameraCalibrations")
            if not isinstance(cameras, list):
                continue
            rgb = next(
                (
                    camera
                    for camera in cameras
                    if isinstance(camera, Mapping)
                    and camera.get("Label") == "camera-rgb"
                    and camera.get("Calibrated") is True
                ),
                None,
            )
            if rgb is None:
                continue
            delta = abs(timestamp_us * 1000 - target_vrs_ns)
            if best is None or delta < best[0]:
                best = (delta, record, rgb)
    if best is None:
        raise TrackingDataError("online calibration contains no calibrated camera-rgb record")
    _, record, rgb = best
    projection = rgb.get("Projection")
    transform = rgb.get("T_Device_Camera")
    if not isinstance(projection, Mapping) or not isinstance(transform, Mapping):
        raise TrackingDataError("camera-rgb calibration lacks projection or T_Device_Camera")
    parameters = _vector(projection.get("Params"), 15, "camera-rgb projection parameters")
    if projection.get("Name") != "FisheyeRadTanThinPrism":
        raise TrackingDataError(f"unsupported camera-rgb projection model: {projection.get('Name')!r}")
    target_parameters = [parameters[0] * scale_x, parameters[1] * scale_x, parameters[2] * scale_y]
    target_parameters.extend(parameters[3:])
    translation = tuple(_vector(transform.get("Translation"), 3, "T_Device_Camera.Translation"))
    unit_quaternion = transform.get("UnitQuaternion")
    if not isinstance(unit_quaternion, Sequence) or len(unit_quaternion) != 2:
        raise TrackingDataError("T_Device_Camera.UnitQuaternion has an invalid shape")
    w = _number(unit_quaternion[0], "T_Device_Camera quaternion")
    xyz = _vector(unit_quaternion[1], 3, "T_Device_Camera quaternion")
    quaternion = _normalize_quaternion_xyzw([*xyz, w], "T_Device_Camera quaternion")
    calibration = {
        "schema_version": 1,
        "camera_label": "camera-rgb",
        "source_tracking_timestamp_us": int(record["tracking_timestamp_us"]),
        "projection_model": "FisheyeRadTanThinPrism",
        "parameter_order": ["f", "cx", "cy", "distortion_0_to_11"],
        "native_image_size": [native_width, native_height],
        "target_image_size": [target_width, target_height],
        "image_rotation_degrees_cw": 90,
        "native_projection_parameters": parameters,
        "target_projection_parameters": target_parameters,
        "T_device_camera": {
            "translation_m": list(translation),
            "quaternion_xyzw": list(quaternion),
        },
        "note": (
            "Target parameters scale f/cx/cy isotropically; distortion coefficients are unchanged. "
            "Projection coordinates require a 90-degree clockwise rotation to match the "
            "natural-view primary video orientation."
        ),
    }
    return calibration, translation, quaternion


@dataclass(frozen=True)
class _Pose:
    timestamp_us: int
    translation: tuple[float, float, float]
    quaternion: tuple[float, float, float, float]
    quality_score: float


def _trajectory_rows(path: Path) -> Iterator[_Pose]:
    required = {
        "tracking_timestamp_us",
        "tx_world_device", "ty_world_device", "tz_world_device",
        "qx_world_device", "qy_world_device", "qz_world_device", "qw_world_device",
        "quality_score",
    }
    previous = -1
    with path.open("r", encoding="utf-8", newline="") as handle:
        reader = csv.DictReader(handle)
        if not reader.fieldnames or not required.issubset(reader.fieldnames):
            raise TrackingDataError("closed-loop trajectory is missing required columns")
        for line_number, row in enumerate(reader, start=2):
            timestamp = int(_number(row["tracking_timestamp_us"], "tracking_timestamp_us"))
            if timestamp <= previous:
                raise TrackingDataError(f"closed-loop trajectory is unordered at line {line_number}")
            previous = timestamp
            translation = tuple(
                _number(row[name], name)
                for name in ("tx_world_device", "ty_world_device", "tz_world_device")
            )
            quaternion = _normalize_quaternion_xyzw(
                [row[name] for name in ("qx_world_device", "qy_world_device", "qz_world_device", "qw_world_device")],
                "T_world_device quaternion",
            )
            yield _Pose(timestamp, translation, quaternion, _number(row["quality_score"], "quality_score"))


def write_camera_tracking_data(
    source_dir: str | Path,
    time_alignment_path: str | Path,
    output_dir: str | Path,
    *,
    video_width: int,
    video_height: int,
    frame_count: int,
    native_calibration_width: int = 2880,
    native_calibration_height: int = 2880,
    maximum_pose_delta_us: int = 5_000,
) -> CameraTrackingReport:
    """Resample the 1 kHz device trajectory to MP4 frames and derive RGB-camera poses."""

    source = Path(source_dir)
    trajectory_path = source / "closed_loop_trajectory.csv"
    calibration_source = source / "online_calibration.jsonl"
    if not trajectory_path.is_file():
        raise FileNotFoundError(trajectory_path)
    if not calibration_source.is_file():
        raise FileNotFoundError(calibration_source)
    if maximum_pose_delta_us <= 0:
        raise ValueError("maximum_pose_delta_us must be positive")
    frames = _read_time_alignment(Path(time_alignment_path), frame_count)
    destination = Path(output_dir)
    if destination.exists():
        raise FileExistsError(f"refusing to overwrite existing output: {destination}")
    destination.mkdir(parents=True)
    calibration, t_device_camera, q_device_camera = _read_rgb_calibration(
        calibration_source,
        frames[0][2],
        native_width=native_calibration_width,
        native_height=native_calibration_height,
        target_width=video_width,
        target_height=video_height,
    )
    calibration_path = destination / "camera_calibration.json"
    calibration_path.write_text(json.dumps(calibration, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    alignment_output = destination / "mp4_to_vrs_time_ns.csv"
    shutil.copy2(time_alignment_path, alignment_output)

    iterator = iter(_trajectory_rows(trajectory_path))
    current = next(iterator, None)
    previous: _Pose | None = None
    valid_count = 0
    invalid_count = 0
    maximum_delta = 0
    first_valid: int | None = None
    last_valid: int | None = None
    poses_path = destination / "camera_poses.jsonl"
    with poses_path.open("x", encoding="utf-8") as output:
        for frame_index, source_pts_ns, vrs_ns in frames:
            target_us = int(round(vrs_ns / 1000))
            while current is not None and current.timestamp_us < target_us:
                previous = current
                current = next(iterator, None)
            candidates = [pose for pose in (previous, current) if pose is not None]
            nearest = min(candidates, key=lambda pose: abs(pose.timestamp_us - target_us)) if candidates else None
            delta = abs(nearest.timestamp_us - target_us) if nearest is not None else maximum_pose_delta_us + 1
            record: dict[str, Any] = {
                "schema_version": 1,
                "frame_index": frame_index,
                "source_pts_ns": source_pts_ns,
                "vrs_device_time_ns": vrs_ns,
            }
            if nearest is None or delta > maximum_pose_delta_us:
                record.update(valid=False, invalid_reason="no_nearby_closed_loop_pose")
                invalid_count += 1
            else:
                rotated_offset = _rotate_vector(nearest.quaternion, t_device_camera)
                t_world_camera = [nearest.translation[index] + rotated_offset[index] for index in range(3)]
                q_world_camera = _normalize_quaternion_xyzw(
                    _quaternion_multiply(nearest.quaternion, q_device_camera),
                    "T_world_camera quaternion",
                )
                record.update(
                    valid=True,
                    source_pose_timestamp_us=nearest.timestamp_us,
                    pose_time_delta_us=delta,
                    quality_score=nearest.quality_score,
                    T_world_device={
                        "translation_m": list(nearest.translation),
                        "quaternion_xyzw": list(nearest.quaternion),
                    },
                    T_world_camera={
                        "translation_m": t_world_camera,
                        "quaternion_xyzw": list(q_world_camera),
                    },
                )
                valid_count += 1
                maximum_delta = max(maximum_delta, delta)
                first_valid = frame_index if first_valid is None else first_valid
                last_valid = frame_index
            output.write(json.dumps(record, separators=(",", ":"), sort_keys=True) + "\n")

    return CameraTrackingReport(
        calibration_path=calibration_path,
        camera_poses_path=poses_path,
        time_alignment_path=alignment_output,
        frame_count=len(frames),
        valid_pose_count=valid_count,
        invalid_pose_count=invalid_count,
        maximum_pose_delta_us=maximum_delta,
        first_valid_frame_index=first_valid,
        last_valid_frame_index=last_valid,
    )
