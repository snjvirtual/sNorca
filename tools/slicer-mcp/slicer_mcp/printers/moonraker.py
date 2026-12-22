"""Snapmaker U1 and other Klipper printers, through Moonraker."""
from __future__ import annotations

import json
import time
import uuid
from pathlib import Path
from urllib import error, parse, request

import websocket

from .base import PrinterError, require

BUSY = ("printing", "paused")


class MoonrakerPrinter:
    upload_suffixes = (".gcode",)

    def __init__(self, name: str, entry: dict):
        self.name = name
        self.kind = entry.get("type")
        host = require(entry, name, "host")
        self.port = int(entry.get("port", 7125))
        self.base = f"http://{host}:{self.port}"
        self.ws_url = f"ws://{host}:{self.port}/websocket"
        self.api_key = entry.get("api_key")
        self.snapshot_url = entry.get("snapshot_url")

    def _call(self, path: str, data: bytes | None = None, headers: dict | None = None,
              method: str | None = None, timeout: float = 30) -> tuple[bytes, dict]:
        headers = dict(headers or {})
        if self.api_key:
            headers["X-Api-Key"] = self.api_key
        url = path if path.startswith("http") else self.base + path
        req = request.Request(url, data=data, headers=headers, method=method)
        try:
            with request.urlopen(req, timeout=timeout) as resp:
                return resp.read(), dict(resp.headers)
        except error.HTTPError as exc:
            detail = exc.read().decode("utf-8", "replace")[:500]
            raise PrinterError(f"{self.name} answered {exc.code}: {detail}") from exc
        except (error.URLError, OSError) as exc:
            raise PrinterError(f"Cannot reach {self.name} at {self.base}: {exc}") from exc

    def _json(self, path: str, **kwargs):
        body, _ = self._call(path, **kwargs)
        return json.loads(body or b"{}").get("result")

    def status(self) -> dict:
        objects = ["print_stats", "virtual_sdcard", "display_status", "heater_bed",
                   "extruder", "extruder1", "extruder2", "extruder3"]
        status = self._json("/printer/objects/query?" + "&".join(objects))["status"]
        stats = status.get("print_stats", {})
        progress = status.get("display_status", {}).get("progress") or status.get("virtual_sdcard", {}).get("progress", 0)
        temps = {
            key: {"now": value.get("temperature"), "target": value.get("target")}
            for key, value in status.items()
            if key.startswith(("extruder", "heater_bed")) and value
        }
        return {
            "state": stats.get("state", "unknown"),
            "file": stats.get("filename") or None,
            "progress_percent": round((progress or 0) * 100, 1),
            "print_seconds": stats.get("print_duration"),
            "layer": (stats.get("info") or {}).get("current_layer"),
            "total_layers": (stats.get("info") or {}).get("total_layer"),
            "message": stats.get("message") or None,
            "temperatures": temps,
        }

    def upload(self, path: Path, remote_name: str) -> str:
        boundary = uuid.uuid4().hex
        head = (
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"root\"\r\n\r\ngcodes\r\n"
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{remote_name}\"\r\n"
            "Content-Type: application/octet-stream\r\n\r\n"
        ).encode()
        body = head + path.read_bytes() + f"\r\n--{boundary}--\r\n".encode()
        self._call("/server/files/upload", data=body, method="POST", timeout=600,
                   headers={"Content-Type": f"multipart/form-data; boundary={boundary}"})
        return remote_name

    def list_files(self) -> list[str]:
        files = self._json("/server/files/list?root=gcodes") or []
        files.sort(key=lambda f: f.get("modified", 0), reverse=True)
        return [f["path"] for f in files]

    def start(self, remote_name: str, **_) -> None:
        state = self.status()["state"]
        if state in BUSY:
            raise PrinterError(f"{self.name} is {state}; wait for that job or cancel it first")
        self._call("/printer/print/start?" + parse.urlencode({"filename": remote_name}), data=b"", method="POST")

    def pause(self) -> None:
        self._call("/printer/print/pause", data=b"", method="POST")

    def resume(self) -> None:
        self._call("/printer/print/resume", data=b"", method="POST")

    def cancel(self) -> None:
        self._call("/printer/print/cancel", data=b"", method="POST")

    # Camera

    def camera_snapshot(self) -> bytes:
        if self.snapshot_url:
            return self._call(self.snapshot_url)[0]
        if self.kind == "snapmaker_u1":
            return self._u1_snapshot()
        cams = (self._json("/server/webcams/list") or {}).get("webcams", [])
        if not cams:
            raise PrinterError(f"{self.name} lists no webcam; set snapshot_url in the config")
        url = cams[0].get("snapshot_url", "")
        if url.startswith("/"):
            url = self.base.rsplit(":", 1)[0] + url
        return self._call(url)[0]

    def _u1_snapshot(self) -> bytes:
        """The U1's stock camera only writes frames after being asked to."""
        path = "/server/files/camera/monitor.jpg"
        before = self._modified(path)
        headers = [f"X-Api-Key: {self.api_key}"] if self.api_key else []
        try:
            ws = websocket.create_connection(self.ws_url, timeout=10, header=headers, suppress_origin=True)
            try:
                ws.send(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "camera.start_monitor",
                                    "params": {"domain": "lan", "interval": 0}}))
                for _ in range(50):
                    reply = json.loads(ws.recv())
                    if reply.get("id") == 1:
                        if "error" in reply:
                            raise PrinterError(f"{self.name} refused the camera: {reply['error'].get('message')}")
                        break
            finally:
                ws.close()
        except (websocket.WebSocketException, OSError) as exc:
            raise PrinterError(f"Cannot wake the camera on {self.name}: {exc}") from exc
        deadline = time.monotonic() + 6
        while time.monotonic() < deadline:
            now = self._modified(path)
            if now and now != before:
                break
            time.sleep(0.5)
        else:
            raise PrinterError(f"{self.name} did not produce a new camera frame")
        return self._call(f"{path}?t={int(time.time())}")[0]

    def _modified(self, path: str) -> str | None:
        try:
            _, headers = self._call(path, method="HEAD", timeout=5)
        except PrinterError:
            return None
        return next((v for k, v in headers.items() if k.lower() == "last-modified"), None)
