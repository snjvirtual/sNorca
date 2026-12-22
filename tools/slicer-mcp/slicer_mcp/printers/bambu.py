"""Bambu Lab printers in LAN mode: MQTT for control, FTPS for files, camera.

Recent firmware only accepts commands with Developer Mode switched on
(printer screen: Settings, LAN Only, Developer Mode). The printers use
self-signed certificates, so certificates are not verified on the LAN.
"""
from __future__ import annotations

import ftplib
import json
import shutil
import socket
import ssl
import struct
import subprocess
import threading
import time
import zipfile
from pathlib import Path

import paho.mqtt.client as mqtt

from .base import PrinterError, require

BUSY = ("RUNNING", "PREPARE", "PAUSE", "SLICING")


def _tls() -> ssl.SSLContext:
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    return ctx


class _ImplicitFTPS(ftplib.FTP_TLS):
    """TLS from the first byte, and the data channel reuses the TLS session."""

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self._sock = None

    @property
    def sock(self):
        return self._sock

    @sock.setter
    def sock(self, value):
        if value is not None and not isinstance(value, ssl.SSLSocket):
            value = self.context.wrap_socket(value)
        self._sock = value

    def ntransfercmd(self, cmd, rest=None):
        conn, size = ftplib.FTP.ntransfercmd(self, cmd, rest)
        if self._prot_p:
            conn = self.context.wrap_socket(conn, server_hostname=self.host, session=self.sock.session)
        return conn, size

    def storbinary(self, cmd, fp, blocksize=65536, callback=None, rest=None):
        # Some of these printers never answer the closing TLS handshake, which
        # ftplib waits for. Send our half, wait briefly, then close.
        self.voidcmd("TYPE I")
        with self.transfercmd(cmd, rest) as conn:
            while buf := fp.read(blocksize):
                conn.sendall(buf)
            if isinstance(conn, ssl.SSLSocket):
                conn.settimeout(5)
                try:
                    conn.unwrap()
                except (OSError, ValueError):
                    pass
        return self.voidresp()


class BambuPrinter:
    upload_suffixes = (".3mf",)

    def __init__(self, name: str, entry: dict):
        self.name = name
        self.kind = "bambu"
        self.host = require(entry, name, "host")
        self.serial = require(entry, name, "serial")
        self.code = require(entry, name, "access_code")
        self.mqtt_port = int(entry.get("mqtt_port", 8883))
        self.ftp_port = int(entry.get("ftp_port", 990))
        self.camera_port = int(entry.get("camera_port", 6000))
        self.camera = entry.get("camera", "auto")
        self.tls = entry.get("tls", True)

    # MQTT

    def _session(self, command: dict | None = None, wait: float = 10) -> tuple[dict, dict | None]:
        """Connect, ask for the full state, optionally send one command.

        Returns (state, reply to the command).
        """
        state: dict = {}
        reply: dict = {}
        have_state = threading.Event()
        have_reply = threading.Event()
        connected = threading.Event()
        failure: list[str] = []

        def on_connect(client, _userdata, _flags, reason, _props=None):
            if reason.is_failure:
                failure.append(str(reason))
                connected.set()
                return
            client.subscribe(f"device/{self.serial}/report")

        def on_subscribe(client, *_):
            connected.set()
            client.publish(f"device/{self.serial}/request",
                           json.dumps({"pushing": {"sequence_id": "0", "command": "pushall"}}))

        def on_message(_client, _userdata, message):
            try:
                payload = json.loads(message.payload)
            except ValueError:
                return
            report = payload.get("print")
            if not isinstance(report, dict):
                return
            if command and report.get("command") == command["command"] and "result" in report:
                reply.update(report)
                have_reply.set()
            state.update(report)
            if "gcode_state" in state:
                have_state.set()

        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        client.username_pw_set("bblp", self.code)
        if self.tls:
            client.tls_set_context(_tls())
        client.on_connect, client.on_subscribe, client.on_message = on_connect, on_subscribe, on_message
        try:
            client.connect(self.host, self.mqtt_port, keepalive=30)
        except (OSError, ssl.SSLError) as exc:
            raise PrinterError(f"Cannot reach {self.name} at {self.host}: {exc}") from exc
        client.loop_start()
        try:
            if not connected.wait(wait) or failure:
                why = failure[0] if failure else "no answer"
                raise PrinterError(f"{self.name} refused the connection ({why}); check the access code")
            if not have_state.wait(wait):
                raise PrinterError(f"{self.name} sent no status; check the serial number")
            if command:
                client.publish(f"device/{self.serial}/request", json.dumps({"print": command}), qos=1)
                have_reply.wait(wait)
        finally:
            client.disconnect()
            client.loop_stop()
        return state, (reply or None)

    def _command(self, command: dict) -> None:
        _, reply = self._session(command)
        if reply is None:
            raise PrinterError(f"{self.name} did not acknowledge '{command['command']}'. "
                               "Check that Developer Mode is on, then look at the printer.")
        if str(reply.get("result", "")).lower() != "success":
            raise PrinterError(f"{self.name} rejected '{command['command']}': {reply.get('reason') or reply.get('result')}")

    def status(self) -> dict:
        state, _ = self._session()
        return {
            "state": state.get("gcode_state", "unknown"),
            "file": state.get("subtask_name") or state.get("gcode_file") or None,
            "progress_percent": state.get("mc_percent"),
            "remaining_minutes": state.get("mc_remaining_time"),
            "layer": state.get("layer_num"),
            "total_layers": state.get("total_layer_num"),
            "error_code": state.get("print_error") or None,
            "temperatures": {
                "nozzle": {"now": state.get("nozzle_temper"), "target": state.get("nozzle_target_temper")},
                "heater_bed": {"now": state.get("bed_temper"), "target": state.get("bed_target_temper")},
            },
        }

    def pause(self) -> None:
        self._command({"sequence_id": "0", "command": "pause"})

    def resume(self) -> None:
        self._command({"sequence_id": "0", "command": "resume"})

    def cancel(self) -> None:
        self._command({"sequence_id": "0", "command": "stop"})

    def start(self, remote_name: str, plate: int = 1, use_ams: bool = False,
              ams_mapping: list[int] | None = None, bed_leveling: bool = True,
              timelapse: bool = False, **_) -> None:
        state = self.status()["state"]
        if state in BUSY:
            raise PrinterError(f"{self.name} is {state}; wait for that job or cancel it first")
        self._command({
            "sequence_id": "0",
            "command": "project_file",
            "param": f"Metadata/plate_{int(plate)}.gcode",
            "url": f"ftp:///{remote_name}",
            "file": remote_name,
            "subtask_name": remote_name.removesuffix(".gcode.3mf").removesuffix(".3mf"),
            "bed_type": "auto",
            "bed_leveling": bed_leveling,
            "flow_cali": False,
            "vibration_cali": False,
            "layer_inspect": False,
            "timelapse": timelapse,
            "use_ams": use_ams,
            "ams_mapping": ams_mapping if ams_mapping is not None else ([0] if use_ams else []),
            "project_id": "0", "profile_id": "0", "task_id": "0", "subtask_id": "0",
        })

    # Files

    def _ftp(self) -> ftplib.FTP:
        try:
            if self.tls:
                ftp = _ImplicitFTPS(context=_tls())
            else:
                ftp = ftplib.FTP()
            ftp.connect(self.host, self.ftp_port, timeout=60)
            ftp.login("bblp", self.code)
            if self.tls:
                ftp.prot_p()
            return ftp
        except (OSError, ftplib.Error) as exc:
            raise PrinterError(f"File access to {self.name} failed: {exc}") from exc

    def upload(self, path: Path, remote_name: str) -> str:
        if not zipfile.is_zipfile(path):
            raise PrinterError("Bambu printers need the sliced .gcode.3mf file")
        with zipfile.ZipFile(path) as zf:
            if not any(n.startswith("Metadata/plate_") and n.endswith(".gcode") for n in zf.namelist()):
                raise PrinterError(f"{path.name} holds no sliced plate; slice it first")
        ftp = self._ftp()
        try:
            with path.open("rb") as fh:
                ftp.storbinary(f"STOR {remote_name}", fh)
        except (OSError, ftplib.Error) as exc:
            raise PrinterError(f"Upload to {self.name} failed: {exc}") from exc
        finally:
            ftp.close()
        return remote_name

    def list_files(self) -> list[str]:
        ftp = self._ftp()
        try:
            return sorted(n for n in ftp.nlst() if n.endswith(".3mf"))
        except (OSError, ftplib.Error) as exc:
            raise PrinterError(f"Listing files on {self.name} failed: {exc}") from exc
        finally:
            ftp.close()

    # Camera

    def camera_snapshot(self) -> bytes:
        errors = []
        if self.camera in ("auto", "jpeg"):
            try:
                return self._jpeg_frame()
            except (OSError, PrinterError) as exc:
                errors.append(f"port {self.camera_port}: {exc}")
        if self.camera in ("auto", "rtsps"):
            try:
                return self._rtsps_frame()
            except (OSError, PrinterError, subprocess.SubprocessError) as exc:
                errors.append(f"RTSPS: {exc}")
        raise PrinterError(f"No camera frame from {self.name} ({'; '.join(errors)})")

    def _jpeg_frame(self) -> bytes:
        """A1 and P1 series: length-prefixed JPEGs on port 6000."""
        auth = struct.pack("<IIII32s32s", 0x40, 0x3000, 0, 0, b"bblp", self.code.encode())
        raw = socket.create_connection((self.host, self.camera_port), timeout=10)
        with (_tls().wrap_socket(raw, server_hostname=self.host) if self.tls else raw) as sock:
            sock.sendall(auth)

            def read(count: int) -> bytes:
                data = bytearray()
                while len(data) < count:
                    chunk = sock.recv(count - len(data))
                    if not chunk:
                        raise PrinterError("the camera closed the connection")
                    data += chunk
                return bytes(data)

            size = struct.unpack("<I", read(16)[:4])[0]
            if not 0 < size < 10_000_000:
                raise PrinterError("unexpected camera data")
            frame = read(size)
        if not frame.startswith(b"\xff\xd8"):
            raise PrinterError("unexpected camera data")
        return frame

    def _rtsps_frame(self) -> bytes:
        """X1, H2 and P2 series stream H.264; ffmpeg takes one picture."""
        ffmpeg = shutil.which("ffmpeg")
        if not ffmpeg:
            raise PrinterError("install ffmpeg to read this printer's camera")
        url = f"rtsps://bblp:{self.code}@{self.host}:322/streaming/live/1"
        run = subprocess.run(
            [ffmpeg, "-loglevel", "error", "-rtsp_transport", "tcp", "-i", url,
             "-frames:v", "1", "-f", "image2", "-c:v", "mjpeg", "pipe:1"],
            capture_output=True, timeout=30,
        )
        if run.returncode != 0 or not run.stdout:
            message = run.stderr.decode("utf-8", "replace").replace(self.code, "***")
            raise PrinterError(message.strip()[-300:] or "no picture")
        return run.stdout
