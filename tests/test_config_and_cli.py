"""Tests for the shared config module, version single-sourcing, and the config/doctor CLI."""

from __future__ import annotations

import argparse
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import deckvox_config
import deckvox_version
import dictation_daemon
import voice_cli
import voice_server


class TestConfigValidation(unittest.TestCase):
    def test_valid_config_has_no_issues(self) -> None:
        data = {
            "server": {"host": "127.0.0.1", "port": 8765, "num_threads": 4, "lazy_load": True},
            "dictation": {
                "mode": "hybrid",
                "button": "L4",
                "cancel_button": "R4",
                "vad_threshold": 0.45,
                "preroll_frames": 15,
                "log_transcripts": False,
            },
            "vocabulary": {"deck vox": "Deckvox"},
        }
        self.assertEqual(deckvox_config.validate_config_data(data), [])

    def test_unknown_keys_and_sections_warn(self) -> None:
        issues = deckvox_config.validate_config_data(
            {"dictation": {"hud_positon": "top"}, "bogus": {"x": 1}}
        )
        levels = {i.level for i in issues}
        self.assertEqual(levels, {"warning"})
        self.assertTrue(any(i.key == "hud_positon" for i in issues))
        self.assertTrue(any(i.section == "bogus" for i in issues))

    def test_invalid_values_are_errors(self) -> None:
        issues = deckvox_config.validate_config_data(
            {
                "server": {"port": 70000, "num_threads": 0, "lazy_load": "maybe"},
                "dictation": {
                    "mode": "sometimes",
                    "vad_threshold": 1.5,
                    "preroll_frames": True,
                    "hud_position": "middle",
                },
                "vocabulary": {"ok": 3},
            }
        )
        errors = {(i.section, i.key) for i in issues if i.level == "error"}
        self.assertIn(("server", "port"), errors)
        self.assertIn(("server", "num_threads"), errors)
        self.assertIn(("dictation", "mode"), errors)
        self.assertIn(("dictation", "vad_threshold"), errors)
        self.assertIn(("dictation", "preroll_frames"), errors)
        self.assertIn(("dictation", "hud_position"), errors)
        self.assertIn(("vocabulary", "ok"), errors)

    def test_validate_file_reports_invalid_toml(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "config.toml"
            path.write_text("[dictation\nmode = 'hybrid'\n", encoding="utf-8")
            issues = deckvox_config.validate_config_file(path)
            self.assertEqual(len(issues), 1)
            self.assertEqual(issues[0].level, "error")
            self.assertIn("invalid TOML", issues[0].message)

    def test_validate_missing_file_is_clean(self) -> None:
        self.assertEqual(deckvox_config.validate_config_file(Path("/nonexistent/deckvox.toml")), [])


class TestConfigCli(unittest.TestCase):
    def test_config_check_exits_nonzero_on_errors(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "config.toml"
            path.write_text('[dictation]\nmode = "wrong"\n', encoding="utf-8")
            with patch.dict(os.environ, {"DECKVOX_CONFIG": str(path)}, clear=False), patch("builtins.print"):
                with self.assertRaises(SystemExit) as ctx:
                    voice_cli.cmd_config(argparse.Namespace(action="check"))
            self.assertEqual(ctx.exception.code, 1)

    def test_config_check_accepts_valid_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "config.toml"
            path.write_text('[dictation]\nmode = "hold"\n', encoding="utf-8")
            with patch.dict(os.environ, {"DECKVOX_CONFIG": str(path)}, clear=False):
                voice_cli.cmd_config(argparse.Namespace(action="check"))


class TestVersionSingleSource(unittest.TestCase):
    def test_all_modules_share_version(self) -> None:
        self.assertEqual(voice_server.__version__, deckvox_version.__version__)
        self.assertEqual(dictation_daemon.__version__, deckvox_version.__version__)
        self.assertEqual(voice_cli.__version__, deckvox_version.__version__)

    def test_pyproject_uses_dynamic_version(self) -> None:
        text = Path(__file__).resolve().parent.parent.joinpath("pyproject.toml").read_text(encoding="utf-8")
        self.assertIn('dynamic = ["version"]', text)
        self.assertIn('path = "deckvox_version.py"', text)


class TestLogPrivacyDefault(unittest.TestCase):
    def test_transcript_logging_off_by_default(self) -> None:
        self.assertFalse(dictation_daemon.LOG_TRANSCRIPTS)
        self.assertIn("log_transcripts", deckvox_config.KNOWN_DICTATION_KEYS)


if __name__ == "__main__":
    unittest.main()
