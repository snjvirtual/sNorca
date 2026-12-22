"""Find slicer presets and flatten their inheritance for the command line.

The slicers' command line loads exactly the JSON file it is given and ignores
"inherits", so a preset has to be merged with its parents before slicing.
"""
from __future__ import annotations

import json
from pathlib import Path

KINDS = ("machine", "process", "filament")


class ProfileError(Exception):
    pass


def index(profile_dirs: list[Path]) -> dict[str, dict[str, list[dict]]]:
    """{kind: {name: [{data, vendor}, ...]}} for every preset found."""
    found: dict[str, dict[str, list[dict]]] = {k: {} for k in KINDS}
    for root in profile_dirs:
        for path in sorted(root.rglob("*.json")):
            parts = path.relative_to(root).parts
            kind = next((p for p in parts[:-1] if p in KINDS), None)
            if kind is None:
                continue
            try:
                data = json.loads(path.read_text(encoding="utf-8-sig"))
            except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                continue
            if not isinstance(data, dict):
                continue
            name = data.get("name") or path.stem
            # <root>/<vendor>/<kind>/...; user presets sit at <root>/<id>/<kind>/...
            vendor = parts[0] if parts[0] != kind else root.name
            is_user = root.name == "user" or str(data.get("from", "")).lower() == "user"
            found[kind].setdefault(name, []).append({"data": data, "vendor": vendor, "user": is_user})
    return found


def _lookup(table: dict, name: str, vendor: str | None) -> dict:
    entries = table.get(name)
    if not entries:
        raise ProfileError(f"No preset called '{name}'")
    for wanted in (vendor, "OrcaFilamentLibrary"):
        for entry in entries:
            if entry["vendor"] == wanted:
                return entry
    return entries[0]


def flatten(idx: dict, kind: str, name: str) -> dict:
    """One self-contained preset, parents first so the child wins."""
    table = idx[kind]
    leaf = _lookup(table, name, None)
    chain = [leaf]
    seen = {name}
    while chain[-1]["data"].get("inherits"):
        parent = chain[-1]["data"]["inherits"]
        if parent in seen:
            raise ProfileError(f"Preset '{name}' inherits itself through '{parent}'")
        seen.add(parent)
        chain.append(_lookup(table, parent, chain[-1]["vendor"]))

    merged: dict = {}
    for entry in reversed(chain):
        # BBL presets pull shared G-code blocks in with "include".
        for template in entry["data"].get("include", []) or []:
            if template in table:
                data = _lookup(table, template, entry["vendor"])["data"]
                merged.update({k: v for k, v in data.items() if k not in ("name", "type", "from", "instantiation", "inherits")})
        merged.update(entry["data"])
    merged.pop("include", None)
    merged["type"] = kind
    merged["name"] = name
    if leaf["user"]:
        # The slicer checks compatibility against the system preset it came from.
        merged["from"] = "User"
        merged["inherits"] = next((e["data"]["name"] for e in chain[1:] if not e["user"]), "")
    else:
        merged["from"] = "system"
        merged.pop("inherits", None)
    return merged


def search(idx: dict, kind: str, query: str = "", limit: int = 80) -> list[str]:
    """Names of selectable presets that contain every word of the query."""
    words = query.lower().split()
    names = []
    for name, entries in idx[kind].items():
        data = entries[0]["data"]
        if str(data.get("instantiation", "true")).lower() == "false":
            continue
        if all(w in name.lower() for w in words):
            names.append(name)
    return sorted(names)[:limit]
