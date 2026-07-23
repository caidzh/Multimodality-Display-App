import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

import pytest

from hd_epic_processor.errors import EpisodeValidationError, MediaGenerationError
from hd_epic_processor.media import probe_mp4_video
from hd_epic_processor.packager import package_hd_epic_episode
from hd_epic_processor.validator import validate_episode


def _box(box_type: bytes, payload: bytes) -> bytes:
    return struct.pack(">I4s", len(payload) + 8, box_type) + payload


def _full_box(box_type: bytes, payload: bytes, *, flags: int = 0) -> bytes:
    return _box(box_type, b"\0" + flags.to_bytes(3, "big") + payload)


class _BitWriter:
    """Small H.264 RBSP writer used to make a real, dependency-free fixture."""

    def __init__(self) -> None:
        self.bits: list[int] = []

    def unsigned(self, value: int, width: int) -> None:
        self.bits.extend((value >> shift) & 1 for shift in range(width - 1, -1, -1))

    def ue(self, value: int) -> None:
        code = value + 1
        leading_zeroes = code.bit_length() - 1
        self.bits.extend([0] * leading_zeroes)
        self.unsigned(code, leading_zeroes + 1)

    def se(self, value: int) -> None:
        self.ue(2 * value - 1 if value > 0 else -2 * value)

    def align_zero(self) -> None:
        while len(self.bits) % 8:
            self.bits.append(0)

    def octets(self, data: bytes) -> None:
        for value in data:
            self.unsigned(value, 8)

    def finish_rbsp(self) -> bytes:
        self.bits.append(1)
        self.align_zero()
        raw = bytes(
            sum(self.bits[offset + bit] << (7 - bit) for bit in range(8))
            for offset in range(0, len(self.bits), 8)
        )
        escaped = bytearray()
        zeroes = 0
        for value in raw:
            if zeroes >= 2 and value <= 3:
                escaped.append(3)
                zeroes = 0
            escaped.append(value)
            zeroes = zeroes + 1 if value == 0 else 0
        return bytes(escaped)


def _h264_parameter_sets() -> tuple[bytes, bytes]:
    # Baseline profile, one 16x16 progressive 4:2:0 macroblock.
    sps_bits = _BitWriter()
    sps_bits.unsigned(66, 8)
    sps_bits.unsigned(0xC0, 8)
    sps_bits.unsigned(10, 8)
    sps_bits.ue(0)  # seq_parameter_set_id
    sps_bits.ue(0)  # log2_max_frame_num_minus4
    sps_bits.ue(0)  # pic_order_cnt_type
    sps_bits.ue(0)  # log2_max_pic_order_cnt_lsb_minus4
    sps_bits.ue(1)  # max_num_ref_frames
    sps_bits.unsigned(0, 1)  # gaps_in_frame_num_value_allowed_flag
    sps_bits.ue(0)  # pic_width_in_mbs_minus1
    sps_bits.ue(0)  # pic_height_in_map_units_minus1
    sps_bits.unsigned(1, 1)  # frame_mbs_only_flag
    sps_bits.unsigned(1, 1)  # direct_8x8_inference_flag
    sps_bits.unsigned(0, 1)  # frame_cropping_flag
    sps_bits.unsigned(0, 1)  # vui_parameters_present_flag
    sps = b"\x67" + sps_bits.finish_rbsp()

    pps_bits = _BitWriter()
    pps_bits.ue(0)  # pic_parameter_set_id
    pps_bits.ue(0)  # seq_parameter_set_id
    pps_bits.unsigned(0, 1)  # entropy_coding_mode_flag: CAVLC
    pps_bits.unsigned(0, 1)  # bottom_field_pic_order_in_frame_present_flag
    pps_bits.ue(0)  # num_slice_groups_minus1
    pps_bits.ue(0)  # num_ref_idx_l0_default_active_minus1
    pps_bits.ue(0)  # num_ref_idx_l1_default_active_minus1
    pps_bits.unsigned(0, 1)  # weighted_pred_flag
    pps_bits.unsigned(0, 2)  # weighted_bipred_idc
    pps_bits.se(0)  # pic_init_qp_minus26
    pps_bits.se(0)  # pic_init_qs_minus26
    pps_bits.se(0)  # chroma_qp_index_offset
    pps_bits.unsigned(0, 1)  # deblocking_filter_control_present_flag
    pps_bits.unsigned(0, 1)  # constrained_intra_pred_flag
    pps_bits.unsigned(0, 1)  # redundant_pic_cnt_present_flag
    pps = b"\x68" + pps_bits.finish_rbsp()
    return sps, pps


def _h264_idr_sample() -> bytes:
    # An I_PCM IDR picture is deliberately simple but fully decodable: one
    # 16x16 limited-range black luma block and two neutral chroma blocks.
    bits = _BitWriter()
    bits.ue(0)  # first_mb_in_slice
    bits.ue(2)  # I slice
    bits.ue(0)  # pic_parameter_set_id
    bits.unsigned(0, 4)  # frame_num
    bits.ue(0)  # idr_pic_id
    bits.unsigned(0, 4)  # pic_order_cnt_lsb
    bits.unsigned(0, 1)  # no_output_of_prior_pics_flag
    bits.unsigned(0, 1)  # long_term_reference_flag
    bits.se(0)  # slice_qp_delta
    bits.ue(25)  # I_PCM macroblock
    bits.align_zero()
    bits.octets(bytes([16]) * 256 + bytes([128]) * 128)
    nal = b"\x65" + bits.finish_rbsp()
    return struct.pack(">I", len(nal)) + nal


def _write_test_mp4(
    path: Path,
    *,
    include_mdat: bool = True,
    include_avcc: bool = True,
    truncate_sample_entry: bool = False,
    chunk_offset: int | None = None,
    omit_table: bytes | None = None,
    truncated_stsz: bool = False,
    explicit_stsz: bool = False,
    stts_sample_count: int | None = None,
) -> None:
    """Write a standards-conforming 20-frame Baseline H.264 MP4 fixture."""

    width = height = 16
    timescale = 10
    sample_count = 20
    sample = _h264_idr_sample()
    sps, pps = _h264_parameter_sets()
    avcc_payload = (
        bytes([1, sps[1], sps[2], sps[3], 0xFF, 0xE1])
        + struct.pack(">H", len(sps))
        + sps
        + b"\x01"
        + struct.pack(">H", len(pps))
        + pps
    )

    matrix = struct.pack(
        ">9I",
        0x00010000,
        0,
        0,
        0,
        0x00010000,
        0,
        0,
        0,
        0x40000000,
    )
    tkhd_payload = (
        struct.pack(">IIIII", 0, 0, 1, 0, sample_count)
        + b"\0" * 8
        + struct.pack(">hhhh", 0, 0, 0, 0)
        + matrix
        + struct.pack(">II", width << 16, height << 16)
    )
    tkhd = _full_box(b"tkhd", tkhd_payload, flags=7)
    mdhd = _full_box(
        b"mdhd",
        struct.pack(">IIIIHH", 0, 0, timescale, sample_count, 0x55C4, 0),
    )
    hdlr = _full_box(b"hdlr", b"\0" * 4 + b"vide" + b"\0" * 12 + b"Video\0")

    fixed_visual_fields = (
        b"\0" * 6
        + struct.pack(">H", 1)
        + struct.pack(">HHIII", 0, 0, 0, 0, 0)
        + struct.pack(">HH", width, height)
        + struct.pack(">II", 0x00480000, 0x00480000)
        + b"\0" * 4
        + struct.pack(">H", 1)
        + b"\x04test"
        + b"\0" * 27
        + struct.pack(">HH", 0x18, 0xFFFF)
    )
    if truncate_sample_entry:
        sample_entry = _box(b"avc1", b"")
    else:
        sample_entry = _box(
            b"avc1",
            fixed_visual_fields + (_box(b"avcC", avcc_payload) if include_avcc else b""),
        )
    stsd = _full_box(b"stsd", struct.pack(">I", 1) + sample_entry)
    stts = _full_box(
        b"stts",
        struct.pack(
            ">III",
            1,
            sample_count if stts_sample_count is None else stts_sample_count,
            1,
        ),
    )
    stsc = _full_box(b"stsc", struct.pack(">IIII", 1, 1, sample_count, 1))
    if truncated_stsz:
        stsz = _full_box(
            b"stsz",
            struct.pack(">II", 0, sample_count)
            + struct.pack(f">{sample_count - 1}I", *([len(sample)] * (sample_count - 1))),
        )
    elif explicit_stsz:
        stsz = _full_box(
            b"stsz",
            struct.pack(">II", 0, sample_count)
            + struct.pack(f">{sample_count}I", *([len(sample)] * sample_count)),
        )
    else:
        stsz = _full_box(b"stsz", struct.pack(">II", len(sample), sample_count))

    ftyp = _box(b"ftyp", b"isom\0\0\2\0isomiso2avc1mp41")
    media_payload = sample * sample_count
    media = _box(b"mdat", media_payload) if include_mdat else b""
    resolved_offset = len(ftyp) + 8 if chunk_offset is None else chunk_offset
    stco = _full_box(b"stco", struct.pack(">II", 1, resolved_offset))
    tables = [
        (b"stsd", stsd),
        (b"stts", stts),
        (b"stsc", stsc),
        (b"stsz", stsz),
        (b"stco", stco),
    ]
    stbl = _box(b"stbl", b"".join(box for name, box in tables if name != omit_table))
    vmhd = _full_box(b"vmhd", b"\0" * 8, flags=1)
    url = _full_box(b"url ", b"", flags=1)
    dref = _full_box(b"dref", struct.pack(">I", 1) + url)
    minf = _box(b"minf", vmhd + _box(b"dinf", dref) + stbl)
    mdia = _box(b"mdia", mdhd + hdlr + minf)
    trak = _box(b"trak", tkhd + mdia)
    mvhd_payload = (
        struct.pack(">IIII", 0, 0, timescale, sample_count)
        + struct.pack(">IHH", 0x00010000, 0x0100, 0)
        + b"\0" * 8
        + matrix
        + b"\0" * 24
        + struct.pack(">I", 2)
    )
    moov = _box(b"moov", _full_box(b"mvhd", mvhd_payload) + trak)
    path.write_bytes(ftyp + media + moov)


def _patch_stsz_header(path: Path, *, default_size: int, sample_count: int) -> None:
    payload = bytearray(path.read_bytes())
    type_offset = payload.index(b"stsz")
    payload[type_offset + 8 : type_offset + 12] = struct.pack(">I", default_size)
    payload[type_offset + 12 : type_offset + 16] = struct.pack(">I", sample_count)
    path.write_bytes(payload)


def _patch_table_entry_count(
    path: Path,
    table_type: bytes,
    *,
    entry_count: int,
    replacement_type: bytes | None = None,
) -> None:
    payload = bytearray(path.read_bytes())
    type_offset = payload.index(table_type)
    if replacement_type is not None:
        if len(replacement_type) != 4:
            raise ValueError("replacement MP4 table type must contain four bytes")
        payload[type_offset : type_offset + 4] = replacement_type
    payload[type_offset + 8 : type_offset + 12] = struct.pack(">I", entry_count)
    path.write_bytes(payload)


def _assert_probe_rejected_under_address_space_limit(
    video: Path,
    *,
    expected_message: str,
) -> None:
    try:
        import resource
    except ImportError:
        pytest.skip("the resource module is unavailable")
    if not hasattr(resource, "RLIMIT_AS"):
        pytest.skip("RLIMIT_AS is unavailable")

    source_root = Path(__file__).resolve().parents[1] / "src"
    environment = os.environ.copy()
    existing_pythonpath = environment.get("PYTHONPATH")
    environment["PYTHONPATH"] = (
        str(source_root)
        if not existing_pythonpath
        else os.pathsep.join((str(source_root), existing_pythonpath))
    )
    script = """
import resource
import sys

from hd_epic_processor.errors import MediaGenerationError
from hd_epic_processor.media import probe_mp4_video

limit = 128 * 1024 * 1024
_, hard_limit = resource.getrlimit(resource.RLIMIT_AS)
if hard_limit != resource.RLIM_INFINITY:
    limit = min(limit, hard_limit)
resource.setrlimit(resource.RLIMIT_AS, (limit, limit))
try:
    probe_mp4_video(sys.argv[1])
except MediaGenerationError as exc:
    if sys.argv[2] not in str(exc):
        raise SystemExit(f"unexpected MediaGenerationError: {exc}")
    print("MediaGenerationError")
else:
    raise SystemExit("malicious MP4 table unexpectedly passed validation")
"""
    completed = subprocess.run(
        [sys.executable, "-c", script, str(video), expected_message],
        check=False,
        capture_output=True,
        text=True,
        env=environment,
    )

    assert completed.returncode == 0, completed.stderr
    assert completed.stdout.strip() == "MediaGenerationError"


def test_probe_mp4_video_reads_track_metadata(tmp_path: Path) -> None:
    video = tmp_path / "P01-test.mp4"
    _write_test_mp4(video)
    metadata = probe_mp4_video(video)
    assert (metadata.width, metadata.height) == (16, 16)
    assert metadata.frame_count == 20
    assert metadata.frame_rate == 10.0
    assert metadata.duration_ns == 2_000_000_000
    assert metadata.codec == "h264"

    ffprobe = shutil.which("ffprobe")
    if ffprobe is not None:
        completed = subprocess.run(
            [
                ffprobe,
                "-v",
                "error",
                "-select_streams",
                "v:0",
                "-count_frames",
                "-show_entries",
                "stream=codec_name,width,height,nb_read_frames",
                "-of",
                "default=noprint_wrappers=1",
                str(video),
            ],
            check=False,
            capture_output=True,
            text=True,
        )
        assert completed.returncode == 0, completed.stderr
        assert "codec_name=h264" in completed.stdout
        assert "width=16" in completed.stdout
        assert "height=16" in completed.stdout
        assert "nb_read_frames=20" in completed.stdout


def test_probe_mp4_video_streams_explicit_sample_sizes(tmp_path: Path) -> None:
    video = tmp_path / "explicit-stsz.mp4"
    _write_test_mp4(video, explicit_stsz=True)

    metadata = probe_mp4_video(video)

    assert metadata.frame_count == 20
    assert metadata.duration_ns == 2_000_000_000


@pytest.mark.parametrize("default_size", [1, 0])
def test_probe_mp4_video_rejects_tiny_stsz_with_enormous_sample_count(
    tmp_path: Path,
    default_size: int,
) -> None:
    video = tmp_path / f"enormous-stsz-{default_size}.mp4"
    _write_test_mp4(video)
    _patch_stsz_header(video, default_size=default_size, sample_count=0xFFFF_FFFF)
    assert video.stat().st_size < 16_384

    with pytest.raises(MediaGenerationError, match="defensive limit"):
        probe_mp4_video(video)


def test_enormous_constant_stsz_is_rejected_under_address_space_limit(tmp_path: Path) -> None:
    video = tmp_path / "enormous-stsz-subprocess.mp4"
    _write_test_mp4(video)
    _patch_stsz_header(video, default_size=1, sample_count=0xFFFF_FFFF)
    _assert_probe_rejected_under_address_space_limit(
        video,
        expected_message="defensive limit",
    )


@pytest.mark.parametrize(
    ("source_type", "replacement_type"),
    [
        pytest.param(b"stco", None, id="stco"),
        pytest.param(b"stco", b"co64", id="co64"),
        pytest.param(b"stsc", None, id="stsc"),
    ],
)
def test_enormous_fixed_width_table_is_rejected_under_address_space_limit(
    tmp_path: Path,
    source_type: bytes,
    replacement_type: bytes | None,
) -> None:
    table_name = replacement_type or source_type
    video = tmp_path / f"enormous-{table_name.decode()}.mp4"
    _write_test_mp4(video)
    _patch_table_entry_count(
        video,
        source_type,
        entry_count=0xFFFF_FFFF,
        replacement_type=replacement_type,
    )
    assert video.stat().st_size < 16_384

    _assert_probe_rejected_under_address_space_limit(
        video,
        expected_message="validation table-entry limit",
    )


def test_probe_mp4_video_rejects_sample_count_that_cannot_fit_mdat(tmp_path: Path) -> None:
    video = tmp_path / "impossible-stsz-count.mp4"
    _write_test_mp4(video)
    _patch_stsz_header(video, default_size=1, sample_count=1_000_000)

    with pytest.raises(MediaGenerationError, match="available mdat"):
        probe_mp4_video(video)


def test_probe_mp4_video_rejects_missing_mdat(tmp_path: Path) -> None:
    video = tmp_path / "no-mdat.mp4"
    _write_test_mp4(video, include_mdat=False)

    with pytest.raises(MediaGenerationError, match="does not contain an mdat"):
        probe_mp4_video(video)


def test_packager_does_not_publish_metadata_only_mp4(tmp_path: Path) -> None:
    video = tmp_path / "metadata-only.mp4"
    output = tmp_path / "episode"
    _write_test_mp4(video, include_mdat=False)

    with pytest.raises(MediaGenerationError, match="does not contain an mdat"):
        package_hd_epic_episode(
            output,
            video_path=video,
            narration_path=tmp_path / "unused-narrations.csv",
            movement_association_path=tmp_path / "unused-associations.json",
            movement_mask_path=tmp_path / "unused-masks.json",
        )
    assert not output.exists()


def test_probe_mp4_video_rejects_missing_avcc(tmp_path: Path) -> None:
    video = tmp_path / "no-avcc.mp4"
    _write_test_mp4(video, include_avcc=False)

    with pytest.raises(MediaGenerationError, match="does not contain an avcC"):
        probe_mp4_video(video)


def test_probe_mp4_video_rejects_truncated_avc_sample_entry(tmp_path: Path) -> None:
    video = tmp_path / "truncated-entry.mp4"
    _write_test_mp4(video, truncate_sample_entry=True)

    with pytest.raises(MediaGenerationError, match="truncated MP4 AVC VisualSampleEntry"):
        probe_mp4_video(video)


def test_probe_mp4_video_rejects_out_of_range_chunk_offset(tmp_path: Path) -> None:
    video = tmp_path / "bad-offset.mp4"
    _write_test_mp4(video, chunk_offset=0xFFFF_FF00)

    with pytest.raises(MediaGenerationError, match="outside the file"):
        probe_mp4_video(video)


def test_probe_mp4_video_rejects_truncated_sample_size_table(tmp_path: Path) -> None:
    video = tmp_path / "truncated-stsz.mp4"
    _write_test_mp4(video, truncated_stsz=True)

    with pytest.raises(MediaGenerationError, match="truncated or inconsistent MP4 stsz"):
        probe_mp4_video(video)


def test_probe_mp4_video_rejects_inconsistent_sample_counts(tmp_path: Path) -> None:
    video = tmp_path / "mismatched-counts.mp4"
    _write_test_mp4(video, stts_sample_count=19)

    with pytest.raises(MediaGenerationError, match="stts and stsz sample counts do not match"):
        probe_mp4_video(video)


@pytest.mark.parametrize("missing", [b"stts", b"stsc", b"stsz", b"stco"])
def test_probe_mp4_video_rejects_missing_required_sample_table(
    tmp_path: Path,
    missing: bytes,
) -> None:
    video = tmp_path / f"missing-{missing.decode()}.mp4"
    _write_test_mp4(video, omit_table=missing)

    with pytest.raises(MediaGenerationError):
        probe_mp4_video(video)


def test_package_local_hd_epic_episode(tmp_path: Path) -> None:
    video_id = "P01-test"
    video = tmp_path / f"{video_id}.mp4"
    _write_test_mp4(video)
    narrations = tmp_path / "narrations.csv"
    narrations.write_text(
        "video_id,narration,start_timestamp,end_timestamp\n"
        "P01-test,open the drawer,0.1,0.5\n"
        "P02-other,ignored,0.0,1.0\n",
        encoding="utf-8",
    )
    associations = tmp_path / "assoc_info.json"
    associations.write_text(
        json.dumps(
            {
                video_id: {
                    "association-1": {
                        "name": "drawer",
                        "tracks": [
                            {
                                "track_id": "track-1",
                                "time_segment": [0.2, 0.4],
                                "masks": ["mask-1"],
                            },
                            {
                                "track_id": "track-without-boxes",
                                "time_segment": [0.6, 0.8],
                                "masks": [],
                            },
                        ],
                    }
                }
            }
        ),
        encoding="utf-8",
    )
    masks = tmp_path / "mask_info.json"
    masks.write_text(
        json.dumps(
            {
                video_id: {
                    "mask-1": {
                        "frame_number": 3,
                        "bbox": [4, 4, 20, 20],
                        "fixture": "cabinet",
                    }
                }
            }
        ),
        encoding="utf-8",
    )

    output = tmp_path / "episode"
    report = package_hd_epic_episode(
        output,
        video_path=video,
        narration_path=narrations,
        movement_association_path=associations,
        movement_mask_path=masks,
    )

    assert report.manifest["episode_id"] == video_id
    assert report.manifest["provenance"]["source_type"] == "hd_epic_subset"
    assert [event["type"] for event in report.events] == ["PRIMARY_VIDEO", "TEXT", "ANNOTATION"]
    bbox = report.events[2]
    assert bbox["payload"]["label"] == "drawer"
    assert bbox["payload"]["geometry"] == [0.25, 0.25, 1.0, 1.0]
    metadata = json.loads((output / "metadata" / "source.json").read_text(encoding="utf-8"))
    assert metadata["annotation_counts"] == {
        "movement_bbox_events": 1,
        "movement_bboxes_clamped_to_video_bounds": 1,
        "movement_tracks_without_bboxes_skipped": 1,
        "narration_events": 1,
    }
    assert (output / "video" / "primary.mp4").read_bytes() == video.read_bytes()


def test_package_hd_epic_episode_includes_camera_and_object_tracking(tmp_path: Path) -> None:
    video_id = "P01-20240202-110250"
    video = tmp_path / f"{video_id}.mp4"
    _write_test_mp4(video)
    narrations = tmp_path / "narrations.csv"
    narrations.write_text(
        "video_id,narration,start_timestamp,end_timestamp\n"
        f"{video_id},move the mug,0.2,1.0\n",
        encoding="utf-8",
    )
    associations = tmp_path / "assoc_info.json"
    associations.write_text(
        json.dumps(
            {
                video_id: {
                    "association-1": {
                        "name": "mug",
                        "tracks": [
                            {
                                "track_id": "track-1",
                                "time_segment": [0.3, 0.9],
                                "masks": ["mask-start", "mask-end"],
                            }
                        ],
                    }
                }
            }
        ),
        encoding="utf-8",
    )
    masks = tmp_path / "mask_info.json"
    masks.write_text(
        json.dumps(
            {
                video_id: {
                    "mask-start": {
                        "frame_number": 3,
                        "bbox": [2, 2, 6, 6],
                        "3d_location": [0.0, 0.0, 2.0],
                        "fixture": "counter-a",
                    },
                    "mask-end": {
                        "frame_number": 9,
                        "bbox": [8, 4, 12, 10],
                        "3d_location": [1.0, 0.0, 2.0],
                        "fixture": "counter-b",
                    },
                }
            }
        ),
        encoding="utf-8",
    )
    tracking = tmp_path / "tracking-source"
    tracking.mkdir()
    calibration = {
        "tracking_timestamp_us": 1_000_000,
        "CameraCalibrations": [
            {
                "Calibrated": True,
                "Label": "camera-rgb",
                "Projection": {
                    "Name": "FisheyeRadTanThinPrism",
                    "Params": [10.0, 8.0, 8.0, *([0.0] * 12)],
                },
                "T_Device_Camera": {
                    "Translation": [0.0, 0.0, 0.0],
                    "UnitQuaternion": [1.0, [0.0, 0.0, 0.0]],
                },
            }
        ],
    }
    (tracking / "online_calibration.jsonl").write_text(json.dumps(calibration) + "\n", encoding="utf-8")
    trajectory_header = (
        "tracking_timestamp_us,tx_world_device,ty_world_device,tz_world_device,"
        "qx_world_device,qy_world_device,qz_world_device,qw_world_device,quality_score\n"
    )
    trajectory_rows = [
        f"{1_000_000 + frame * 100_000},{frame / 10},0,0,0,0,0,1,1.0\n"
        for frame in range(20)
    ]
    (tracking / "closed_loop_trajectory.csv").write_text(
        trajectory_header + "".join(trajectory_rows),
        encoding="utf-8",
    )
    time_map = tmp_path / "mp4_to_vrs_time_ns.csv"
    time_map.write_text(
        "mp4_time_ns,relative_vrs_device_time_ns,vrs_device_time_ns\n"
        + "".join(
            f"{frame * 100_000_000},{frame * 100_000_000},{1_000_000_000 + frame * 100_000_000}\n"
            for frame in range(20)
        ),
        encoding="utf-8",
    )

    output = tmp_path / "episode-with-tracking"
    report = package_hd_epic_episode(
        output,
        video_path=video,
        narration_path=narrations,
        movement_association_path=associations,
        movement_mask_path=masks,
        tracking_source_dir=tracking,
        time_alignment_path=time_map,
        native_calibration_width=16,
        native_calibration_height=16,
    )

    assert report.manifest["primary_video"]["camera_model"]["intrinsics_available"] is True
    assert report.manifest["tracking_data"]["valid_pose_count"] == 20
    assert report.manifest["tracking_data"]["invalid_pose_count"] == 0
    calibration_path = output / "tracking" / "camera_calibration.json"
    calibration_output = json.loads(calibration_path.read_text(encoding="utf-8"))
    assert calibration_output["image_rotation_degrees_cw"] == 90
    pose_rows = (output / "tracking" / "camera_poses.jsonl").read_text(encoding="utf-8").splitlines()
    assert len(pose_rows) == 20
    object_tracks = [
        json.loads(line)
        for line in (output / "tracking" / "object_tracks.jsonl").read_text(encoding="utf-8").splitlines()
    ]
    assert object_tracks[0]["track_id"] == "track-1"
    assert object_tracks[0]["keyframes"][0]["world_position_m"] == [0.0, 0.0, 2.0]
    assert object_tracks[0]["interpolation"]["is_ground_truth_between_keyframes"] is False
    endpoint = next(event for event in report.events if event.get("role") == "target_bbox")
    assert endpoint["payload"]["track_id"] == "track-1"
    assert endpoint["payload"]["world_position_m"] == [0.0, 0.0, 2.0]

    # Schema-v1 tracking episodes written before the orientation field remain
    # valid. When present, the field is restricted to right-angle rotations.
    calibration_output.pop("image_rotation_degrees_cw")
    calibration_path.write_text(json.dumps(calibration_output), encoding="utf-8")
    validate_episode(output)
    calibration_output["image_rotation_degrees_cw"] = 45
    calibration_path.write_text(json.dumps(calibration_output), encoding="utf-8")
    with pytest.raises(EpisodeValidationError, match="image_rotation_degrees_cw"):
        validate_episode(output)
