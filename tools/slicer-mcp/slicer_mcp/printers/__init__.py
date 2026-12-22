"""Printers reachable over the local network."""
from __future__ import annotations

from .base import PrinterError
from .bambu import BambuPrinter
from .moonraker import MoonrakerPrinter

TYPES = {"snapmaker_u1": MoonrakerPrinter, "moonraker": MoonrakerPrinter, "bambu": BambuPrinter}


def get(cfg: dict, name: str):
    printers = cfg.get("printers", {})
    if name not in printers:
        known = ", ".join(printers) or "none yet"
        raise PrinterError(f"No printer called '{name}'. Configured: {known}")
    entry = printers[name]
    kind = entry.get("type")
    if kind not in TYPES:
        raise PrinterError(f"Printer '{name}' has unknown type '{kind}'. Use one of: {', '.join(TYPES)}")
    return TYPES[kind](name, entry)


__all__ = ["get", "PrinterError", "TYPES"]
