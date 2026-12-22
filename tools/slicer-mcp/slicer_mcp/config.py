"""Settings, read from ~/.slicer-mcp/config.json (or $SLICER_MCP_CONFIG).

The file holds printer access codes, so it lives outside the repository.
"""
from __future__ import annotations

import json
import os
import platform
from pathlib import Path

HOME_DIR = Path.home() / ".slicer-mcp"

APP_NAMES = {
    "snapmaker": "Snapmaker_Orca_Mod",
    "bambu": "BambuStudioMod",
}


class ConfigError(Exception):
    pass


def config_path() -> Path:
    return Path(os.environ.get("SLICER_MCP_CONFIG") or HOME_DIR / "config.json").expanduser()


def load() -> dict:
    path = config_path()
    if not path.exists():
        return {}
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise ConfigError(f"{path} is not valid JSON: {exc}") from exc


def workspace(cfg: dict) -> Path:
    path = Path(cfg.get("workspace") or HOME_DIR / "workspace").expanduser().resolve()
    path.mkdir(parents=True, exist_ok=True)
    return path


def allowed_dirs(cfg: dict) -> list[Path]:
    """Folders the models may read model files from."""
    dirs = [workspace(cfg)]
    for entry in cfg.get("model_dirs", ["~/Downloads"]):
        dirs.append(Path(entry).expanduser().resolve())
    return dirs


def resolve_file(cfg: dict, name: str, suffixes: tuple[str, ...]) -> Path:
    """Turn a model-supplied path into a real file inside an allowed folder."""
    path = Path(name).expanduser()
    if not path.is_absolute():
        path = workspace(cfg) / path
    path = path.resolve()
    if not any(path == d or d in path.parents for d in allowed_dirs(cfg)):
        listed = ", ".join(str(d) for d in allowed_dirs(cfg))
        raise ConfigError(f"{path} is outside the allowed folders ({listed}). Add its folder to model_dirs.")
    if not path.name.lower().endswith(suffixes):
        raise ConfigError(f"{path.name} is not one of {', '.join(suffixes)}")
    if not path.is_file():
        raise ConfigError(f"No such file: {path}")
    return path


def _candidate_executables(app: str) -> list[Path]:
    system = platform.system()
    if system == "Darwin":
        roots = [Path("/Applications"), Path.home() / "Applications"]
        return [p for root in roots for p in sorted((root / f"{app}.app" / "Contents" / "MacOS").glob("*"))]
    if system == "Windows":
        root = Path(os.environ.get("ProgramFiles", r"C:\Program Files"))
        return [root / app / f"{app}.exe"]
    return [Path("/usr/local/bin") / app, Path("/usr/bin") / app]


def slicer(cfg: dict, key: str) -> dict:
    """Executable, profile folders and app bundle for 'snapmaker' or 'bambu'."""
    if key not in APP_NAMES:
        raise ConfigError(f"Unknown slicer '{key}'. Use one of: {', '.join(APP_NAMES)}")
    entry = dict(cfg.get("slicers", {}).get(key, {}))
    app = entry.get("app_name") or APP_NAMES[key]
    executable = entry.get("executable")
    if executable:
        executable = Path(executable).expanduser()
    else:
        executable = next((p for p in _candidate_executables(app) if p.is_file()), None)

    profile_dirs = [Path(p).expanduser() for p in entry.get("profile_dirs", [])]
    if not profile_dirs and executable:
        base = executable.parent
        for rel in ("../Resources/profiles", "../resources/profiles", "resources/profiles"):
            if (base / rel).is_dir():
                profile_dirs.append((base / rel).resolve())
                break
    # Presets the user saved or installed through the app.
    data = {
        "Darwin": Path.home() / "Library" / "Application Support" / app,
        "Windows": Path(os.environ.get("APPDATA", str(Path.home()))) / app,
    }.get(platform.system(), Path.home() / ".config" / app)
    data = Path(entry.get("data_dir") or data).expanduser()
    for sub in (data / "system", data / "user"):
        if sub.is_dir():
            profile_dirs.append(sub)

    return {"key": key, "app_name": app, "executable": executable, "profile_dirs": profile_dirs}
