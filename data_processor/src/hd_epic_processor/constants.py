"""Versioned protocol constants shared by the processor and application."""

from enum import Enum


SCHEMA_VERSION = 1


class InputType(str, Enum):
    """The complete, frozen v1 application input vocabulary."""

    PRIMARY_VIDEO = "PRIMARY_VIDEO"
    ANNOTATION = "ANNOTATION"
    TEXT = "TEXT"
    IMAGE = "IMAGE"
    PROMPT_VIDEO = "PROMPT_VIDEO"
    AUDIO = "AUDIO"


INPUT_TYPES = tuple(item.value for item in InputType)
ANNOTATION_PRIMITIVES = ("bbox", "mask", "point", "arrow", "polyline", "region", "anchor")
COORDINATE_SPACES = ("video_uv", "video_pixel", "view_space", "world")
TEXT_PRESENTATIONS = ("visual", "speech", "both")
IMAGE_FORMATS = ("png", "jpeg", "webp")
