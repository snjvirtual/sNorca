"""slicer-mcp [serve | chat | approve CODE | check]"""
from __future__ import annotations

import argparse
import json
import re
import sys
import time

from . import actions, config, printers


def approve(code: str) -> int:
    if not sys.stdin.isatty():
        print("Approval has to be typed by a person in a terminal.")
        return 1
    if not re.fullmatch(r"[0-9a-f]{8}", code):
        print("That is not a request code.")
        return 1
    cfg = config.load()
    path = actions.pending_dir(cfg) / f"{code}.json"
    if not path.exists():
        print("No such request.")
        return 1
    request = json.loads(path.read_text(encoding="utf-8"))
    if time.time() - request["created"] > actions.PENDING_SECONDS:
        path.unlink()
        print("That request is over an hour old. Ask again.")
        return 1
    print(actions.describe(request))
    if input("Type yes to go ahead: ").strip().lower() != "yes":
        print("Nothing done.")
        return 1
    path.unlink()
    print(actions.execute(cfg, request))
    return 0


def check() -> int:
    """Report what is set up and whether each printer answers."""
    cfg = config.load()
    print(f"Config: {config.config_path()}{'' if config.config_path().exists() else ' (missing)'}")
    for key in config.APP_NAMES:
        info = config.slicer(cfg, key)
        print(f"Slicer {key}: {info['executable'] or 'not found'}; {len(info['profile_dirs'])} preset folder(s)")
    for name in cfg.get("printers", {}):
        for label, call in (("status", "status"), ("camera", "camera_snapshot")):
            try:
                value = getattr(printers.get(cfg, name), call)()
                print(f"Printer {name} {label}: {value['state'] if label == 'status' else f'{len(value)} bytes'}")
            except (printers.PrinterError, OSError) as exc:
                print(f"Printer {name} {label}: FAILED: {exc}")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(prog="slicer-mcp", description=__doc__)
    sub = parser.add_subparsers(dest="command")
    serve = sub.add_parser("serve", help="run the MCP server (default, over stdio)")
    serve.add_argument("--http", action="store_true", help="serve on http://127.0.0.1:PORT/mcp instead")
    serve.add_argument("--port", type=int, default=8765)
    sub.add_parser("check", help="test the setup")
    ok = sub.add_parser("approve", help="approve a waiting printer request")
    ok.add_argument("code")
    from . import harness
    harness.add_arguments(sub.add_parser("chat", help="let a local model use the tools"))
    args = parser.parse_args()

    if args.command == "approve":
        sys.exit(approve(args.code))
    if args.command == "check":
        sys.exit(check())
    if args.command == "chat":
        sys.exit(harness.run(args))
    from .server import server
    if args.command == "serve" and args.http:
        # Loopback only: there is no login on this endpoint.
        server.run("streamable-http", host="127.0.0.1", port=args.port)
    else:
        server.run("stdio")


if __name__ == "__main__":
    main()
