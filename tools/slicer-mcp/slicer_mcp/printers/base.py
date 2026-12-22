from __future__ import annotations


class PrinterError(Exception):
    pass


def require(entry: dict, name: str, key: str) -> str:
    if not entry.get(key):
        raise PrinterError(f"Printer '{name}' needs '{key}' in the config file")
    return str(entry[key])
