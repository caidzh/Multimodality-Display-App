"""Domain-specific exceptions with actionable messages."""


class ProcessorError(Exception):
    """Base error raised by this package."""


class EpisodeValidationError(ProcessorError):
    """Raised when a processed episode violates the v1 protocol."""


class DownloadSizeError(ProcessorError):
    """Raised when a proposed dataset transfer is unsafe or too large."""


class MediaGenerationError(ProcessorError):
    """Raised when media extraction or generation fails."""


class AnnotationAdapterError(ProcessorError):
    """Raised when a known HD-EPIC annotation row is malformed."""


class TrackingDataError(ProcessorError):
    """Raised when HD-EPIC calibration, pose, or time-alignment data is invalid."""
