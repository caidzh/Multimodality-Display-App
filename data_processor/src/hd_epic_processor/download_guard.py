"""Fail-closed size checks for manually selected HD-EPIC files.

This module intentionally performs no network transfer. It can be placed in
front of an official, user-authorized download workflow after the user has
accepted the dataset license and obtained the expected byte count.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Mapping, Optional

from .errors import DownloadSizeError


DEFAULT_MAX_DOWNLOAD_BYTES = 512 * 1024 * 1024


def parse_byte_size(value: str) -> int:
    """Parse a non-negative byte size such as ``512MiB`` or ``1.5 GB``."""

    text = value.strip().replace(" ", "").upper()
    units = {
        "": 1,
        "B": 1,
        "KB": 1_000,
        "MB": 1_000_000,
        "GB": 1_000_000_000,
        "KIB": 1 << 10,
        "MIB": 1 << 20,
        "GIB": 1 << 30,
    }
    suffix = next((item for item in sorted(units, key=len, reverse=True) if text.endswith(item)), None)
    if suffix is None:
        raise ValueError(f"unsupported size unit: {value!r}")
    number_text = text[: -len(suffix)] if suffix else text
    try:
        number = float(number_text)
    except ValueError as exc:
        raise ValueError(f"invalid byte size: {value!r}") from exc
    if number < 0 or not number < float("inf"):
        raise ValueError("byte size must be finite and non-negative")
    return int(number * units[suffix])


@dataclass(frozen=True)
class DownloadSizeGuard:
    """Authorize one known-size file, never a dataset/archive wildcard."""

    max_bytes: int = DEFAULT_MAX_DOWNLOAD_BYTES
    require_known_size: bool = True

    def __post_init__(self) -> None:
        if not isinstance(self.max_bytes, int) or isinstance(self.max_bytes, bool) or self.max_bytes <= 0:
            raise ValueError("max_bytes must be a positive integer")

    def check(self, expected_bytes: Optional[int], *, label: str = "file") -> int:
        if expected_bytes is None:
            if self.require_known_size:
                raise DownloadSizeError(
                    f"refusing {label}: expected size is unknown; obtain Content-Length or official size first"
                )
            return 0
        if not isinstance(expected_bytes, int) or isinstance(expected_bytes, bool) or expected_bytes < 0:
            raise DownloadSizeError(f"refusing {label}: expected size is invalid")
        if expected_bytes > self.max_bytes:
            raise DownloadSizeError(
                f"refusing {label}: expected {expected_bytes} bytes exceeds configured limit {self.max_bytes} bytes"
            )
        return expected_bytes

    def check_headers(self, headers: Mapping[str, str], *, label: str = "file") -> int:
        value = next((header_value for key, header_value in headers.items() if key.lower() == "content-length"), None)
        if value is None:
            return self.check(None, label=label)
        try:
            size = int(value)
        except ValueError as exc:
            raise DownloadSizeError(f"refusing {label}: invalid Content-Length {value!r}") from exc
        return self.check(size, label=label)
