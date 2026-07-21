import pytest

from hd_epic_processor.download_guard import DownloadSizeGuard, parse_byte_size
from hd_epic_processor.errors import DownloadSizeError


def test_parse_binary_and_decimal_sizes() -> None:
    assert parse_byte_size("1.5 MiB") == 1_572_864
    assert parse_byte_size("2MB") == 2_000_000
    assert parse_byte_size("123") == 123


def test_guard_accepts_one_known_small_file() -> None:
    guard = DownloadSizeGuard(max_bytes=1_000)
    assert guard.check(999, label="annotation JSON") == 999


def test_guard_refuses_oversize_file() -> None:
    with pytest.raises(DownloadSizeError, match="exceeds configured limit"):
        DownloadSizeGuard(max_bytes=100).check(101, label="video")


def test_guard_fails_closed_for_unknown_size() -> None:
    with pytest.raises(DownloadSizeError, match="expected size is unknown"):
        DownloadSizeGuard(max_bytes=100).check(None)


def test_guard_checks_content_length_case_insensitively() -> None:
    assert DownloadSizeGuard(max_bytes=100).check_headers({"content-length": "42"}) == 42


def test_guard_refuses_missing_or_invalid_content_length() -> None:
    guard = DownloadSizeGuard(max_bytes=100)
    with pytest.raises(DownloadSizeError):
        guard.check_headers({})
    with pytest.raises(DownloadSizeError):
        guard.check_headers({"Content-Length": "many"})
