"""A person confirms anything that moves a printer in a way that is hard to undo.

The question is shown on this computer, outside the chat, so a model cannot
answer it by writing text.

  "dialog"   a system dialog (default where there is a screen)
  "terminal" the request waits until someone runs: slicer-mcp approve CODE
  "off"      no question is asked
"""
from __future__ import annotations

import os
import platform
import shutil
import subprocess

TIMEOUT = 120


def mode(cfg: dict) -> str:
    chosen = cfg.get("approval")
    if chosen is None:
        system = platform.system()
        has_screen = system in ("Darwin", "Windows") or (os.environ.get("DISPLAY") and shutil.which("zenity"))
        chosen = "dialog" if has_screen else "terminal"
    if chosen not in ("dialog", "terminal", "off"):
        raise ValueError(f"approval must be dialog, terminal or off, not '{chosen}'")
    return chosen


def ask(message: str) -> bool:
    """Show the dialog. Anything other than an explicit yes is a no."""
    system = platform.system()
    try:
        if system == "Darwin":
            script = (
                "on run argv\n"
                'set r to display dialog (item 1 of argv) with title "Printer request" '
                'buttons {"Cancel", "Allow"} default button "Cancel" with icon caution '
                f"giving up after {TIMEOUT}\n"
                'if gave up of r then return "no"\n'
                "return button returned of r\n"
                "end run"
            )
            run = subprocess.run(["osascript", "-e", script, message], capture_output=True,
                                 text=True, timeout=TIMEOUT + 30)
            return run.returncode == 0 and run.stdout.strip() == "Allow"
        if system == "Windows":
            import ctypes
            # Yes/No, warning icon, No preselected, on top of other windows.
            flags = 0x4 | 0x30 | 0x100 | 0x40000
            answer = ctypes.windll.user32.MessageBoxTimeoutW(None, message, "Printer request", flags, 0, TIMEOUT * 1000)
            return answer == 6
        run = subprocess.run(["zenity", "--question", "--default-cancel", "--no-markup",
                              f"--timeout={TIMEOUT}", "--title=Printer request", f"--text={message}"],
                             timeout=TIMEOUT + 30)
        return run.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False
