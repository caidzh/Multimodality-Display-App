"""Local media extraction plus small, legally redistributable mock assets."""

from __future__ import annotations

from dataclasses import dataclass
import io
import math
from pathlib import Path
import shutil
import struct
import subprocess
import wave
import zlib

from .errors import MediaGenerationError


# MP4 validation has a 16 MiB parser-memory budget. Fixed-width media tables are
# streamed through a 64 KiB buffer. A materialized payload is capped at 1 MiB,
# leaving room for the bounded copies made while parsing nested stsd entries;
# retained description and mdat-range objects use conservative shares of the
# remainder. A ten-million-frame track is already more than 92 hours at 30 fps,
# so this separate ceiling bounds validation CPU work while constant-size stsz
# tables remain O(1).
_MP4_VALIDATION_MEMORY_BUDGET_BYTES = 16 * 1024 * 1024
_MP4_TABLE_STREAM_BUFFER_BYTES = 64 * 1024
_MAX_MATERIALIZED_MP4_BOX_BYTES = _MP4_VALIDATION_MEMORY_BUDGET_BYTES // 16
# Reserve at most 2 MiB for sample-description objects (charged at a
# conservative 512 bytes each) and 4 MiB for mdat range tuples (256 each).
_MAX_AVC_SAMPLE_DESCRIPTIONS = _MP4_VALIDATION_MEMORY_BUDGET_BYTES // (8 * 512)
_MAX_MDAT_RANGES = _MP4_VALIDATION_MEMORY_BUDGET_BYTES // (4 * 256)
# Even though these tables are streamed, their count ceilings are derived from
# the same budget using the compact representations they replace: 16 bytes per
# timing/chunk entry and 32 bytes per stsc mapping. Besides bounding CPU work,
# this guarantees a future materialized implementation cannot silently exceed
# the declared parser budget.
_MAX_MP4_STTS_ENTRIES = _MP4_VALIDATION_MEMORY_BUDGET_BYTES // 16
_MAX_MP4_CHUNK_OFFSETS = _MP4_VALIDATION_MEMORY_BUDGET_BYTES // 16
_MAX_MP4_STSC_ENTRIES = _MP4_VALIDATION_MEMORY_BUDGET_BYTES // 32
_MAX_MP4_VIDEO_SAMPLE_COUNT = 10_000_000
_STSZ_STREAM_ENTRY_COUNT = _MP4_TABLE_STREAM_BUFFER_BYTES // 4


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


@dataclass(frozen=True)
class Mp4VideoMetadata:
    """Metadata read from the video track of a local ISO BMFF/MP4 file."""

    width: int
    height: int
    frame_rate: float
    duration_ns: int
    frame_count: int
    codec: str


@dataclass(frozen=True)
class _AvcSampleDescription:
    """The AVC fields needed to validate length-prefixed media samples."""

    nal_length_size: int
    width: int
    height: int


@dataclass(frozen=True)
class _SampleSizeTable:
    """Compact stsz representation with bounded streaming for explicit sizes."""

    sample_count: int
    constant_size: int | None
    entries_start: int | None
    total_size: int

    def iter_range(self, handle, start: int, end: int):
        """Yield sizes in ``[start, end)`` without a count-sized allocation."""

        if start < 0 or end < start or end > self.sample_count:
            raise MediaGenerationError("invalid MP4 stsz sample range")
        remaining = end - start
        if self.constant_size is not None:
            for _ in range(remaining):
                yield self.constant_size
            return
        if self.entries_start is None:
            raise MediaGenerationError("invalid MP4 stsz table representation")

        position = self.entries_start + start * 4
        while remaining:
            entry_count = min(remaining, _STSZ_STREAM_ENTRY_COUNT)
            byte_count = entry_count * 4
            try:
                handle.seek(position)
                payload = handle.read(byte_count)
            except (OSError, MemoryError, OverflowError) as exc:
                raise MediaGenerationError("could not read MP4 stsz entries") from exc
            if len(payload) != byte_count:
                raise MediaGenerationError("could not read MP4 stsz entries")
            for (size,) in struct.iter_unpack(">I", payload):
                if size == 0:
                    raise MediaGenerationError("MP4 video samples must have positive sizes")
                yield size
            position += byte_count
            remaining -= entry_count

    def sum_range(self, handle, start: int, end: int) -> int:
        """Sum a range without materializing its entries."""

        if start < 0 or end < start or end > self.sample_count:
            raise MediaGenerationError("invalid MP4 stsz sample range")
        if self.constant_size is not None:
            return (end - start) * self.constant_size
        return sum(self.iter_range(handle, start, end))


def _stream_table_entries(
    handle,
    *,
    entries_start: int,
    entry_count: int,
    entry_format: str,
    entry_size: int,
    label: str,
):
    """Yield a fixed-width MP4 table through one bounded reusable byte block."""

    if struct.calcsize(entry_format) != entry_size:
        raise MediaGenerationError(f"invalid internal MP4 {label} entry format")
    entries_per_block = max(1, _MP4_TABLE_STREAM_BUFFER_BYTES // entry_size)
    position = entries_start
    remaining = entry_count
    while remaining:
        block_entries = min(remaining, entries_per_block)
        byte_count = block_entries * entry_size
        try:
            handle.seek(position)
            payload = handle.read(byte_count)
        except (OSError, MemoryError, OverflowError) as exc:
            raise MediaGenerationError(f"could not read MP4 {label} entries") from exc
        if len(payload) != byte_count:
            raise MediaGenerationError(f"could not read MP4 {label} entries")
        yield from struct.iter_unpack(entry_format, payload)
        position += byte_count
        remaining -= block_entries


@dataclass(frozen=True)
class _ChunkOffsetTable:
    """On-disk stco/co64 table read through the shared bounded buffer."""

    entry_count: int
    entries_start: int
    wide: bool

    def iter_offsets(self, handle):
        label = "co64" if self.wide else "stco"
        entry_size = 8 if self.wide else 4
        entry_format = ">Q" if self.wide else ">I"
        for (offset,) in _stream_table_entries(
            handle,
            entries_start=self.entries_start,
            entry_count=self.entry_count,
            entry_format=entry_format,
            entry_size=entry_size,
            label=label,
        ):
            yield offset


@dataclass(frozen=True)
class _SampleToChunkTable:
    """On-disk stsc table read through the shared bounded buffer."""

    entry_count: int
    entries_start: int

    def iter_entries(self, handle):
        yield from _stream_table_entries(
            handle,
            entries_start=self.entries_start,
            entry_count=self.entry_count,
            entry_format=">III",
            entry_size=12,
            label="stsc",
        )


def _mp4_boxes(handle, start: int, end: int):
    """Yield bounded direct children as (type, payload_start, box_end)."""

    position = start
    while position + 8 <= end:
        handle.seek(position)
        header = handle.read(8)
        if len(header) != 8:
            raise MediaGenerationError("truncated MP4 box header")
        size, box_type = struct.unpack(">I4s", header)
        header_size = 8
        if size == 1:
            extended = handle.read(8)
            if len(extended) != 8:
                raise MediaGenerationError("truncated extended MP4 box header")
            size = struct.unpack(">Q", extended)[0]
            header_size = 16
        elif size == 0:
            size = end - position
        if size < header_size or position + size > end:
            raise MediaGenerationError(f"invalid MP4 box size for {box_type!r}")
        yield box_type, position + header_size, position + size
        position += size
    if position != end:
        raise MediaGenerationError("trailing bytes after MP4 boxes")


def _mp4_child(handle, start: int, end: int, wanted: bytes) -> tuple[int, int] | None:
    for box_type, payload_start, box_end in _mp4_boxes(handle, start, end):
        if box_type == wanted:
            return payload_start, box_end
    return None


def _read_mp4_payload(
    handle,
    bounds: tuple[int, int],
    *,
    minimum: int,
    label: str,
    maximum: int = _MAX_MATERIALIZED_MP4_BOX_BYTES,
) -> bytes:
    start, end = bounds
    size = end - start
    if size < minimum:
        raise MediaGenerationError(f"truncated MP4 {label} box")
    if size > maximum:
        raise MediaGenerationError(
            f"MP4 {label} box exceeds the validation memory budget"
        )
    try:
        handle.seek(start)
        payload = handle.read(size)
    except (OSError, MemoryError, OverflowError) as exc:
        raise MediaGenerationError(f"could not read MP4 {label} box") from exc
    if len(payload) != size:
        raise MediaGenerationError(f"could not read MP4 {label} box")
    return payload


def _read_mp4_prefix(handle, bounds: tuple[int, int], *, size: int, label: str) -> bytes:
    """Read only a small fixed prefix from a possibly larger box payload."""

    start, end = bounds
    if end - start < size:
        raise MediaGenerationError(f"truncated MP4 {label} box")
    try:
        handle.seek(start)
        payload = handle.read(size)
    except (OSError, MemoryError, OverflowError) as exc:
        raise MediaGenerationError(f"could not read MP4 {label} box") from exc
    if len(payload) != size:
        raise MediaGenerationError(f"could not read MP4 {label} box")
    return payload


def _parse_avcc(payload: bytes) -> int:
    """Validate an AVCDecoderConfigurationRecord and return its NAL length size."""

    if len(payload) < 7:
        raise MediaGenerationError("truncated MP4 avcC box")
    if payload[0] != 1:
        raise MediaGenerationError("unsupported MP4 avcC configuration version")
    if payload[4] & 0xFC != 0xFC or payload[5] & 0xE0 != 0xE0:
        raise MediaGenerationError("invalid reserved bits in MP4 avcC box")

    length_size_minus_one = payload[4] & 0x03
    if length_size_minus_one == 2:
        raise MediaGenerationError("invalid three-byte AVC NAL length field")
    nal_length_size = length_size_minus_one + 1
    offset = 6

    def read_parameter_sets(
        count: int,
        expected_nal_type: int,
        label: str,
        *,
        allow_empty: bool = False,
    ) -> None:
        nonlocal offset
        if count == 0 and not allow_empty:
            raise MediaGenerationError(f"MP4 avcC box does not contain a {label}")
        for _ in range(count):
            if offset + 2 > len(payload):
                raise MediaGenerationError(f"truncated MP4 avcC {label} length")
            unit_size = struct.unpack(">H", payload[offset : offset + 2])[0]
            offset += 2
            if unit_size == 0 or offset + unit_size > len(payload):
                raise MediaGenerationError(f"truncated MP4 avcC {label}")
            nal_header = payload[offset]
            if nal_header & 0x80 or nal_header & 0x1F != expected_nal_type:
                raise MediaGenerationError(f"invalid MP4 avcC {label}")
            offset += unit_size

    read_parameter_sets(payload[5] & 0x1F, 7, "sequence parameter set")
    if offset >= len(payload):
        raise MediaGenerationError("truncated MP4 avcC picture parameter set count")
    picture_parameter_set_count = payload[offset]
    offset += 1
    read_parameter_sets(picture_parameter_set_count, 8, "picture parameter set")

    # High-profile records may append chroma/bit-depth fields and SPS extensions.
    # FFmpeg commonly omits this optional tail, so validate it only when present.
    if offset < len(payload):
        high_profiles = {44, 83, 86, 100, 110, 118, 122, 128, 134, 135, 138, 139, 144}
        if payload[1] not in high_profiles or len(payload) - offset < 4:
            raise MediaGenerationError("invalid trailing data in MP4 avcC box")
        if (
            payload[offset] & 0xFC != 0xFC
            or payload[offset + 1] & 0xF8 != 0xF8
            or payload[offset + 2] & 0xF8 != 0xF8
        ):
            raise MediaGenerationError("invalid high-profile fields in MP4 avcC box")
        extension_count = payload[offset + 3]
        offset += 4
        read_parameter_sets(
            extension_count,
            13,
            "sequence parameter set extension",
            allow_empty=True,
        )

    if offset != len(payload):
        raise MediaGenerationError("invalid trailing data in MP4 avcC box")
    return nal_length_size


def _parse_avc_sample_descriptions(stsd_payload: bytes) -> list[_AvcSampleDescription]:
    """Parse complete AVC VisualSampleEntry records from an stsd full box."""

    if len(stsd_payload) < 8:
        raise MediaGenerationError("truncated MP4 stsd box")
    if stsd_payload[:4] != b"\0\0\0\0":
        raise MediaGenerationError("unsupported MP4 stsd full-box version or flags")
    entry_count = struct.unpack(">I", stsd_payload[4:8])[0]
    if entry_count == 0:
        raise MediaGenerationError("MP4 stsd box does not contain a sample entry")
    if entry_count > _MAX_AVC_SAMPLE_DESCRIPTIONS:
        raise MediaGenerationError(
            "MP4 stsd entry count exceeds the validation memory budget"
        )

    descriptions: list[_AvcSampleDescription] = []
    entry_start = 8
    for _ in range(entry_count):
        if entry_start + 8 > len(stsd_payload):
            raise MediaGenerationError("truncated MP4 AVC VisualSampleEntry header")
        entry_size, entry_type = struct.unpack(">I4s", stsd_payload[entry_start : entry_start + 8])
        if entry_size < 86 or entry_start + entry_size > len(stsd_payload):
            raise MediaGenerationError("truncated MP4 AVC VisualSampleEntry")
        if entry_type not in {b"avc1", b"avc3"}:
            raise MediaGenerationError("v1 packaging requires an H.264/AVC MP4 video track")

        entry = stsd_payload[entry_start : entry_start + entry_size]
        if entry[8:14] != b"\0" * 6 or struct.unpack(">H", entry[14:16])[0] != 1:
            raise MediaGenerationError("invalid MP4 AVC VisualSampleEntry data reference")
        sample_width, sample_height = struct.unpack(">HH", entry[32:36])
        if sample_width == 0 or sample_height == 0:
            raise MediaGenerationError("MP4 AVC VisualSampleEntry dimensions must be positive")
        if struct.unpack(">H", entry[48:50])[0] != 1:
            raise MediaGenerationError("invalid MP4 AVC VisualSampleEntry frame count")

        entry_handle = io.BytesIO(entry)
        avcc_box: tuple[int, int] | None = None
        for box_type, payload_start, box_end in _mp4_boxes(entry_handle, 86, len(entry)):
            if box_type != b"avcC":
                continue
            if avcc_box is not None:
                raise MediaGenerationError(
                    "MP4 AVC VisualSampleEntry contains duplicate avcC boxes"
                )
            avcc_box = (payload_start, box_end)
        if avcc_box is None:
            raise MediaGenerationError("MP4 AVC VisualSampleEntry does not contain an avcC box")
        avcc_payload = _read_mp4_payload(
            entry_handle,
            avcc_box,
            minimum=7,
            label="avcC",
        )
        nal_length_size = _parse_avcc(avcc_payload)
        descriptions.append(
            _AvcSampleDescription(
                nal_length_size=nal_length_size,
                width=sample_width,
                height=sample_height,
            )
        )
        entry_start += entry_size

    if entry_start != len(stsd_payload):
        raise MediaGenerationError("trailing bytes after MP4 stsd sample entries")
    return descriptions


def _parse_sample_sizes(
    handle,
    bounds: tuple[int, int],
    *,
    mdat_payload_bytes: int,
    minimum_sample_size: int,
) -> _SampleSizeTable:
    """Parse stsz without allocating storage proportional to its sample count."""

    start, end = bounds
    if end - start < 12:
        raise MediaGenerationError("truncated MP4 stsz box")
    try:
        handle.seek(start)
        header = handle.read(12)
    except (OSError, MemoryError, OverflowError) as exc:
        raise MediaGenerationError("could not read MP4 stsz box") from exc
    if len(header) != 12:
        raise MediaGenerationError("could not read MP4 stsz box")
    if header[:4] != b"\0\0\0\0":
        raise MediaGenerationError("unsupported MP4 stsz full-box version or flags")
    default_size, sample_count = struct.unpack(">II", header[4:12])
    if sample_count == 0:
        raise MediaGenerationError("MP4 stsz sample count must be positive")
    if sample_count > _MAX_MP4_VIDEO_SAMPLE_COUNT:
        raise MediaGenerationError(
            "MP4 stsz sample count exceeds the defensive limit of "
            f"{_MAX_MP4_VIDEO_SAMPLE_COUNT}"
        )
    if minimum_sample_size <= 0:
        raise MediaGenerationError("invalid minimum AVC sample size")
    if sample_count > mdat_payload_bytes // minimum_sample_size:
        raise MediaGenerationError(
            "MP4 stsz sample count cannot fit in the available mdat media data"
        )

    expected_size = 12 if default_size else 12 + sample_count * 4
    if end - start != expected_size:
        raise MediaGenerationError("truncated or inconsistent MP4 stsz entries")

    if default_size:
        if default_size < minimum_sample_size:
            raise MediaGenerationError("MP4 AVC video sample size is too small")
        total_size = default_size * sample_count
        if total_size > mdat_payload_bytes:
            raise MediaGenerationError(
                "MP4 stsz sample sizes exceed the available mdat media data"
            )
        return _SampleSizeTable(
            sample_count=sample_count,
            constant_size=default_size,
            entries_start=None,
            total_size=total_size,
        )

    entries_start = start + 12
    table = _SampleSizeTable(
        sample_count=sample_count,
        constant_size=None,
        entries_start=entries_start,
        total_size=0,
    )
    total_size = 0
    for size in table.iter_range(handle, 0, sample_count):
        if size < minimum_sample_size:
            raise MediaGenerationError("MP4 AVC video sample size is too small")
        total_size += size
        if total_size > mdat_payload_bytes:
            raise MediaGenerationError(
                "MP4 stsz sample sizes exceed the available mdat media data"
            )
    return _SampleSizeTable(
        sample_count=sample_count,
        constant_size=None,
        entries_start=entries_start,
        total_size=total_size,
    )


def _read_table_header(handle, bounds: tuple[int, int], *, label: str) -> tuple[int, int, int]:
    """Return ``(entry_count, entries_start, payload_size)`` for a full-box table."""

    start, end = bounds
    if end - start < 8:
        raise MediaGenerationError(f"truncated MP4 {label} box")
    try:
        handle.seek(start)
        header = handle.read(8)
    except (OSError, MemoryError, OverflowError) as exc:
        raise MediaGenerationError(f"could not read MP4 {label} box") from exc
    if len(header) != 8:
        raise MediaGenerationError(f"could not read MP4 {label} box")
    if header[:4] != b"\0\0\0\0":
        raise MediaGenerationError(f"unsupported MP4 {label} full-box version or flags")
    return struct.unpack(">I", header[4:8])[0], start + 8, end - start


def _validate_time_to_sample(
    handle,
    bounds: tuple[int, int],
    *,
    sample_count: int,
) -> int:
    entry_count, entries_start, payload_size = _read_table_header(
        handle, bounds, label="stts"
    )
    if entry_count == 0:
        raise MediaGenerationError("MP4 stts table must contain an entry")
    if entry_count > _MAX_MP4_STTS_ENTRIES:
        raise MediaGenerationError(
            "MP4 stts entry count exceeds the validation table-entry limit"
        )
    if entry_count > sample_count:
        raise MediaGenerationError("MP4 stts entry count exceeds its sample count")
    if payload_size != 8 + entry_count * 8:
        raise MediaGenerationError("truncated or inconsistent MP4 stts entries")
    decoded_samples = 0
    decoded_duration = 0
    for count, delta in _stream_table_entries(
        handle,
        entries_start=entries_start,
        entry_count=entry_count,
        entry_format=">II",
        entry_size=8,
        label="stts",
    ):
        if count == 0 or delta == 0:
            raise MediaGenerationError("MP4 stts entries must be positive")
        decoded_samples += count
        decoded_duration += count * delta
        if decoded_samples > sample_count:
            raise MediaGenerationError("MP4 stts maps more samples than stsz declares")
    if decoded_samples != sample_count:
        raise MediaGenerationError("MP4 stts and stsz sample counts do not match")
    return decoded_duration


def _parse_chunk_offsets(
    handle,
    bounds: tuple[int, int],
    *,
    wide: bool,
    sample_count: int,
) -> _ChunkOffsetTable:
    label = "co64" if wide else "stco"
    entry_count, entries_start, payload_size = _read_table_header(
        handle, bounds, label=label
    )
    width = 8 if wide else 4
    if entry_count == 0:
        raise MediaGenerationError(f"MP4 {label} table must contain an entry")
    if entry_count > _MAX_MP4_CHUNK_OFFSETS:
        raise MediaGenerationError(
            f"MP4 {label} entry count exceeds the validation table-entry limit"
        )
    if entry_count > sample_count:
        raise MediaGenerationError(f"MP4 {label} entry count exceeds its sample count")
    if payload_size != 8 + entry_count * width:
        raise MediaGenerationError(f"truncated or inconsistent MP4 {label} entries")
    return _ChunkOffsetTable(entry_count, entries_start, wide)


def _parse_sample_to_chunk(
    handle,
    bounds: tuple[int, int],
    *,
    chunk_count: int,
    description_count: int,
    sample_count: int,
) -> _SampleToChunkTable:
    entry_count, entries_start, payload_size = _read_table_header(
        handle, bounds, label="stsc"
    )
    if entry_count == 0:
        raise MediaGenerationError("MP4 stsc table must contain an entry")
    if entry_count > _MAX_MP4_STSC_ENTRIES:
        raise MediaGenerationError(
            "MP4 stsc entry count exceeds the validation table-entry limit"
        )
    if entry_count > chunk_count or entry_count > sample_count:
        raise MediaGenerationError("MP4 stsc entry count exceeds its chunk or sample count")
    if payload_size != 8 + entry_count * 12:
        raise MediaGenerationError("truncated or inconsistent MP4 stsc entries")

    table = _SampleToChunkTable(entry_count, entries_start)
    previous_first_chunk = 0
    for entry_index, (first_chunk, samples_per_chunk, description_index) in enumerate(
        table.iter_entries(handle)
    ):
        if entry_index == 0 and first_chunk != 1:
            raise MediaGenerationError("MP4 stsc first chunk must be 1")
        if (
            first_chunk <= previous_first_chunk
            or first_chunk > chunk_count
            or samples_per_chunk == 0
            or samples_per_chunk > sample_count
            or not 1 <= description_index <= description_count
        ):
            raise MediaGenerationError("invalid MP4 stsc entry")
        previous_first_chunk = first_chunk
    return table


def _validate_avc_sample(
    handle,
    *,
    offset: int,
    size: int,
    nal_length_size: int,
) -> None:
    """Validate the length-delimited NAL framing without decoding pixels."""

    sample_end = offset + size
    position = offset
    has_vcl_nal = False
    while position < sample_end:
        if sample_end - position <= nal_length_size:
            raise MediaGenerationError("truncated length-prefixed AVC media sample")
        handle.seek(position)
        length_bytes = handle.read(nal_length_size)
        if len(length_bytes) != nal_length_size:
            raise MediaGenerationError("could not read AVC media sample")
        nal_size = int.from_bytes(length_bytes, "big")
        position += nal_length_size
        if nal_size == 0 or nal_size > sample_end - position:
            raise MediaGenerationError("invalid length-prefixed AVC NAL unit")
        handle.seek(position)
        nal_header = handle.read(1)
        if len(nal_header) != 1:
            raise MediaGenerationError("could not read AVC NAL unit")
        nal_type = nal_header[0] & 0x1F
        if nal_header[0] & 0x80 or not 1 <= nal_type <= 23:
            raise MediaGenerationError("invalid AVC NAL unit header")
        has_vcl_nal = has_vcl_nal or 1 <= nal_type <= 5
        position += nal_size
    if not has_vcl_nal:
        raise MediaGenerationError("AVC video sample does not contain coded picture data")


def _validate_sample_storage(
    handle,
    *,
    sample_sizes: _SampleSizeTable,
    chunk_offsets: _ChunkOffsetTable,
    sample_to_chunk: _SampleToChunkTable,
    descriptions: list[_AvcSampleDescription],
    mdat_ranges: list[tuple[int, int]],
    file_end: int,
) -> None:
    sample_index = 0
    mappings = sample_to_chunk.iter_entries(handle)
    current_mapping = next(mappings)
    next_mapping = next(mappings, None)
    mdat_index = 0
    previous_chunk_end: int | None = None
    for chunk_index, chunk_offset in enumerate(chunk_offsets.iter_offsets(handle), start=1):
        while next_mapping is not None and chunk_index >= next_mapping[0]:
            current_mapping = next_mapping
            next_mapping = next(mappings, None)
        _, samples_per_chunk, description_index = current_mapping
        chunk_sample_end = sample_index + samples_per_chunk
        if chunk_sample_end > sample_sizes.sample_count:
            raise MediaGenerationError("MP4 stsc maps more samples than stsz declares")
        chunk_size = sample_sizes.sum_range(handle, sample_index, chunk_sample_end)
        chunk_end = chunk_offset + chunk_size
        if chunk_offset >= file_end or chunk_end > file_end:
            raise MediaGenerationError("MP4 chunk offset or sample data is outside the file")
        if previous_chunk_end is not None and chunk_offset < previous_chunk_end:
            raise MediaGenerationError(
                "MP4 video chunk offsets must be increasing and non-overlapping"
            )
        while mdat_index < len(mdat_ranges) and mdat_ranges[mdat_index][1] <= chunk_offset:
            mdat_index += 1
        if (
            mdat_index >= len(mdat_ranges)
            or chunk_offset < mdat_ranges[mdat_index][0]
            or chunk_end > mdat_ranges[mdat_index][1]
        ):
            raise MediaGenerationError("MP4 chunk sample data is not contained in an mdat box")

        sample_offset = chunk_offset
        description = descriptions[description_index - 1]
        for size in sample_sizes.iter_range(handle, sample_index, chunk_sample_end):
            _validate_avc_sample(
                handle,
                offset=sample_offset,
                size=size,
                nal_length_size=description.nal_length_size,
            )
            sample_offset += size
        sample_index = chunk_sample_end
        previous_chunk_end = chunk_end

    if sample_index != sample_sizes.sample_count:
        raise MediaGenerationError("MP4 stsc maps fewer samples than stsz declares")


def probe_mp4_video(path: str | Path) -> Mp4VideoMetadata:
    """Validate a local H.264 MP4 with bounded parser memory."""

    try:
        return _probe_mp4_video(path)
    except MediaGenerationError:
        raise
    except MemoryError as exc:
        raise MediaGenerationError(
            "MP4 validation exceeded its defensive memory budget"
        ) from exc


def _probe_mp4_video(path: str | Path) -> Mp4VideoMetadata:
    """Validate and inspect a non-fragmented H.264 MP4 without FFmpeg.

    The package intentionally has no mandatory multimedia dependency. This
    parser validates the AVC sample description/configuration, required sample
    tables, mdat-backed chunk ranges, and length-prefixed NAL framing before it
    returns video geometry and timing. Validation uses a documented 16 MiB
    parser-memory budget, caps a video track at 10,000,000 samples, and streams
    stts, stsz, stsc, stco, and co64 entries in bounded blocks. Chunk offsets
    must describe increasing, non-overlapping media ranges so overlap checks
    need no count-sized allocation. Unsupported layouts are rejected rather
    than guessed.
    """

    source = Path(path)
    if not source.is_file():
        raise FileNotFoundError(source)
    if source.suffix.lower() != ".mp4":
        raise ValueError("primary video must use an .mp4 extension")

    with source.open("rb") as handle:
        file_end = source.stat().st_size
        moov: tuple[int, int] | None = None
        mdat_ranges: list[tuple[int, int]] = []
        for box_type, payload_start, box_end in _mp4_boxes(handle, 0, file_end):
            if box_type == b"moov":
                if moov is not None:
                    raise MediaGenerationError("MP4 contains duplicate moov boxes")
                moov = (payload_start, box_end)
            elif box_type == b"mdat":
                if len(mdat_ranges) >= _MAX_MDAT_RANGES:
                    raise MediaGenerationError(
                        "MP4 mdat box count exceeds the validation memory budget"
                    )
                mdat_ranges.append((payload_start, box_end))
        if moov is None:
            raise MediaGenerationError("MP4 does not contain a moov box")
        if not mdat_ranges:
            raise MediaGenerationError("MP4 does not contain an mdat box")
        if not any(start < end for start, end in mdat_ranges):
            raise MediaGenerationError("MP4 mdat boxes do not contain media data")
        mdat_payload_bytes = sum(end - start for start, end in mdat_ranges)

        for box_type, trak_start, trak_end in _mp4_boxes(handle, *moov):
            if box_type != b"trak":
                continue
            mdia = _mp4_child(handle, trak_start, trak_end, b"mdia")
            tkhd = _mp4_child(handle, trak_start, trak_end, b"tkhd")
            if mdia is None or tkhd is None:
                continue
            hdlr = _mp4_child(handle, *mdia, b"hdlr")
            mdhd = _mp4_child(handle, *mdia, b"mdhd")
            minf = _mp4_child(handle, *mdia, b"minf")
            if hdlr is None or mdhd is None or minf is None:
                continue
            hdlr_payload = _read_mp4_prefix(handle, hdlr, size=12, label="hdlr")
            if hdlr_payload[8:12] != b"vide":
                continue

            tkhd_version = _read_mp4_prefix(handle, tkhd, size=1, label="tkhd")[0]
            if tkhd_version == 0:
                if tkhd[1] - tkhd[0] != 84:
                    raise MediaGenerationError("invalid version 0 MP4 tkhd box size")
                tkhd_size = 84
            elif tkhd_version == 1:
                if tkhd[1] - tkhd[0] != 96:
                    raise MediaGenerationError("invalid version 1 MP4 tkhd box size")
                tkhd_size = 96
            else:
                raise MediaGenerationError("unsupported MP4 tkhd version")
            tkhd_payload = _read_mp4_payload(
                handle,
                tkhd,
                minimum=tkhd_size,
                maximum=tkhd_size,
                label="tkhd",
            )
            width_fixed, height_fixed = struct.unpack(">II", tkhd_payload[-8:])
            width = width_fixed >> 16
            height = height_fixed >> 16

            mdhd_version = _read_mp4_prefix(handle, mdhd, size=1, label="mdhd")[0]
            if mdhd_version == 0:
                if mdhd[1] - mdhd[0] != 24:
                    raise MediaGenerationError("invalid version 0 MP4 mdhd box size")
                mdhd_size = 24
            elif mdhd_version == 1:
                if mdhd[1] - mdhd[0] != 36:
                    raise MediaGenerationError("invalid version 1 MP4 mdhd box size")
                mdhd_size = 36
            else:
                raise MediaGenerationError("unsupported MP4 mdhd version")
            mdhd_payload = _read_mp4_payload(
                handle,
                mdhd,
                minimum=mdhd_size,
                maximum=mdhd_size,
                label="mdhd",
            )
            if mdhd_version == 0:
                timescale, duration = struct.unpack(">II", mdhd_payload[12:20])
            else:
                timescale, duration = struct.unpack(">IQ", mdhd_payload[20:32])

            stbl = _mp4_child(handle, *minf, b"stbl")
            if stbl is None:
                raise MediaGenerationError("MP4 video track does not contain an stbl box")
            wanted_tables = {b"stsd", b"stts", b"stsc", b"stsz", b"stco", b"co64"}
            stbl_children: dict[bytes, tuple[int, int]] = {}
            for child_type, child_start, child_end in _mp4_boxes(handle, *stbl):
                if child_type not in wanted_tables:
                    continue
                if child_type in stbl_children:
                    raise MediaGenerationError(
                        f"MP4 video track contains duplicate {child_type.decode()} boxes"
                    )
                stbl_children[child_type] = (child_start, child_end)

            def required_table(table_type: bytes) -> tuple[int, int]:
                result = stbl_children.get(table_type)
                if result is None:
                    raise MediaGenerationError(
                        f"MP4 video track does not contain a {table_type.decode()} box"
                    )
                return result

            stsd = required_table(b"stsd")
            stts = required_table(b"stts")
            stsc = required_table(b"stsc")
            stsz = required_table(b"stsz")
            stco = stbl_children.get(b"stco")
            co64 = stbl_children.get(b"co64")
            if (stco is None) == (co64 is None):
                raise MediaGenerationError(
                    "MP4 video track must contain exactly one stco or co64 box"
                )

            stsd_payload = _read_mp4_payload(handle, stsd, minimum=8, label="stsd")
            descriptions = _parse_avc_sample_descriptions(stsd_payload)
            if any(
                description.width << 16 != width_fixed
                or description.height << 16 != height_fixed
                for description in descriptions
            ):
                raise MediaGenerationError(
                    "MP4 AVC sample-entry dimensions do not match the track dimensions"
                )
            sample_sizes = _parse_sample_sizes(
                handle,
                stsz,
                mdat_payload_bytes=mdat_payload_bytes,
                minimum_sample_size=min(
                    description.nal_length_size + 1 for description in descriptions
                ),
            )
            frame_count = sample_sizes.sample_count
            sample_duration = _validate_time_to_sample(
                handle,
                stts,
                sample_count=frame_count,
            )
            if sample_duration != duration:
                raise MediaGenerationError("MP4 stts duration does not match mdhd duration")

            chunk_offset_box = co64 if co64 is not None else stco
            if chunk_offset_box is None:
                raise MediaGenerationError("MP4 video track lacks chunk offsets")
            chunk_offsets = _parse_chunk_offsets(
                handle,
                chunk_offset_box,
                wide=co64 is not None,
                sample_count=frame_count,
            )
            sample_to_chunk = _parse_sample_to_chunk(
                handle,
                stsc,
                chunk_count=chunk_offsets.entry_count,
                description_count=len(descriptions),
                sample_count=frame_count,
            )
            _validate_sample_storage(
                handle,
                sample_sizes=sample_sizes,
                chunk_offsets=chunk_offsets,
                sample_to_chunk=sample_to_chunk,
                descriptions=descriptions,
                mdat_ranges=mdat_ranges,
                file_end=file_end,
            )

            if width <= 0 or height <= 0 or timescale <= 0 or duration <= 0 or frame_count <= 0:
                raise MediaGenerationError("MP4 video metadata must be positive")
            duration_ns = (duration * 1_000_000_000 + timescale // 2) // timescale
            frame_rate = frame_count * timescale / duration
            return Mp4VideoMetadata(
                width=width,
                height=height,
                frame_rate=frame_rate,
                duration_ns=duration_ns,
                frame_count=frame_count,
                codec="h264",
            )

    raise MediaGenerationError("MP4 does not contain a supported video track")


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
