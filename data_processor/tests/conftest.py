from pathlib import Path
import sys

import pytest


SRC = Path(__file__).resolve().parents[1] / "src"
sys.path.insert(0, str(SRC))

from hd_epic_processor.packager import generate_mock_episode  # noqa: E402


@pytest.fixture()
def episode_dir(tmp_path: Path) -> Path:
    path = tmp_path / "episode"
    generate_mock_episode(path, media_backend="stdlib")
    return path
