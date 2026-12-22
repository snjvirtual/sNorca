"""Printer actions that may need a person's approval first."""
from __future__ import annotations

import json
import secrets
import time
from pathlib import Path

from . import approval, config, printers

PENDING_SECONDS = 3600


def pending_dir(cfg: dict) -> Path:
    path = config.HOME_DIR / "pending"
    if cfg.get("pending_dir"):
        path = Path(cfg["pending_dir"]).expanduser()
    path.mkdir(parents=True, exist_ok=True)
    return path


def describe(request: dict) -> str:
    action, name = request["action"], request["printer"]
    if action == "start":
        extra = ", ".join(f"{k}={v}" for k, v in request.get("options", {}).items())
        return (f"Start printing '{request['file']}' on {name}?"
                + (f"\nOptions: {extra}" if extra else "")
                + "\n\nCheck that the bed is clear and the right filament is loaded.")
    return f"{action.capitalize()} the print on {name}?"


def execute(cfg: dict, request: dict) -> str:
    printer = printers.get(cfg, request["printer"])
    action = request["action"]
    if action == "start":
        printer.start(request["file"], **request.get("options", {}))
        return f"Started '{request['file']}' on {printer.name}"
    getattr(printer, action)()
    return f"Sent {action} to {printer.name}"


def guarded(cfg: dict, request: dict) -> dict:
    printers.get(cfg, request["printer"])  # fail early on a bad name
    how = approval.mode(cfg)
    if how == "terminal":
        code = secrets.token_hex(4)
        record = {**request, "created": time.time()}
        (pending_dir(cfg) / f"{code}.json").write_text(json.dumps(record), encoding="utf-8")
        return {"done": False, "status": "waiting for a person",
                "tell_the_user": f"Nothing has happened yet. To approve, run in a terminal: slicer-mcp approve {code}"}
    if how == "dialog" and not approval.ask(describe(request)):
        return {"done": False, "status": "not approved",
                "tell_the_user": "The request was declined or timed out. Do not retry unless they ask."}
    return {"done": True, "status": execute(cfg, request)}
