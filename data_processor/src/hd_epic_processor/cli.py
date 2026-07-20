"""Command-line interface for generation, validation, and safety checks."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
from typing import Sequence

from .download_guard import DownloadSizeGuard, parse_byte_size
from .errors import ProcessorError
from .packager import MockEpisodeConfig, generate_mock_episode
from .timestamps import timestamp_to_ns
from .validator import validate_episode


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="hd-epic-processor",
        description="Build and validate portable multimodal replay episodes without downloading HD-EPIC.",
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

    validate = subparsers.add_parser("validate", help="validate a processed episode and all referenced assets")
    validate.add_argument("episode", type=Path)
    validate.add_argument(
        "--require-all-input-types",
        action="store_true",
        help="also require the timeline to exercise all six protocol types",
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
