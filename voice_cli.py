#!/usr/bin/env python3
"""CLI helper for Deckvox local ASR server and dictation daemon (Qwen3-ASR-0.6B INT8).

Usage:
  voice_cli.py health
  voice_cli.py load
  voice_cli.py unload
  voice_cli.py toggle
  voice_cli.py cancel
  voice_cli.py paste-last
  voice_cli.py history
  voice_cli.py transcribe input.wav
  voice_cli.py ptt [--chat-url http://127.0.0.1:8080/v1/chat/completions]
  voice_cli.py selftest
"""

from __future__ import annotations

import argparse
import io
import json
import mimetypes
import os
import re
import secrets
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import httpx
import numpy as np
import soundfile as sf

from deckvox_config import load_toml_data, section_dict, validate_config_file
from deckvox_version import __version__

DEFAULT_URL = (os.environ.get("VOICE_SERVER_URL") or "").strip() or "http://127.0.0.1:8765"


def _auth_headers() -> dict[str, str]:
    token = os.environ.get("VOICE_API_TOKEN", "")
    return {"Authorization": f"Bearer {token}"} if token else {}


def _runtime_dir() -> Path:
    xdg_rt = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return Path(xdg_rt) / "deckvox"


def _pid_looks_like_daemon(pid: int) -> bool:
    """Verify a pidfile PID still belongs to the Deckvox daemon before signalling it.

    A stale pidfile (daemon SIGKILLed/OOM-killed) must never signal an innocent process
    that later reused the PID.
    """
    try:
        cmdline = Path(f"/proc/{pid}/cmdline").read_bytes()
    except OSError:
        return False
    parts = [p.decode(errors="ignore") for p in cmdline.split(b"\x00") if p]
    if not parts:
        return False
    # Structural match only: argv[0] is the daemon/console script (direct/shebang launch),
    # or argv[0] is a Python interpreter and argv[1] is the daemon script. A mere mention
    # of the filename in some other process's arguments (editor, grep, tail) must not
    # match — an editor's argv[1] is also the file path, so the interpreter check matters.
    if " " not in parts[0] and Path(parts[0]).name in ("deckvox-daemon", "dictation_daemon.py"):
        return True
    if len(parts) >= 2 and re.fullmatch(r"python(\d+(\.\d+)*)?", Path(parts[0]).name):
        return Path(parts[1]).name == "dictation_daemon.py"
    return False


def _send_daemon_signal(sig_name: str, sig_num: int) -> bool:
    systemctl = shutil.which("systemctl")
    if systemctl:
        try:
            check = subprocess.run(
                [systemctl, "--user", "is-active", "--quiet", "deckvox-daemon.service"],
                check=False,
            )
        except OSError:
            check = None
        if check is not None and check.returncode == 0:
            try:
                subprocess.run(
                    [systemctl, "--user", "kill", "--kill-who=main", "-s", sig_name, "deckvox-daemon.service"],
                    check=True,
                )
            except (OSError, subprocess.CalledProcessError):
                pass  # fall through to the pidfile path
            else:
                return True

    rt = _runtime_dir()
    pid_file = rt / "dictation.pid"
    if pid_file.is_file():
        try:
            raw = pid_file.read_bytes().decode("ascii").strip()
        except (OSError, UnicodeDecodeError):
            return False
        # pid 0 would signal our own process group; absurd values overflow os.kill.
        # ASCII digits only: str.isdigit() accepts Unicode digits that int() may reject.
        if re.fullmatch(r"[0-9]+", raw) and len(raw) <= 10:
            pid = int(raw)
            if 2 <= pid <= 4194304 and _pid_looks_like_daemon(pid):
                try:
                    os.kill(pid, sig_num)
                    return True
                except (ProcessLookupError, PermissionError, OverflowError, OSError):
                    pass
    return False


def _send_daemon_action(action: str) -> bool:
    rt = _runtime_dir()
    try:
        rt.mkdir(mode=0o700, parents=True, exist_ok=True)
    except OSError:
        return False
    # Per-invocation unique command file (timestamp-ordered), drained by the daemon on
    # SIGURG. A shared cli_command path races: concurrent calls overwrite each other and
    # one call's failure cleanup can unlink another call's successfully-sent command.
    cmd_file = rt / f"cli_command.{time.time_ns()}.{os.getpid()}.{secrets.token_hex(4)}"
    # Publish atomically: write a dot-temp outside the daemon's cli_command.* glob,
    # then os.replace — a concurrent drain can never observe/unlink a half-written file.
    tmp_file = rt / f".cli_tmp.{os.getpid()}.{secrets.token_hex(4)}"
    try:
        tmp_file.write_text(f"{action}\n", encoding="utf-8")
        os.chmod(tmp_file, 0o600)
        os.replace(tmp_file, cmd_file)
    except OSError:
        tmp_file.unlink(missing_ok=True)
        return False
    sig_num = getattr(signal, "SIGURG", signal.SIGUSR1)
    sent = False
    try:
        sent = _send_daemon_signal("SIGURG", sig_num)
    finally:
        if not sent:
            # Never leave a stale command file behind on signalling failure.
            cmd_file.unlink(missing_ok=True)
    return sent


def cmd_health(args: argparse.Namespace) -> None:
    r = httpx.get(f"{args.url.rstrip('/')}/health", timeout=30.0, headers=_auth_headers())
    r.raise_for_status()
    print(r.json())


def cmd_load(args: argparse.Namespace) -> None:
    r = httpx.post(f"{args.url.rstrip('/')}/v1/models/load", timeout=120.0, headers=_auth_headers())
    r.raise_for_status()
    print(r.json())


def cmd_unload(args: argparse.Namespace) -> None:
    r = httpx.post(f"{args.url.rstrip('/')}/v1/models/unload", timeout=30.0, headers=_auth_headers())
    r.raise_for_status()
    print(r.json())


def cmd_toggle(_args: argparse.Namespace) -> None:
    if _send_daemon_signal("SIGUSR1", signal.SIGUSR1):
        print("Toggled deckvox-daemon.service")
        return

    print(
        "Deckvox daemon is not running. "
        "Start it with: systemctl --user start deckvox-daemon.service",
        file=sys.stderr,
    )
    sys.exit(1)


def cmd_cancel(_args: argparse.Namespace) -> None:
    if _send_daemon_action("cancel"):
        print("Cancelled active dictation")
        return
    print("Deckvox daemon is not running.", file=sys.stderr)
    sys.exit(1)


def cmd_paste_last(_args: argparse.Namespace) -> None:
    if _send_daemon_action("paste_last"):
        print("Re-pasted last transcript via Deckvox daemon")
        return
    last_file = _runtime_dir() / "last_transcript.txt"
    if last_file.is_file():
        try:
            print(last_file.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError):
            pass
        else:
            return
    print("No recent transcript available (and Deckvox daemon is not running).", file=sys.stderr)
    sys.exit(1)


def cmd_history(args: argparse.Namespace) -> None:
    hist_file = _runtime_dir() / "history.json"
    if not hist_file.is_file():
        print("[]")
        return
    try:
        raw = hist_file.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        print("History file is corrupt or unreadable.", file=sys.stderr)
        sys.exit(1)
    if getattr(args, "json", False):
        print(raw)
        return
    try:
        items = json.loads(raw)
    except ValueError:
        print("History file is corrupt (invalid JSON).", file=sys.stderr)
        sys.exit(1)
    if not isinstance(items, list):
        print("History file is corrupt (expected a JSON array).", file=sys.stderr)
        sys.exit(1)
    for idx, entry in enumerate(items, 1):
        if isinstance(entry, dict):
            print(f"{idx:2d}. [{entry.get('ts', '')}] {entry.get('text', '')}")
        else:
            print(f"{idx:2d}. {entry}")


def cmd_transcribe(args: argparse.Namespace) -> None:
    path = Path(args.audio)
    if not path.is_file():
        print(f"Audio file not found: {path}", file=sys.stderr)
        sys.exit(1)
    mime, _ = mimetypes.guess_type(path.name)
    content_type = mime or "application/octet-stream"
    try:
        file_obj = path.open("rb")
    except OSError as exc:
        print(f"Cannot read audio file {path}: {exc}", file=sys.stderr)
        sys.exit(1)
    with file_obj as f:
        r = httpx.post(
            f"{args.url.rstrip('/')}/v1/audio/transcriptions",
            files={"file": (path.name, f, content_type)},
            headers=_auth_headers(),
            timeout=120.0,
        )
    r.raise_for_status()
    data = r.json()
    if not isinstance(data, dict):
        print("Server returned an unexpected transcription response.", file=sys.stderr)
        sys.exit(1)
    print(f"Transcript: {data.get('text', '')}")
    print(
        f"Stats: audio={data.get('audio_seconds', '?')}s | latency={data.get('latency_ms', '?')}ms | RTF={data.get('rtf', '?')}"
    )


def cmd_ptt(args: argparse.Namespace) -> None:
    recorder = shutil.which("pw-record")
    if not recorder:
        raise RuntimeError("'pw-record' not found on PATH.")
    print("Press ENTER to start recording (Ctrl+C to quit)...")
    while True:
        try:
            input()
        except (EOFError, KeyboardInterrupt):
            return
        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tmp:
            wav_path = Path(tmp.name)
        try:
            print("Recording via PipeWire... press ENTER to stop.")
            proc = subprocess.Popen(
                [recorder, "--rate=16000", "--channels=1", "--format=s16", str(wav_path)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                input()
            except (KeyboardInterrupt, EOFError):
                return
            finally:
                proc.send_signal(signal.SIGINT)
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    # SIGKILL delivery is asynchronous: reap before reading the WAV,
                    # or the upload can race a still-flushing file.
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        pass

            with wav_path.open("rb") as f:
                r = httpx.post(
                    f"{args.url.rstrip('/')}/v1/audio/transcriptions",
                    files={"file": (wav_path.name, f, "audio/wav")},
                    headers=_auth_headers(),
                    timeout=120.0,
                )
            r.raise_for_status()
            asr = r.json()
            if not isinstance(asr, dict):
                print("Server returned an unexpected transcription response.", file=sys.stderr)
                return
            text = str(asr.get("text") or "")
            print(f"[You] ({asr.get('latency_ms', '?')}ms, RTF {asr.get('rtf', '?')}): {text}")

            if text and args.chat_url:
                headers = {}
                if args.api_key:
                    headers["Authorization"] = f"Bearer {args.api_key}"
                try:
                    chat_resp = httpx.post(
                        args.chat_url,
                        headers=headers,
                        json={
                            "model": args.chat_model,
                            "messages": [{"role": "user", "content": text}],
                        },
                        timeout=120.0,
                    )
                    chat_resp.raise_for_status()
                except (httpx.HTTPError, httpx.InvalidURL) as exc:
                    print(f"Chat request to {args.chat_url} failed: {exc}", file=sys.stderr)
                else:
                    try:
                        reply = chat_resp.json()["choices"][0]["message"]["content"].strip()
                    except (ValueError, KeyError, IndexError, TypeError, AttributeError):
                        print("[AI]: <unexpected chat response shape>", file=sys.stderr)
                    else:
                        print(f"[AI]: {reply}")
        finally:
            wav_path.unlink(missing_ok=True)
        print("\nPress ENTER to record again (Ctrl+C to quit)...")


def cmd_selftest(args: argparse.Namespace) -> None:
    base = args.url.rstrip("/")
    health_before = httpx.get(f"{base}/health", timeout=30.0, headers=_auth_headers())
    health_before.raise_for_status()
    print(f"Health (before): {health_before.json()}")

    buf = io.BytesIO()
    sf.write(buf, np.zeros(16000, dtype=np.float32), 16000, format="WAV", subtype="PCM_16")
    asr_failed = False
    try:
        load_resp = httpx.post(f"{base}/v1/models/load", timeout=120.0, headers=_auth_headers())
        load_resp.raise_for_status()
        print(f"Hot-load       : {load_resp.json()}")
        asr_resp = httpx.post(
            f"{base}/v1/audio/transcriptions",
            files={"file": ("silence.wav", buf.getvalue(), "audio/wav")},
            headers=_auth_headers(),
            timeout=120.0,
        )
        asr_resp.raise_for_status()
        print(f"ASR smoke test : {asr_resp.json()}")
    except BaseException:
        asr_failed = True
        raise
    finally:
        # Always unload what we loaded — a failed ASR step must not strand ~1.2 GB of model RAM.
        try:
            unload_resp = httpx.post(f"{base}/v1/models/unload", timeout=30.0, headers=_auth_headers())
            unload_resp.raise_for_status()
            print(f"Unload         : {unload_resp.json()}")
        except Exception as unload_exc:
            if not asr_failed:
                raise
            print(f"Unload attempt failed: {unload_exc}", file=sys.stderr)


def _config_path() -> Path:
    xdg_cfg = (os.environ.get("XDG_CONFIG_HOME") or "").strip() or str(Path.home() / ".config")
    return Path((os.environ.get("DECKVOX_CONFIG") or "").strip() or str(Path(xdg_cfg) / "deckvox" / "config.toml"))


def cmd_config(args: argparse.Namespace) -> None:
    path = _config_path()
    print(f"Config: {path}" + ("" if path.is_file() else " (not present; using built-in defaults)"))
    issues = validate_config_file(path)
    for issue in issues:
        print(f"  {issue.format()}")
    errors = [i for i in issues if i.level == "error"]
    if errors:
        print(f"{len(errors)} error(s) found.")
        sys.exit(1)
    print("Config OK." if issues else "Config OK (no issues).")


def _check_result(results: list[tuple[str, str, str]], status: str, name: str, detail: str) -> None:
    results.append((status, name, detail))
    print(f"  [{status}] {name}: {detail}")


def cmd_doctor(args: argparse.Namespace) -> None:
    """Check the local Deckvox environment and print actionable fixes."""
    import ipaddress

    results: list[tuple[str, str, str]] = []
    print("Deckvox doctor")

    # 1. Config validation
    cfg_path = _config_path()
    issues = validate_config_file(cfg_path)
    errs = [i for i in issues if i.level == "error"]
    warns = [i for i in issues if i.level == "warning"]
    if errs:
        _check_result(results, "FAIL", "config", f"{cfg_path} has {len(errs)} invalid value(s)")
    elif warns:
        _check_result(results, "WARN", "config", f"{cfg_path} has {len(warns)} unknown key(s)/section(s)")
    else:
        _check_result(
            results,
            "PASS",
            "config",
            str(cfg_path) if cfg_path.is_file() else "no config file (built-in defaults)",
        )
    for issue in issues:
        print(f"         {issue.format()}")

    data = load_toml_data(cfg_path)
    server_cfg = section_dict(data, "server")

    # 2. Models
    base_dir = Path(__file__).resolve().parent
    raw_models = (os.environ.get("VOICE_MODELS_DIR") or "").strip()
    if not raw_models and "VOICE_MODELS_DIR" not in os.environ:
        raw_models = str(server_cfg.get("models_dir") or "").strip()
    models_dir = Path(raw_models) if raw_models else base_dir / "models"
    asr_name = (os.environ.get("VOICE_ASR_MODEL") or "").strip() or str(
        server_cfg.get("asr_model") or "sherpa-onnx-qwen3-asr-0.6B-int8-2026-03-25"
    )
    asr_dir = models_dir / asr_name
    asr_markers = ("conv_frontend.onnx", "encoder.int8.onnx", "decoder.int8.onnx", "tokenizer")
    missing_asr = [m for m in asr_markers if not (asr_dir / m).exists()]
    if missing_asr:
        _check_result(
            results,
            "FAIL",
            "ASR model",
            f"missing {', '.join(missing_asr)} in {asr_dir} (run: bash scripts/setup.sh)",
        )
    else:
        _check_result(results, "PASS", "ASR model", str(asr_dir))
    vad_file = models_dir / "silero_vad.onnx"
    if vad_file.is_file():
        _check_result(results, "PASS", "VAD model", str(vad_file))
    else:
        _check_result(results, "FAIL", "VAD model", f"missing {vad_file} (run: bash scripts/setup.sh)")

    # 3. Server health
    url = (args.url or "").strip().rstrip("/") or DEFAULT_URL
    try:
        resp = httpx.get(f"{url}/health", timeout=4.0, headers=_auth_headers())
        if resp.status_code == 401:
            _check_result(results, "FAIL", "server", "401 unauthorized (set VOICE_API_TOKEN for the CLI)")
        elif resp.status_code >= 400:
            _check_result(results, "FAIL", "server", f"HTTP {resp.status_code} from {url}/health")
        else:
            body = resp.json()
            loaded = "loaded" if body.get("asr_loaded") else "unloaded (lazy)"
            _check_result(
                results,
                "PASS",
                "server",
                f"{url} v{body.get('version', '?')}, ASR {loaded}, RSS {body.get('current_rss_mb', '?')} MB",
            )
    except (httpx.HTTPError, ValueError) as exc:
        _check_result(
            results,
            "FAIL",
            "server",
            f"unreachable at {url}: {exc} (systemctl --user start deckvox-server.service)",
        )

    # 4. Server bind/token safety
    host = (os.environ.get("VOICE_HOST") or "").strip() or str(server_cfg.get("host") or "127.0.0.1")
    token = (os.environ.get("VOICE_API_TOKEN") or "").strip() or str(server_cfg.get("api_token") or "")
    norm_host = host.strip("[]")
    try:
        loopback = norm_host.lower() == "localhost" or ipaddress.ip_address(norm_host).is_loopback
    except ValueError:
        loopback = norm_host.lower() == "localhost"
    if not loopback and not token:
        _check_result(results, "FAIL", "auth", f"host {host!r} is non-loopback but no api_token/VOICE_API_TOKEN is set")
    else:
        _check_result(results, "PASS", "auth", "loopback bind" if loopback else "token set for non-loopback bind")

    # 5. Runtime tools & devices
    for tool, required, hint in (
        ("pw-record", True, "install PipeWire utilities"),
        ("pw-play", False, "chimes disabled without it"),
        ("systemctl", False, "service control unavailable"),
    ):
        found = shutil.which(tool)
        _check_result(results, "PASS" if found else ("FAIL" if required else "WARN"), tool, found or hint)

    clip = next((shutil.which(t) for t in ("wl-copy", "xclip", "xsel")), None)
    if clip:
        _check_result(results, "PASS", "clipboard", clip)
    elif shutil.which("qdbus6") or shutil.which("qdbus"):
        _check_result(results, "PASS", "clipboard", "KDE D-Bus clipboard")
    else:
        _check_result(results, "FAIL", "clipboard", "no wl-copy/xclip/xsel/qdbus6 found")

    uinput = Path("/dev/uinput")
    if uinput.exists() and os.access(uinput, os.W_OK):
        _check_result(results, "PASS", "/dev/uinput", "writable (auto-paste enabled)")
    else:
        _check_result(results, "WARN", "/dev/uinput", "not writable (clipboard-only mode)")

    deck_hid = None
    for hid in sorted(Path("/dev").glob("hidraw*")):
        try:
            uevent = Path(f"/sys/class/hidraw/{hid.name}/device/uevent").read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        if "HID_ID=0003:000028DE:00001205" in uevent.upper():
            deck_hid = hid
            break
    if deck_hid is not None:
        _check_result(
            results,
            "PASS" if os.access(deck_hid, os.R_OK) else "WARN",
            "Steam Deck HID",
            f"{deck_hid} ({'readable' if os.access(deck_hid, os.R_OK) else 'not readable'})",
        )
    else:
        _check_result(results, "WARN", "Steam Deck HID", "no 28DE:1205 hidraw device (use --button none or signals)")

    wayland = (os.environ.get("WAYLAND_DISPLAY") or "").strip()
    runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    wl_sock = Path(runtime) / (wayland or "wayland-0")
    if wayland and wl_sock.exists():
        _check_result(results, "PASS", "Wayland", f"{wayland} ({wl_sock})")
    else:
        _check_result(results, "WARN", "Wayland", "WAYLAND_DISPLAY not set/socket missing (HUD may fall back to qml6)")

    # 6. Installed units / stale symlinks
    unit_dir = Path(
        (os.environ.get("XDG_CONFIG_HOME") or "").strip() or str(Path.home() / ".config")
    ) / "systemd" / "user"
    units = [unit_dir / "deckvox-server.service", unit_dir / "deckvox-daemon.service"]
    missing_units = [u.name for u in units if not u.is_file()]
    if missing_units:
        _check_result(
            results,
            "WARN",
            "systemd units",
            f"missing {', '.join(missing_units)} (run: bash scripts/install-user-service.sh)",
        )
    else:
        _check_result(results, "PASS", "systemd units", str(unit_dir))
    stale = [
        p
        for p in (unit_dir / "default.target.wants").glob("deckvox-*.service")
        if p.is_symlink() or p.exists()
    ]
    if stale:
        _check_result(
            results,
            "WARN",
            "systemd stale links",
            f"{len(stale)} default.target.wants link(s); re-run scripts/install-user-service.sh to remove",
        )

    # 7. Daemon liveness (informational)
    daemon_running = False
    systemctl = shutil.which("systemctl")
    if systemctl:
        try:
            daemon_running = (
                subprocess.run(
                    [systemctl, "--user", "is-active", "--quiet", "deckvox-daemon.service"],
                    check=False,
                    timeout=5.0,
                ).returncode
                == 0
            )
        except (OSError, subprocess.SubprocessError):
            daemon_running = False
    if not daemon_running:
        pid_file = _runtime_dir() / "dictation.pid"
        try:
            pid = int(pid_file.read_text(encoding="ascii").strip())
            daemon_running = _pid_looks_like_daemon(pid)
        except (OSError, ValueError):
            daemon_running = False
    _check_result(
        results,
        "PASS" if daemon_running else "WARN",
        "daemon",
        "running" if daemon_running else "not running (systemctl --user start deckvox-daemon.service)",
    )

    failed = [r for r in results if r[0] == "FAIL"]
    warned = [r for r in results if r[0] == "WARN"]
    print(f"Summary: {len(results) - len(failed) - len(warned)} passed, {len(warned)} warning(s), {len(failed)} failure(s)")
    if failed:
        sys.exit(1)


def main() -> None:
    parser = argparse.ArgumentParser(description="Deckvox Local ASR CLI")
    parser.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    parser.add_argument("--url", default=DEFAULT_URL, help="Voice server base URL")
    sub = parser.add_subparsers(dest="cmd", required=True)

    sub.add_parser("health")
    sub.add_parser("load")
    sub.add_parser("unload")
    sub.add_parser("toggle")
    sub.add_parser("cancel")
    sub.add_parser("paste-last")

    p_hist = sub.add_parser("history")
    p_hist.add_argument("--json", action="store_true", help="Print raw JSON transcript ring buffer")

    p_cfg = sub.add_parser("config", help="Inspect or validate configuration")
    p_cfg.add_argument("action", nargs="?", default="check", choices=["check"])

    sub.add_parser("doctor", help="Check models, tools, devices, config, and services")

    p_tr = sub.add_parser("transcribe")
    p_tr.add_argument("audio")

    p_ptt = sub.add_parser("ptt")
    p_ptt.add_argument("--chat-url", default=os.environ.get("VOICE_CHAT_URL", ""))
    p_ptt.add_argument("--chat-model", default=os.environ.get("VOICE_CHAT_MODEL", "local"))
    p_ptt.add_argument("--api-key", default=os.environ.get("VOICE_CHAT_API_KEY", ""))

    sub.add_parser("selftest")

    args = parser.parse_args()
    args.url = (args.url or "").strip() or DEFAULT_URL
    if hasattr(args, "chat_url"):
        args.chat_url = (args.chat_url or "").strip()
    handlers = {
        "health": cmd_health,
        "load": cmd_load,
        "unload": cmd_unload,
        "toggle": cmd_toggle,
        "cancel": cmd_cancel,
        "paste-last": cmd_paste_last,
        "history": cmd_history,
        "config": cmd_config,
        "doctor": cmd_doctor,
        "transcribe": cmd_transcribe,
        "ptt": cmd_ptt,
        "selftest": cmd_selftest,
    }
    try:
        handlers[args.cmd](args)
    except httpx.ConnectError:
        print(
            f"Could not connect to voice server at {args.url}. "
            "Start it with: systemctl --user start deckvox-server.service",
            file=sys.stderr,
        )
        sys.exit(1)
    except httpx.HTTPStatusError as exc:
        print(f"Server returned HTTP {exc.response.status_code}: {exc.response.text}", file=sys.stderr)
        sys.exit(1)
    except httpx.TimeoutException:
        print(f"Request to voice server at {args.url} timed out.", file=sys.stderr)
        sys.exit(1)
    except ValueError as exc:
        print(f"Server returned an invalid response: {exc}", file=sys.stderr)
        sys.exit(1)
    except (httpx.UnsupportedProtocol, httpx.InvalidURL) as exc:
        print(f"Invalid server URL {args.url!r}: {exc}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
