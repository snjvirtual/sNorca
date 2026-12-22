"""Run a slicer's command line: arrange, orient, slice, export."""
from __future__ import annotations

import json
import platform
import re
import subprocess
import time
import zipfile
from pathlib import Path

from . import config, profiles

MODEL_SUFFIXES = (".stl", ".3mf", ".step", ".stp", ".obj", ".amf")

SUMMARY_KEYS = {
    "estimated printing time (normal mode)": "print_time",
    "total estimated time": "print_time",
    "total filament used [g]": "filament_g",
    "total filament weight [g]": "filament_g",
    "filament used [g]": "filament_g",
    "total layers count": "layers",
    "total layer number": "layers",
}


class SlicingError(Exception):
    pass


def gcode_summary(text: str) -> dict:
    """Print time, weight and layer count from the comments a slicer writes."""
    out: dict = {}
    for line in text.splitlines():
        if not line.startswith(";"):
            continue
        for part in line.lstrip("; ").split(";"):
            match = re.match(r"\s*([^=:]+?)\s*[=:]\s*(.+?)\s*$", part)
            if match and match.group(1) in SUMMARY_KEYS:
                out.setdefault(SUMMARY_KEYS[match.group(1)], match.group(2))
    return out


def _head_and_tail(path: Path, size: int = 200_000) -> str:
    with path.open("rb") as fh:
        head = fh.read(size)
        fh.seek(0, 2)
        fh.seek(max(len(head), fh.tell() - size))
        return (head + b"\n" + fh.read()).decode("utf-8", "replace")


def slice_models(
    cfg: dict,
    slicer_key: str,
    models: list[str],
    machine: str | None = None,
    process: str | None = None,
    filaments: list[str] | None = None,
    arrange: bool = True,
    orient: bool = False,
    overrides: dict | None = None,
    name: str | None = None,
) -> dict:
    slicer = config.slicer(cfg, slicer_key)
    if not slicer["executable"]:
        raise SlicingError(
            f"{slicer['app_name']} was not found. Set slicers.{slicer_key}.executable in {config.config_path()}."
        )
    if not models:
        raise SlicingError("Give at least one model file")
    files = [config.resolve_file(cfg, m, MODEL_SUFFIXES) for m in models]

    stem = re.sub(r"[^A-Za-z0-9._-]+", "_", name or files[0].stem).strip("._") or "print"
    out = config.workspace(cfg) / "sliced" / f"{time.strftime('%Y%m%d-%H%M%S')}-{stem}"
    suffix = 1
    base = out
    while out.exists():
        suffix += 1
        out = base.with_name(f"{base.name}-{suffix}")
    out.mkdir(parents=True)

    command = [str(slicer["executable"])]
    if machine or process or filaments or overrides:
        if not (machine and process and filaments):
            raise SlicingError("Give machine, process and filaments together, or none of them for a 3MF project")
        idx = profiles.index(slicer["profile_dirs"])
        written = {}
        for kind, preset in (("machine", machine), ("process", process)):
            data = profiles.flatten(idx, kind, preset)
            if kind == "process" and overrides:
                for key, value in overrides.items():
                    if isinstance(value, bool):
                        value = "1" if value else "0"
                    data[key] = [str(v) for v in value] if isinstance(value, list) else str(value)
            written[kind] = out / f"{kind}.json"
            written[kind].write_text(json.dumps(data, indent=2), encoding="utf-8")
        filament_files = []
        for number, preset in enumerate(filaments, 1):
            path = out / f"filament{number}.json"
            path.write_text(json.dumps(profiles.flatten(idx, "filament", preset), indent=2), encoding="utf-8")
            filament_files.append(str(path))
        command += [
            "--load-settings", f"{written['machine']};{written['process']}",
            "--load-filaments", ";".join(filament_files),
        ]

    project = f"{stem}.gcode.3mf"
    command += [
        "--arrange", "1" if arrange else "0",
        "--orient", "1" if orient else "0",
        "--slice", "0",
        "--outputdir", str(out),
        "--export-3mf", project,
        *[str(f) for f in files],
    ]
    try:
        run = subprocess.run(command, capture_output=True, text=True, errors="replace",
                             timeout=cfg.get("slice_timeout_seconds", 900), cwd=out)
    except subprocess.TimeoutExpired as exc:
        raise SlicingError("The slicer did not finish in time") from exc
    (out / "slicer.log").write_text(run.stdout + run.stderr, encoding="utf-8")

    result = {}
    result_file = out / "result.json"
    if result_file.exists():
        try:
            result = json.loads(result_file.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            pass

    plates = sorted(out.glob("plate_*.gcode"))
    archive = out / project
    if not plates and archive.exists():
        with zipfile.ZipFile(archive) as zf:
            for member in zf.namelist():
                match = re.fullmatch(r"Metadata/(plate_\d+\.gcode)", member)
                if match:
                    (out / match.group(1)).write_bytes(zf.read(member))
        plates = sorted(out.glob("plate_*.gcode"))

    if run.returncode != 0 or not plates:
        reason = result.get("error_string") or (run.stderr or run.stdout)[-1500:]
        raise SlicingError(f"Slicing failed (exit {run.returncode}): {reason}. Log: {out / 'slicer.log'}")

    gcode = []
    for number, plate in enumerate(plates, 1):
        # Give each plate the job's name so it is recognisable on the printer.
        target = out / (f"{stem}.gcode" if len(plates) == 1 else f"{stem}_plate{number}.gcode")
        plate.rename(target)
        gcode.append({"file": str(target), "plate": number, **gcode_summary(_head_and_tail(target))})

    return {"slicer": slicer_key, "project_3mf": str(archive) if archive.exists() else None,
            "plates": gcode, "log": str(out / "slicer.log")}


def open_in_app(cfg: dict, slicer_key: str, files: list[str]) -> str:
    """Show files in the slicer's window so a person can look at them."""
    slicer = config.slicer(cfg, slicer_key)
    paths = [str(config.resolve_file(cfg, f, MODEL_SUFFIXES + (".gcode",))) for f in files]
    if platform.system() == "Darwin":
        bundle = next((p for p in Path(slicer["executable"] or "").parents if p.suffix == ".app"), None)
        run = subprocess.run(["open", "-a", str(bundle or slicer["app_name"]), *paths],
                             capture_output=True, text=True)
        if run.returncode != 0:
            raise SlicingError(run.stderr.strip() or f"{slicer['app_name']} was not found")
    elif slicer["executable"]:
        subprocess.Popen([str(slicer["executable"]), *paths], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
    else:
        raise SlicingError(f"{slicer['app_name']} was not found")
    return f"Opened {len(paths)} file(s) in {slicer['app_name']}"
