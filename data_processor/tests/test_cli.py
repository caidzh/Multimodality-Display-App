import json

from hd_epic_processor.cli import main


def test_generate_and_validate_cli(tmp_path, capsys) -> None:
    episode = tmp_path / "cli-episode"
    assert main(["generate-mock", "--output", str(episode), "--media-backend", "stdlib"]) == 0
    generated = json.loads(capsys.readouterr().out)
    assert generated["valid"] is True
    assert generated["media_backend"] == "stdlib"

    assert main(["validate", str(episode), "--require-all-input-types"]) == 0
    validated = json.loads(capsys.readouterr().out)
    assert validated["event_count"] == 7


def test_size_check_cli_performs_no_network_access(capsys) -> None:
    assert main(["check-download-size", "--expected", "10MiB", "--max", "20MiB"]) == 0
    result = json.loads(capsys.readouterr().out)
    assert result["allowed"] is True
    assert result["network_access_performed"] is False


def test_size_check_cli_refuses_large_file(capsys) -> None:
    assert main(["check-download-size", "--expected", "21MiB", "--max", "20MiB"]) == 2
    assert "exceeds configured limit" in capsys.readouterr().err


def test_timestamp_cli(capsys) -> None:
    assert main(["normalize-timestamp", "00:00:02.250", "--unit", "clock", "--origin-ns", "2000000000"]) == 0
    assert json.loads(capsys.readouterr().out) == {"source_pts_ns": 250_000_000}
