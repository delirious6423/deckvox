"""Shared configuration loading, precedence rules, and validation for Deckvox.

This module is the single source of truth for:
- env > present-but-empty env (reset to default) > TOML > default precedence
- lenient, crash-proof scalar coercion used at import time by the server/daemon
- the known key schema used by `deckvox config check` and `deckvox doctor`

Server/daemon modules keep thin `_cfg_*` wrappers so existing module-level constants
(and tests that patch the module `_CFG` dicts) continue to work unchanged.
"""

from __future__ import annotations

import logging
import math
import os
from dataclasses import dataclass
from pathlib import Path

try:
    import tomllib  # Python 3.11+
except ImportError:  # pragma: no cover
    try:
        import tomli as tomllib  # Python 3.10 (declared dependency in pyproject)
    except ImportError:
        tomllib = None  # type: ignore[assignment]

logger = logging.getLogger("deckvox.config")

VALID_BUTTONS = ("L4", "L5", "R4", "R5", "L1", "R1", "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT", "NONE")
VALID_MODES = ("hybrid", "toggle", "hold")
VALID_PASTE_SHORTCUTS = ("auto", "ctrl_v", "ctrl_shift_v")
VALID_CHINESE_VARIANTS = ("none", "s2t", "s2tw", "s2twp", "s2hk", "t2s")
VALID_HUD_POSITIONS = ("top", "bottom")

KNOWN_SERVER_KEYS = frozenset(
    {
        "host",
        "port",
        "api_token",
        "models_dir",
        "asr_model",
        "enable_asr",
        "max_upload_mb",
        "max_audio_seconds",
        "ffmpeg_timeout",
        "lazy_load",
        "idle_unload_seconds",
        "game_auto_unload",
        "game_unload_grace_seconds",
        "num_threads",
        "hotwords",
        "language",
    }
)

KNOWN_DICTATION_KEYS = frozenset(
    {
        "button",
        "cancel_button",
        "preload_button",
        "mode",
        "hybrid_hold_seconds",
        "haptics",
        "live_preview",
        "hud",
        "hud_position",
        "hud_idle_close_seconds",
        "hud_commit_hold_seconds",
        "warm_mic",
        "idle_mic_close_seconds",
        "auto_stop_silence_seconds",
        "dead_mic_warn_seconds",
        "min_silence",
        "min_speech",
        "vad_threshold",
        "min_segment_sec",
        "preroll_frames",
        "segment_pad_ms",
        "language",
        "stitch_segments",
        "stitch_merge_wait_seconds",
        "stitch_short_command_max_seconds",
        "stitch_short_merge_wait_seconds",
        "stitch_max_gap_seconds",
        "stitch_max_duration_seconds",
        "stitch_punctuation",
        "stitch_sentence_pause_seconds",
        "stitch_lowercase_continuation",
        "history_size",
        "restore_clipboard",
        "paste_shortcut",
        "chinese_variant",
        "debug_dump_dir",
        "server_url",
        "vad_model",
        "preview_model",
        "preview_threads",
        "paste_with_shift",
        "chimes",
        "notify",
        "voice_commands",
        "log_transcripts",
    }
)


def load_toml_data(path: Path, log: logging.Logger | None = None) -> dict[str, object]:
    """Parse a TOML config file, returning {} on missing/unreadable/invalid input."""
    log = log or logger
    if tomllib is None or not path.is_file():
        return {}
    try:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except Exception as exc:
        log.warning("Failed to parse config %s: %s", path, exc)
        return {}


def section_dict(data: dict[str, object], name: str) -> dict[str, object]:
    section = data.get(name, {})
    return section if isinstance(section, dict) else {}


def cfg_str(cfg: dict[str, object], env_key: str, toml_key: str, default: str) -> str:
    # Precedence: non-empty env > present-but-empty env (=> default; this is how the
    # installer forwards "reset this key" for TOML values) > non-empty TOML > default.
    # Empty TOML placeholders (models_dir = "", vad_model = "") fall back to the default
    # instead of collapsing to "." paths. Returned values are stripped.
    if env_key in os.environ:
        env_val = os.environ[env_key].strip()
        return env_val if env_val else default
    val = cfg.get(toml_key)
    if val is None:
        return default
    text = str(val).strip()
    return text if (text or default == "") else default


def cfg_bool(cfg: dict[str, object], env_key: str, toml_key: str, default: bool) -> bool:
    if env_key in os.environ:
        return os.environ[env_key].strip().lower() not in ("0", "false", "no", "off", "")
    val = cfg.get(toml_key)
    if isinstance(val, bool):
        return val
    if isinstance(val, str):
        return val.strip().lower() not in ("0", "false", "no", "off", "")
    if isinstance(val, int):
        return bool(val)
    return default


def cfg_float(
    cfg: dict[str, object],
    env_key: str,
    toml_key: str,
    default: float,
    log: logging.Logger | None = None,
) -> float:
    """Parse a finite float from env or TOML (quoted numeric strings coerced too);
    warn and fall back to the default on bad values instead of crashing at import."""
    log = log or logger
    raw: object = os.environ[env_key] if env_key in os.environ else cfg.get(toml_key)
    if raw is None or isinstance(raw, bool):
        return default
    try:
        value = float(raw)  # type: ignore[arg-type]
    except (TypeError, ValueError):
        log.warning("Invalid numeric value for %s=%r; using default %s", env_key, raw, default)
        return default
    if not math.isfinite(value):
        log.warning("Non-finite numeric value for %s=%r; using default %s", env_key, raw, default)
        return default
    return value


def cfg_int(
    cfg: dict[str, object],
    env_key: str,
    toml_key: str,
    default: int,
    log: logging.Logger | None = None,
) -> int:
    log = log or logger
    raw: object = os.environ[env_key] if env_key in os.environ else cfg.get(toml_key)
    if raw is None or isinstance(raw, bool):
        return default
    try:
        value = int(raw) if isinstance(raw, int) else int(float(raw))  # type: ignore[arg-type]
    except (TypeError, ValueError, OverflowError):
        log.warning("Invalid integer value for %s=%r; using default %s", env_key, raw, default)
        return default
    return value


@dataclass(frozen=True)
class ConfigIssue:
    level: str  # "error" | "warning"
    section: str
    key: str
    message: str

    def format(self) -> str:
        where = f"[{self.section}] {self.key}" if self.key else f"[{self.section}]"
        return f"{self.level.upper():7s} {where}: {self.message}"


def _check_bool(section: str, data: dict[str, object], key: str, issues: list[ConfigIssue]) -> None:
    if key in data and not isinstance(data[key], (bool, str, int)):
        issues.append(ConfigIssue("error", section, key, "expected a boolean"))


def _check_number(
    section: str,
    data: dict[str, object],
    key: str,
    issues: list[ConfigIssue],
    *,
    integer: bool = False,
    minimum: float | None = None,
    maximum: float | None = None,
) -> None:
    if key not in data:
        return
    raw = data[key]
    if isinstance(raw, bool):
        issues.append(ConfigIssue("error", section, key, "expected a number, got a boolean"))
        return
    try:
        value = int(raw) if integer and isinstance(raw, int) else float(raw)  # type: ignore[arg-type]
        if integer and not float(value).is_integer():
            raise ValueError
    except (TypeError, ValueError):
        kind = "an integer" if integer else "a number"
        issues.append(ConfigIssue("error", section, key, f"expected {kind}, got {raw!r}"))
        return
    if not math.isfinite(value):
        issues.append(ConfigIssue("error", section, key, "must be finite"))
        return
    if integer:
        value = int(value)
    if minimum is not None and value < minimum:
        issues.append(ConfigIssue("error", section, key, f"must be >= {minimum} (got {value})"))
    if maximum is not None and value > maximum:
        issues.append(ConfigIssue("error", section, key, f"must be <= {maximum} (got {value})"))


def _check_str_choice(
    section: str, data: dict[str, object], key: str, choices: tuple[str, ...], issues: list[ConfigIssue]
) -> None:
    if key not in data:
        return
    raw = data[key]
    if not isinstance(raw, str):
        issues.append(ConfigIssue("error", section, key, f"expected a string, got {raw!r}"))
        return
    if raw.strip().lower() not in {c.lower() for c in choices}:
        issues.append(ConfigIssue("error", section, key, f"must be one of {', '.join(choices)} (got {raw!r})"))


def _check_str(section: str, data: dict[str, object], key: str, issues: list[ConfigIssue]) -> None:
    if key in data and not isinstance(data[key], str):
        issues.append(ConfigIssue("error", section, key, f"expected a string, got {data[key]!r}"))


def validate_config_data(data: dict[str, object]) -> list[ConfigIssue]:
    """Validate a parsed TOML mapping. Returns errors for invalid values and warnings for unknown keys."""
    issues: list[ConfigIssue] = []
    for known_section in ("server", "dictation", "vocabulary"):
        if known_section in data and not isinstance(data[known_section], dict):
            issues.append(ConfigIssue("error", known_section, "", "must be a table"))
    unknown_sections = [s for s in data if s not in ("server", "dictation", "vocabulary")]
    for name in unknown_sections:
        issues.append(ConfigIssue("warning", str(name), "", "unknown config section (ignored)"))

    server = section_dict(data, "server")
    for key in sorted(set(server) - KNOWN_SERVER_KEYS):
        issues.append(ConfigIssue("warning", "server", str(key), "unknown key (ignored; check spelling)"))
    _check_str("server", server, "host", issues)
    _check_str("server", server, "api_token", issues)
    _check_str("server", server, "models_dir", issues)
    _check_str("server", server, "asr_model", issues)
    _check_str("server", server, "hotwords", issues)
    _check_str("server", server, "language", issues)
    _check_number("server", server, "port", issues, integer=True, minimum=1, maximum=65535)
    _check_number("server", server, "max_upload_mb", issues, minimum=0.1)
    _check_number("server", server, "max_audio_seconds", issues, minimum=1)
    _check_number("server", server, "ffmpeg_timeout", issues, minimum=1)
    _check_number("server", server, "idle_unload_seconds", issues, minimum=0)
    _check_number("server", server, "game_unload_grace_seconds", issues, minimum=0)
    _check_number("server", server, "num_threads", issues, integer=True, minimum=1)
    for key in ("enable_asr", "lazy_load", "game_auto_unload"):
        _check_bool("server", server, key, issues)

    dictation = section_dict(data, "dictation")
    for key in sorted(set(dictation) - KNOWN_DICTATION_KEYS):
        issues.append(ConfigIssue("warning", "dictation", str(key), "unknown key (ignored; check spelling)"))
    for key in (
        "language",
        "debug_dump_dir",
        "server_url",
        "vad_model",
        "preview_model",
    ):
        _check_str("dictation", dictation, key, issues)
    _check_str_choice("dictation", dictation, "button", VALID_BUTTONS, issues)
    _check_str_choice("dictation", dictation, "cancel_button", VALID_BUTTONS, issues)
    _check_str_choice("dictation", dictation, "preload_button", VALID_BUTTONS, issues)
    _check_str_choice("dictation", dictation, "mode", VALID_MODES, issues)
    _check_str_choice("dictation", dictation, "paste_shortcut", VALID_PASTE_SHORTCUTS, issues)
    _check_str_choice("dictation", dictation, "chinese_variant", VALID_CHINESE_VARIANTS, issues)
    _check_str_choice("dictation", dictation, "hud_position", VALID_HUD_POSITIONS, issues)
    for key in (
        "hybrid_hold_seconds",
        "hud_idle_close_seconds",
        "hud_commit_hold_seconds",
        "idle_mic_close_seconds",
        "auto_stop_silence_seconds",
        "dead_mic_warn_seconds",
        "min_silence",
        "min_speech",
        "min_segment_sec",
        "stitch_merge_wait_seconds",
        "stitch_short_command_max_seconds",
        "stitch_short_merge_wait_seconds",
        "stitch_max_gap_seconds",
        "stitch_sentence_pause_seconds",
    ):
        _check_number("dictation", dictation, key, issues, minimum=0)
    _check_number("dictation", dictation, "stitch_max_duration_seconds", issues, minimum=1)
    _check_number("dictation", dictation, "vad_threshold", issues, minimum=0, maximum=1)
    for key in ("preroll_frames", "segment_pad_ms", "history_size", "preview_threads"):
        _check_number("dictation", dictation, key, issues, integer=True, minimum=1 if key != "segment_pad_ms" else 0)
    for key in (
        "haptics",
        "live_preview",
        "hud",
        "warm_mic",
        "stitch_segments",
        "stitch_punctuation",
        "stitch_lowercase_continuation",
        "restore_clipboard",
        "paste_with_shift",
        "chimes",
        "notify",
        "voice_commands",
        "log_transcripts",
    ):
        _check_bool("dictation", dictation, key, issues)

    vocab = section_dict(data, "vocabulary")
    for key, value in vocab.items():
        if not isinstance(key, str) or not key.strip():
            issues.append(ConfigIssue("error", "vocabulary", str(key), "alias key must be a non-empty string"))
        elif not isinstance(value, str):
            issues.append(ConfigIssue("error", "vocabulary", key, f"alias value must be a string, got {value!r}"))
    return issues


def validate_config_file(path: Path) -> list[ConfigIssue]:
    """Validate a config file on disk, including TOML syntax errors."""
    if not path.is_file():
        return []
    if tomllib is None:
        return [ConfigIssue("warning", "", "", "no TOML parser available; config not checked")]
    try:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
    except OSError as exc:
        return [ConfigIssue("error", "", "", f"cannot read {path}: {exc}")]
    except Exception as exc:
        return [ConfigIssue("error", "", "", f"invalid TOML in {path}: {exc}")]
    if not isinstance(data, dict):
        return [ConfigIssue("error", "", "", "config root must be a TOML table")]
    return validate_config_data(data)
