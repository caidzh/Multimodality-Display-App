"""Command-line interface for generation, validation, preview, and safety checks."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
from typing import Sequence

from .download_guard import DownloadSizeGuard, parse_byte_size
from .errors import ProcessorError
from .packager import MockEpisodeConfig, generate_mock_episode, package_hd_epic_episode
from .timestamps import timestamp_to_ns
from .tracking import download_hd_epic_tracking_data
from .validator import validate_episode


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="hd-epic-processor",
        description="Build and validate portable multimodal replay episodes with guarded HD-EPIC subset downloads.",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    generate = subparsers.add_parser("generate-mock", help="generate a clearly synthetic six-input episode")
    generate.add_argument("--output", type=Path, required=True, help="new episode directory (must not already exist)")
    generate.add_argument(
        "--media-backend",
        choices=("auto", "ffmpeg", "stdlib"),
        default="stdlib",
        help="stdlib (default) writes CPU-decodable Y4M; ffmpeg is an explicit H.264 packaging experiment",
    )
    generate.add_argument("--ffmpeg", default="ffmpeg", help="FFmpeg executable name or path")
    generate.add_argument("--episode-id", default=MockEpisodeConfig.episode_id)

    package = subparsers.add_parser(
        "package-hd-epic",
        help="package one local HD-EPIC MP4 plus supported official annotations",
    )
    package.add_argument("--output", type=Path, required=True, help="new episode directory")
    package.add_argument("--video", type=Path, required=True, help="local H.264 MP4 source")
    package.add_argument("--narrations", type=Path, required=True, help="official narration .pkl, CSV, or JSON")
    package.add_argument("--movement-associations", type=Path, required=True, help="official assoc_info.json")
    package.add_argument("--movement-masks", type=Path, required=True, help="official mask_info.json")
    package.add_argument("--video-id", help="source video id; defaults to the MP4 filename stem")
    package.add_argument(
        "--tracking-data",
        type=Path,
        help="downloaded minimal tracking directory containing trajectory and calibration",
    )
    package.add_argument(
        "--mp4-to-vrs-time-map",
        type=Path,
        help="official *_mp4_to_vrs_time_ns.csv (required with --tracking-data)",
    )
    package.add_argument("--native-calibration-width", type=int, default=2880)
    package.add_argument("--native-calibration-height", type=int, default=2880)

    download_tracking = subparsers.add_parser(
        "download-tracking-data",
        help="range-download only camera calibration and closed-loop pose for one HD-EPIC video",
    )
    download_tracking.add_argument("--video-id", required=True, help="official video id, e.g. P01-20240202-110250")
    download_tracking.add_argument("--output", type=Path, required=True, help="new tracking source directory")
    download_tracking.add_argument(
        "--max-download",
        default="64MiB",
        help="maximum total compressed size of selected ZIP members (default: 64MiB)",
    )
    download_tracking.add_argument("--timeout", type=float, default=300.0, help="per-request timeout in seconds")

    validate = subparsers.add_parser("validate", help="validate a processed episode and all referenced assets")
    validate.add_argument("episode", type=Path)
    validate.add_argument(
        "--require-all-input-types",
        action="store_true",
        help="also require the timeline to exercise all six protocol types",
    )

    preview = subparsers.add_parser(
        "preview-annotations",
        help="preview supported bbox annotations over a processed episode's H.264 video",
    )
    preview.add_argument("episode", type=Path, help="processed episode directory")
    preview.add_argument(
        "--start",
        default="auto",
        help="start time in seconds, or 'auto' to seek near the first supported annotation (default)",
    )
    preview.add_argument("--duration", type=float, help="maximum preview duration in seconds")
    preview.add_argument("--show", action="store_true", help="open an interactive OpenCV window")
    preview.add_argument("--output", type=Path, help="write a new annotated MP4 (existing files are refused)")
    preview.add_argument(
        "--show-text",
        action="store_true",
        help="also overlay active timeline TEXT events (bbox labels are always drawn)",
    )
    preview.add_argument(
        "--label",
        action="append",
        dest="labels",
        metavar="LABEL",
        help="include only this exact label; repeat to include more than one",
    )

    normalize = subparsers.add_parser("normalize-timestamp", help="convert an explicit timestamp unit to nanoseconds")
    normalize.add_argument("value")
    normalize.add_argument("--unit", default="seconds", choices=("ns", "us", "ms", "seconds", "clock"))
    normalize.add_argument("--origin-ns", type=int, default=0)

    size = subparsers.add_parser(
        "check-download-size",
        help="check a known official file size; this command performs no network access or download",
    )
    size.add_argument("--expected", required=True, help="expected size, for example 240MiB")
    size.add_argument("--max", dest="maximum", default="512MiB", help="configured per-file limit")
    size.add_argument("--label", default="selected HD-EPIC file")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _parser()
    args = parser.parse_args(argv)
    try:
        if args.command == "generate-mock":
            config = MockEpisodeConfig(episode_id=args.episode_id)
            report = generate_mock_episode(
                args.output,
                config=config,
                media_backend=args.media_backend,
                ffmpeg_executable=args.ffmpeg,
            )
            print(
                json.dumps(
                    {
                        "valid": True,
                        "episode_dir": str(report.episode_dir),
                        "episode_id": report.manifest["episode_id"],
                        "event_count": report.event_count,
                        "media_backend": report.manifest["provenance"].get("media_generation_backend"),
                        "primary_video": report.manifest["primary_video"]["path"],
                    },
                    sort_keys=True,
                )
            )
            return 0
        if args.command == "package-hd-epic":
            report = package_hd_epic_episode(
                args.output,
                video_path=args.video,
                narration_path=args.narrations,
                movement_association_path=args.movement_associations,
                movement_mask_path=args.movement_masks,
                video_id=args.video_id,
                tracking_source_dir=args.tracking_data,
                time_alignment_path=args.mp4_to_vrs_time_map,
                native_calibration_width=args.native_calibration_width,
                native_calibration_height=args.native_calibration_height,
            )
            counts: dict[str, int] = {}
            for event in report.events:
                event_type = str(event["type"])
                counts[event_type] = counts.get(event_type, 0) + 1
            print(
                json.dumps(
                    {
                        "valid": True,
                        "episode_dir": str(report.episode_dir),
                        "episode_id": report.manifest["episode_id"],
                        "event_count": report.event_count,
                        "event_types": counts,
                        "primary_video": report.manifest["primary_video"]["path"],
                        "tracking_data": "tracking_data" in report.manifest,
                    },
                    sort_keys=True,
                )
            )
            return 0
        if args.command == "download-tracking-data":
            report = download_hd_epic_tracking_data(
                args.video_id,
                args.output,
                maximum_compressed_bytes=parse_byte_size(args.max_download),
                timeout_seconds=args.timeout,
            )
            print(
                json.dumps(
                    {
                        "downloaded": True,
                        "video_id": report.video_id,
                        "participant_id": report.participant_id,
                        "multi_slam_sequence_id": report.sequence_id,
                        "output_dir": str(report.output_dir),
                        "archive_size_bytes": report.archive_size_bytes,
                        "selected_compressed_bytes": report.selected_compressed_bytes,
                        "extracted_bytes": report.extracted_bytes,
                    },
                    sort_keys=True,
                )
            )
            return 0
        if args.command == "validate":
            report = validate_episode(args.episode, require_all_input_types=args.require_all_input_types)
            print(
                json.dumps(
                    {
                        "valid": True,
                        "episode_dir": str(report.episode_dir),
                        "episode_id": report.manifest["episode_id"],
                        "event_count": report.event_count,
                        "checked_asset_count": len(report.checked_assets),
                    },
                    sort_keys=True,
                )
            )
            return 0
        if args.command == "preview-annotations":
            start: str | float
            if args.start == "auto":
                start = "auto"
            else:
                try:
                    start = float(args.start)
                except ValueError as exc:
                    raise ValueError("--start must be 'auto' or a number of seconds") from exc

            # Keep OpenCV and the preview implementation off the import path for
            # the processor's dependency-free generation and validation commands.
            from .preview import preview_annotations

            summary = preview_annotations(
                args.episode,
                start=start,
                duration=args.duration,
                show=args.show,
                output=args.output,
                show_text=args.show_text,
                labels=args.labels,
            )
            print(json.dumps(summary.to_dict(), sort_keys=True))
            return 0
        if args.command == "normalize-timestamp":
            normalized = timestamp_to_ns(args.value, args.unit) - args.origin_ns
            if normalized < 0:
                raise ValueError("timestamp precedes --origin-ns")
            print(json.dumps({"source_pts_ns": normalized}))
            return 0
        if args.command == "check-download-size":
            expected = parse_byte_size(args.expected)
            maximum = parse_byte_size(args.maximum)
            DownloadSizeGuard(maximum).check(expected, label=args.label)
            print(
                json.dumps(
                    {
                        "allowed": True,
                        "expected_bytes": expected,
                        "max_bytes": maximum,
                        "network_access_performed": False,
                    },
                    sort_keys=True,
                )
            )
            return 0
    except (ProcessorError, FileExistsError, FileNotFoundError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    parser.error(f"unknown command: {args.command}")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
