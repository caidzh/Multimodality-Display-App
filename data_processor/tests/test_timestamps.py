from decimal import Decimal

import pytest

from hd_epic_processor.timestamps import (
    TimestampNormalizer,
    clock_timestamp_to_ns,
    milliseconds_to_ns,
    pts_to_ns,
    seconds_to_ns,
    timestamp_to_ns,
)


def test_decimal_seconds_to_nanoseconds() -> None:
    assert seconds_to_ns(Decimal("1.234567891")) == 1_234_567_891


def test_float_conversion_is_deterministic() -> None:
    assert seconds_to_ns(0.1) == 100_000_000


def test_half_nanosecond_rounds_up() -> None:
    assert seconds_to_ns("0.0000000005") == 1


def test_hd_epic_clock_timestamp() -> None:
    assert clock_timestamp_to_ns("01:02:03.004005006") == 3_723_004_005_006


def test_clock_timestamp_accepts_comma_decimal() -> None:
    assert clock_timestamp_to_ns("00:00:01,250") == 1_250_000_000


def test_clock_timestamp_rejects_invalid_minutes() -> None:
    with pytest.raises(ValueError):
        clock_timestamp_to_ns("00:61:00.000")


def test_pts_time_base_conversion() -> None:
    assert pts_to_ns(45, "1/30") == 1_500_000_000


def test_millisecond_conversion() -> None:
    assert milliseconds_to_ns("12.5") == 12_500_000
    assert timestamp_to_ns("12.5", "ms") == 12_500_000


def test_nanosecond_unit_requires_integral_value() -> None:
    with pytest.raises(ValueError):
        timestamp_to_ns("1.5", "ns")


def test_normalizer_rebases_to_zero() -> None:
    normalizer = TimestampNormalizer.from_value("00:00:10.000", "clock")
    assert normalizer.normalize("00:00:10.250", "clock") == 250_000_000


def test_normalizer_rejects_preroll_unless_clamped() -> None:
    normalizer = TimestampNormalizer(2_000)
    with pytest.raises(ValueError):
        normalizer.normalize_ns(1_000)
    assert normalizer.normalize_ns(1_000, clamp=True) == 0
