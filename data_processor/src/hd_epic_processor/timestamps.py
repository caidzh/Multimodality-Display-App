"""Normalize heterogeneous media timestamps onto an episode nanosecond clock."""

from __future__ import annotations

from dataclasses import dataclass
from decimal import Decimal, InvalidOperation, ROUND_HALF_UP
from fractions import Fraction
import re
from typing import Union


NANOSECONDS_PER_SECOND = 1_000_000_000
_CLOCK_RE = re.compile(
    r"^(?P<hours>\d+):(?P<minutes>[0-5]\d):(?P<seconds>[0-5]\d)(?:[.,](?P<fraction>\d{1,9}))?$"
)
Number = Union[int, float, Decimal, str]


def seconds_to_ns(value: Number) -> int:
    """Convert seconds to nanoseconds using decimal, half-up rounding.

    Strings are preferred for source metadata because they avoid binary floating
    point ambiguity. Negative values are supported for pre-roll calculations.
    """

    try:
        seconds = Decimal(str(value))
    except (InvalidOperation, ValueError) as exc:
        raise ValueError(f"invalid seconds value: {value!r}") from exc
    if not seconds.is_finite():
        raise ValueError("timestamp must be finite")
    return int((seconds * NANOSECONDS_PER_SECOND).to_integral_value(rounding=ROUND_HALF_UP))


def milliseconds_to_ns(value: Number) -> int:
    return seconds_to_ns(Decimal(str(value)) / 1_000)


def microseconds_to_ns(value: Number) -> int:
    return seconds_to_ns(Decimal(str(value)) / 1_000_000)


def clock_timestamp_to_ns(value: str) -> int:
    """Parse an HD-EPIC-style ``HH:MM:SS.sss`` timestamp."""

    match = _CLOCK_RE.fullmatch(value.strip())
    if match is None:
        raise ValueError(f"invalid clock timestamp: {value!r}")
    fraction_text = (match.group("fraction") or "").ljust(9, "0")
    whole_seconds = (
        int(match.group("hours")) * 3_600
        + int(match.group("minutes")) * 60
        + int(match.group("seconds"))
    )
    return whole_seconds * NANOSECONDS_PER_SECOND + int(fraction_text or 0)


def pts_to_ns(pts: int, time_base: Union[str, Fraction]) -> int:
    """Convert an integer media PTS and rational time base to nanoseconds."""

    base = Fraction(time_base)
    value = Fraction(pts) * base * NANOSECONDS_PER_SECOND
    # PTS values should normally map exactly. Half-away-from-zero makes the
    # unavoidable fractional case deterministic.
    sign = -1 if value < 0 else 1
    absolute = abs(value)
    quotient, remainder = divmod(absolute.numerator, absolute.denominator)
    if remainder * 2 >= absolute.denominator:
        quotient += 1
    return sign * quotient


def timestamp_to_ns(value: Number, unit: str = "seconds") -> int:
    """Convert a timestamp with an explicit unit.

    Accepted units are ``ns``, ``us``, ``ms``, ``s``/``seconds``, and
    ``clock`` for ``HH:MM:SS[.fraction]`` values.
    """

    normalized = unit.strip().lower()
    if normalized in {"ns", "nanosecond", "nanoseconds"}:
        if isinstance(value, bool):
            raise ValueError("boolean is not a timestamp")
        decimal_value = Decimal(str(value))
        integral = decimal_value.to_integral_value()
        if decimal_value != integral:
            raise ValueError("nanosecond timestamps must be integers")
        return int(integral)
    if normalized in {"us", "microsecond", "microseconds"}:
        return microseconds_to_ns(value)
    if normalized in {"ms", "millisecond", "milliseconds"}:
        return milliseconds_to_ns(value)
    if normalized in {"s", "second", "seconds"}:
        return seconds_to_ns(value)
    if normalized in {"clock", "hh:mm:ss"}:
        return clock_timestamp_to_ns(str(value))
    raise ValueError(f"unsupported timestamp unit: {unit!r}")


@dataclass(frozen=True)
class TimestampNormalizer:
    """Map absolute source time to an episode timeline beginning at zero."""

    origin_ns: int

    @classmethod
    def from_value(cls, value: Number, unit: str = "seconds") -> "TimestampNormalizer":
        return cls(timestamp_to_ns(value, unit))

    def normalize_ns(self, source_ns: int, *, clamp: bool = False) -> int:
        result = int(source_ns) - self.origin_ns
        if result < 0 and not clamp:
            raise ValueError("source timestamp precedes the selected episode origin")
        return max(result, 0) if clamp else result

    def normalize(self, value: Number, unit: str = "seconds", *, clamp: bool = False) -> int:
        return self.normalize_ns(timestamp_to_ns(value, unit), clamp=clamp)
