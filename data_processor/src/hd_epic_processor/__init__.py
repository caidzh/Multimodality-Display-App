"""Create and validate portable multimodal replay episodes.

The package has no runtime dependencies outside the Python standard library.
"""

from .constants import INPUT_TYPES, SCHEMA_VERSION, InputType
from .errors import DownloadSizeError, EpisodeValidationError, MediaGenerationError, TrackingDataError
from .packager import MockEpisodeConfig, generate_mock_episode, package_hd_epic_episode
from .tracking import (
    download_hd_epic_tracking_data,
    write_camera_tracking_data,
)
from .validator import ValidationReport, validate_episode

__all__ = [
    "download_hd_epic_tracking_data",
    "write_camera_tracking_data",
    "DownloadSizeError",
    "EpisodeValidationError",
    "INPUT_TYPES",
    "InputType",
    "MediaGenerationError",
    "MockEpisodeConfig",
    "SCHEMA_VERSION",
    "TrackingDataError",
    "ValidationReport",
    "generate_mock_episode",
    "package_hd_epic_episode",
    "validate_episode",
]

__version__ = "0.1.0"
