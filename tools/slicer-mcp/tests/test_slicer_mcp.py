"""Runs against stand-in printers on localhost. No hardware or slicer needed.

    pip install -e . pytest && pytest tests
"""
import asyncio
import base64
import hashlib
import json
import socket
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import pytest
from mcp import Client

from slicer_mcp import actions, approval, cli, config, profiles, server, slicing

JPEG = b"\xff\xd8\xff\xe0fake-picture\xff\xd9"


class FakeMoonraker(BaseHTTPRequestHandler):
    """HTTP API and the websocket call that wakes the U1 camera."""

    files: list = []
    started: list = []
    state = "standby"
    frame_time = 0

    def log_message(self, *args):
        pass

    def send(self, body=b"", status=200, headers=None):
        self.send_response(status)
        for key, value in (headers or {}).items():
            self.send_header(key, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def result(self, value):
        self.send(json.dumps({"result": value}).encode())

    def do_HEAD(self):
        self.send(headers={"Last-Modified": str(type(self).frame_time)})

    def do_GET(self):
        if self.path == "/websocket":
            return self.websocket()
        if self.path.startswith("/server/files/camera/monitor.jpg"):
            return self.send(JPEG)
        if self.path.startswith("/server/files/list"):
            return self.result([{"path": name, "modified": 1} for name in self.files])
        if self.path.startswith("/printer/objects/query"):
            return self.result({"status": {
                "print_stats": {"state": type(self).state, "filename": "", "info": {}},
                "display_status": {"progress": 0.5},
                "extruder": {"temperature": 25.0, "target": 0},
            }})
        self.send(status=404)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.path == "/server/files/upload":
            self.files.append(body.split(b'filename="')[1].split(b'"')[0].decode())
        elif self.path.startswith("/printer/print/"):
            self.started.append(self.path)
        self.result("ok")

    def websocket(self):
        accept = base64.b64encode(hashlib.sha1(
            (self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        first, second = self.rfile.read(2)
        length = second & 0x7F
        if length == 126:
            length = struct.unpack(">H", self.rfile.read(2))[0]
        mask = self.rfile.read(4)
        message = json.loads(bytes(b ^ mask[i % 4] for i, b in enumerate(self.rfile.read(length))))
        assert message["method"] == "camera.start_monitor"
        type(self).frame_time += 1
        reply = json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": {}}).encode()
        self.wfile.write(bytes([0x81, len(reply)]) + reply)
        self.wfile.flush()
        self.close_connection = True


@pytest.fixture
def setup(tmp_path, monkeypatch):
    FakeMoonraker.files, FakeMoonraker.started, FakeMoonraker.state = [], [], "standby"
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), FakeMoonraker)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    cfg = {
        "workspace": str(tmp_path / "ws"), "model_dirs": [], "pending_dir": str(tmp_path / "pending"),
        "approval": "dialog",
        "printers": {"u1": {"type": "snapmaker_u1", "host": "127.0.0.1", "port": httpd.server_port}},
    }
    path = tmp_path / "config.json"
    path.write_text(json.dumps(cfg))
    monkeypatch.setenv("SLICER_MCP_CONFIG", str(path))
    (tmp_path / "ws").mkdir()
    (tmp_path / "ws" / "part.gcode").write_text("G28\n")
    yield tmp_path, cfg, path
    httpd.shutdown()


def call(name, **arguments):
    async def go():
        async with Client(server.server) as client:
            return await client.call_tool(name, arguments)
    return asyncio.run(go())


def text(result):
    return " ".join(b.text for b in result.content if b.type == "text")


def test_upload_status_and_camera(setup):
    assert not call("upload_to_printer", printer="u1", file="part.gcode").is_error
    assert FakeMoonraker.files == ["part.gcode"]
    assert FakeMoonraker.started == []  # uploading never starts a print
    again = call("upload_to_printer", printer="u1", file="part.gcode")
    assert again.is_error and "already on the printer" in text(again)
    assert "standby" in text(call("printer_status", printer="u1"))
    picture = call("camera_snapshot", printer="u1").content[0]
    assert base64.b64decode(picture.data) == JPEG


def test_print_needs_a_yes(setup, monkeypatch):
    FakeMoonraker.files = ["part.gcode"]
    asked = []
    monkeypatch.setattr(approval, "ask", lambda message: asked.append(message) or False)
    assert "not approved" in text(call("start_print", printer="u1", remote_name="part.gcode"))
    assert call("cancel_print", printer="u1") and FakeMoonraker.started == []
    assert "bed is clear" in asked[0]
    monkeypatch.setattr(approval, "ask", lambda message: True)
    assert json.loads(text(call("start_print", printer="u1", remote_name="part.gcode")))["done"] is True
    assert FakeMoonraker.started == ["/printer/print/start?filename=part.gcode"]


def test_busy_printer_is_not_restarted(setup, monkeypatch):
    FakeMoonraker.files, FakeMoonraker.state = ["part.gcode"], "printing"
    monkeypatch.setattr(approval, "ask", lambda message: True)
    result = call("start_print", printer="u1", remote_name="part.gcode")
    assert result.is_error and FakeMoonraker.started == []


def test_terminal_approval(setup, monkeypatch):
    tmp_path, cfg, path = setup
    FakeMoonraker.files = ["part.gcode"]
    path.write_text(json.dumps({**cfg, "approval": "terminal"}))
    reply = json.loads(text(call("start_print", printer="u1", remote_name="part.gcode")))
    assert reply["done"] is False and FakeMoonraker.started == []
    code = reply["tell_the_user"].split()[-1]
    monkeypatch.setattr("sys.stdin.isatty", lambda: False, raising=False)
    assert cli.approve(code) == 1 and FakeMoonraker.started == []  # not from a script
    monkeypatch.setattr("sys.stdin.isatty", lambda: True, raising=False)
    monkeypatch.setattr("builtins.input", lambda prompt: "yes")
    assert cli.approve(code) == 0 and len(FakeMoonraker.started) == 1
    assert cli.approve(code) == 1  # one use only


def test_files_outside_allowed_folders_are_refused(setup):
    tmp_path, cfg, _ = setup
    (tmp_path / "secret.gcode").write_text("x")
    for name in (str(tmp_path / "secret.gcode"), "../secret.gcode"):
        with pytest.raises(config.ConfigError):
            config.resolve_file(config.load(), name, (".gcode",))


def test_presets_are_flattened(tmp_path):
    folder = tmp_path / "Vendor" / "process"
    folder.mkdir(parents=True)
    (folder / "base.json").write_text(json.dumps(
        {"name": "base", "instantiation": "false", "layer_height": "0.2", "wall_loops": "2"}))
    (folder / "child.json").write_text(json.dumps(
        {"name": "child", "from": "system", "inherits": "base", "wall_loops": "3"}))
    index = profiles.index([tmp_path])
    merged = profiles.flatten(index, "process", "child")
    assert (merged["layer_height"], merged["wall_loops"], merged["from"]) == ("0.2", "3", "system")
    assert "inherits" not in merged
    assert profiles.search(index, "process") == ["child"]


def test_gcode_summary():
    text_ = "; model printing time: 1m; total estimated time: 2m 5s\n; filament used [g] = 5.9\n"
    assert slicing.gcode_summary(text_) == {"print_time": "2m 5s", "filament_g": "5.9"}


def test_dialog_is_the_default_on_a_mac(monkeypatch):
    monkeypatch.setattr("platform.system", lambda: "Darwin")
    assert approval.mode({}) == "dialog"
