"""Create and validate portable multimodal replay episodes.

The package has no runtime dependencies outside the Python standard library.
"""

from .constants import INPUT_TYPES, SCHEMA_VERSION, InputType
from .errors import DownloadSizeError, EpisodeValidationError, MediaGenerationError
from .packager import MockEpisodeConfig, generate_mock_episode
from .validator import ValidationReport, validate_episode

__all__ = [
    "DownloadSizeError",
    "EpisodeValidationError",
    "INPUT_TYPES",
    "InputType",
    "MediaGenerationError",
    "MockEpisodeConfig",
    "SCHEMA_VERSION",
    "ValidationReport",
    "generate_mock_episode",
    "validate_episode",
]

__version__ = "0.1.0"
