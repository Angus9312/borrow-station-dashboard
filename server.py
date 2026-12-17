#!/usr/bin/env python3
"""Serve the BorrowStation dashboard and bridge its RTSP feed to the browser."""

from __future__ import annotations

import argparse
from contextlib import closing
from datetime import datetime, timedelta, timezone
from functools import partial
from hashlib import sha256
from http.client import HTTPException, HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from ipaddress import IPv4Address
import json
import mimetypes
import os
from pathlib import Path
import re
import select
import shutil
import sqlite3
import subprocess
import threading
import time
from urllib.parse import parse_qs, urlsplit
from uuid import uuid4
import webbrowser

from recordings import Recordings

ROOT = Path(__file__).resolve().parent
PAGE_SIZE = 12
POLL_SECONDS = 0.6
STALE_SECONDS = 2.5
FRAME_BOUNDARY = b"--stationframe"


def private_address(value):
    address = IPv4Address(value)
    if not address.is_private or address.is_unspecified or address.is_link_local:
        raise ValueError("請輸入同一區網上的開發板 IPv4 位址。")
    return str(address)


def get_board_status(address):
    with closing(HTTPConnection(address, timeout=1.2)) as connection:
        connection.request("GET", "/status", headers={"Connection": "close"})
        response = connection.getresponse()
        if response.status != 200:
            raise ValueError(f"開發板回傳 HTTP {response.status}")
        payload = response.read(16385)
    if len(payload) > 16384:
        raise ValueError("開發板回應太大")
    try:
        status = json.loads(payload)
    except (UnicodeDecodeError, json.JSONDecodeError):
        # A shipped firmware wrote bootId over the tail of the UTF-8 asset field.
        # Discard only that damaged field and let the configured asset name stand in.
        repaired, matches = re.subn(
            rb',"asset":"[^"\r\n]*"bootId":(?="[0-9a-f]{16}",)',
            b',"bootId":', payload, count=1,
        )
        if not matches:
            raise
        status = json.loads(repaired)
    if not isinstance(status, dict) or not isinstance(status.get("events"), list):
        raise ValueError("開發板狀態的格式不符")
    return status


class History:
    def __init__(self, path):
        self.path = path
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with closing(sqlite3.connect(self.path)) as connection, connection:
            connection.execute("""
                CREATE TABLE IF NOT EXISTS loan_events (
                    id INTEGER PRIMARY KEY, board TEXT NOT NULL, boot TEXT NOT NULL,
                    board_ms INTEGER NOT NULL, session INTEGER NOT NULL,
                    asset TEXT NOT NULL, borrower TEXT NOT NULL, action TEXT NOT NULL,
                    event_time TEXT NOT NULL, time_estimated INTEGER NOT NULL,
                    UNIQUE(board, boot, board_ms, session, action, borrower)
                )
            """)
            connection.execute("CREATE TABLE IF NOT EXISTS cleared_events (fingerprint BLOB PRIMARY KEY)")
            self.count = connection.execute("SELECT COUNT(*) FROM loan_events").fetchone()[0]
        self.revision = uuid4().hex

    @staticmethod
    def fingerprint(identity):
        return sha256(json.dumps(identity).encode()).digest()

    def add(self, board, status, default_asset):
        boot = status.get("bootId") or "legacy"
        uptime = status.get("uptimeMs")
        asset = status.get("asset") or default_asset
        now = datetime.now(timezone.utc)
        rows = []
        for event in reversed(status["events"]):
            if not isinstance(event, dict):
                continue
            action = event.get("action")
            borrower = event.get("borrower")
            milliseconds = event.get("ms")
            session = event.get("session")
            if (action not in ("borrow", "return") or borrower not in ("A", "B")
                    or type(milliseconds) is not int or type(session) is not int):
                continue
            estimated = type(uptime) is int
            age = ((uptime - milliseconds) & 0xFFFFFFFF) if estimated else 0
            event_time = now - timedelta(milliseconds=age)
            fingerprint = self.fingerprint((board, boot, milliseconds, session, borrower, action))
            rows.append((board, boot, milliseconds, session, asset, borrower,
                         action, event_time.isoformat(), int(estimated), fingerprint))

        if rows:
            with closing(sqlite3.connect(self.path)) as connection, connection:
                result = connection.executemany("""
                    INSERT OR IGNORE INTO loan_events
                    (board, boot, board_ms, session, asset, borrower, action, event_time, time_estimated)
                    SELECT ?, ?, ?, ?, ?, ?, ?, ?, ?
                    WHERE NOT EXISTS (SELECT 1 FROM cleared_events WHERE fingerprint = ?)
                """, rows)
                inserted = result.rowcount
            self.count += inserted
            if inserted:
                self.revision = uuid4().hex

    def clear(self):
        with closing(sqlite3.connect(self.path)) as connection, connection:
            # Retain the fingerprints so the AMB82 backlog cannot restore cleared rows.
            identities = connection.execute("SELECT board, boot, board_ms, session, borrower, action FROM loan_events")
            connection.executemany("INSERT OR IGNORE INTO cleared_events (fingerprint) VALUES (?)",
                                   ((self.fingerprint(identity),) for identity in identities))
            connection.execute("DELETE FROM loan_events")
        self.count = 0
        self.revision = uuid4().hex

    def page(self, page):
        with closing(sqlite3.connect(self.path)) as connection:
            connection.row_factory = sqlite3.Row
            count = connection.execute("SELECT COUNT(*) FROM loan_events").fetchone()[0]
            pages = max(1, (count + PAGE_SIZE - 1) // PAGE_SIZE)
            page = min(page, pages)
            rows = connection.execute("""
                SELECT asset, borrower, action, event_time, time_estimated
                FROM loan_events ORDER BY id DESC LIMIT ? OFFSET ?
            """, (PAGE_SIZE, (page - 1) * PAGE_SIZE)).fetchall()
        return {"rows": [dict(row) for row in rows], "page": page, "pages": pages,
                "count": count, "revision": self.revision}


class CameraFeed:
    """One FFmpeg connection to the board, shared by all dashboard tabs."""

    def __init__(self, ffmpeg, recordings=None):
        self.ffmpeg = ffmpeg
        self.recordings = Recordings(recordings if ffmpeg else None)
        self.changed = threading.Condition()
        self.source = None
        self.generation = 0
        self.latest = None
        self.sequence = 0
        self.closed = False
        self.worker = None

    def start(self):
        if self.ffmpeg:
            self.worker = threading.Thread(target=self.run, daemon=True, name="camera")
            self.worker.start()

    def choose(self, source):
        with self.changed:
            if source != self.source:
                self.source = source
                self.generation += 1
                self.latest = None
                self.changed.notify_all()

    def observe(self, address, status, source):
        with self.changed:
            self.recordings.observe(address, status, source)
            self.choose(source)

    def disconnect(self):
        with self.changed:
            self.recordings.end()
            self.choose(None)

    def snapshot(self):
        with self.changed:
            ready = self.latest is not None
            return self.generation, ready, *self.recordings.snapshot(ready)

    def stop(self):
        with self.changed:
            self.closed = True
            self.recordings.end()
            self.changed.notify_all()
        if self.worker is not None:
            self.worker.join()

    def active(self, generation):
        with self.changed:
            return not self.closed and self.generation == generation

    def next_frame(self, generation, after):
        with self.changed:
            self.changed.wait_for(
                lambda: self.closed or self.generation != generation
                or (self.latest is not None and self.sequence != after),
                timeout=2.0,
            )
            if self.closed or self.generation != generation:
                return None
            return (self.sequence, self.latest) if self.sequence != after else (after, None)

    @staticmethod
    def jpeg_frames(buffer):
        while True:
            start = buffer.find(FRAME_BOUNDARY)
            if start < 0:
                del buffer[:max(0, len(buffer) - len(FRAME_BOUNDARY))]
                return
            if start:
                del buffer[:start]
            end_headers = buffer.find(b"\r\n\r\n", len(FRAME_BOUNDARY))
            if end_headers == -1:
                if len(buffer) > 4096:
                    raise ValueError("無法解析影像標頭")
                return
            headers = buffer[:end_headers].lower().splitlines()
            size = next((int(line.split(b":", 1)[1]) for line in headers
                         if line.startswith(b"content-length:")), 0)
            if not 0 < size <= 2_000_000:
                raise ValueError("影像大小無效")
            start_frame = end_headers + 4
            end_frame = start_frame + size
            if len(buffer) < end_frame:
                return
            frame = bytes(buffer[start_frame:end_frame])
            del buffer[:end_frame]
            yield frame

    def receive(self, source, generation):
        address, port, _, _ = source
        with self.changed:
            if not self.active(generation):
                return
            recording, part = self.recordings.start_part()
        command = [
            self.ffmpeg, "-stdin" if part is not None else "-nostdin", "-loglevel", "error",
            "-rtsp_transport", "tcp", "-timeout", "3000000",
            "-i", f"rtsp://{address}:{port}/",
            "-map", "0:v:0", "-an", "-vf", "fps=8", "-c:v", "mjpeg", "-q:v", "5",
            "-f", "mpjpeg", "-boundary_tag", "stationframe", "-flush_packets", "1", "pipe:1",
        ]
        if part is not None:
            command += ["-map", "0:v:0", "-an", "-c:v", "copy", "-f", "tee",
                        f"[f=matroska:flush_packets=1:onfail=ignore]{part.name}|[f=null]/dev/null"]
        process = None
        received_frames = False
        try:
            process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                       stdin=subprocess.PIPE if part is not None else None,
                                       cwd=part.parent if part is not None else None)
            buffer = bytearray()
            last_frame = time.monotonic()
            while self.active(generation) and time.monotonic() - last_frame < 7:
                if not select.select([process.stdout], [], [], 0.25)[0]:
                    continue
                chunk = os.read(process.stdout.fileno(), 65536)
                if not chunk:
                    return
                buffer.extend(chunk)
                for frame in self.jpeg_frames(buffer):
                    with self.changed:
                        if self.generation != generation or self.closed:
                            return
                        received_frames = True
                        self.latest = frame
                        self.sequence += 1
                        last_frame = time.monotonic()
                        self.changed.notify_all()
        finally:
            try:
                if process is not None:
                    if process.poll() is None:
                        try:
                            if part is not None:
                                process.communicate(input=b"q\n", timeout=4)
                            else:
                                process.terminate()
                                process.communicate(timeout=1)
                        except subprocess.TimeoutExpired:
                            process.kill()
                            process.communicate()
                    elif process.stdin is not None:
                        process.stdin.close()
                    process.stdout.close()
            finally:
                if recording is not None:
                    with self.changed:
                        self.recordings.complete_part(recording, received_frames)

    def run(self):
        while True:
            with self.changed:
                self.changed.wait_for(lambda: self.closed or self.source is not None)
                if self.closed:
                    return
                source, generation = self.source, self.generation
            try:
                self.receive(source, generation)
            except (OSError, ValueError):
                pass
            with self.changed:
                if self.generation == generation:
                    self.latest = None
                    self.changed.wait_for(lambda: self.closed or self.generation != generation, timeout=0.75)


class Station:
    def __init__(self, address, asset, history, video):
        self.address, self.asset = address, asset
        self.history, self.video = history, video
        self.changed = threading.Condition()
        self.setting = 0
        self.current = None
        self.last_seen = 0.0
        self.error = ""
        self.closed = False

    def connect(self, address):
        with self.changed:
            if address != self.address:
                self.address = address
                self.setting += 1
                self.current = None
                self.last_seen = 0.0
                self.error = ""
                self.video.disconnect()
                self.changed.notify_all()

    def close(self):
        with self.changed:
            self.closed = True
            self.changed.notify_all()

    def snapshot(self):
        with self.changed:
            online = self.current is not None and time.monotonic() - self.last_seen <= STALE_SECONDS
            status = self.current if online else {}
            generation, video_ready, recording_state, recording_file = self.video.snapshot()
            return {
                "address": self.address, "online": online, "error": self.error,
                "distance": status.get("distanceCm"), "threshold": status.get("nearCm"),
                "camera": status.get("camera"), "cameraActive": self.stream_source(self.address, status) is not None,
                "person": status.get("person"), "bottle": status.get("bottle"), "rfid": status.get("rfid"),
                "asset": status.get("asset") or self.asset, "holder": status.get("holder"),
                "videoReady": video_ready and online, "videoAvailable": bool(self.video.ffmpeg),
                "videoGeneration": generation, "historyCount": self.history.count,
                "historyRevision": self.history.revision,
                "recordingState": recording_state, "recordingFile": recording_file,
            }

    def history_page(self, page):
        with self.changed:
            return self.history.page(page)

    def clear_history(self):
        with self.changed:
            self.history.clear()

    @staticmethod
    def stream_source(address, status):
        port = status.get("port")
        if type(port) is int and 0 < port <= 65535 and status.get("camera") in ("starting", "on", "no_inference"):
            return address, port, status.get("bootId"), status.get("session")
        return None

    def poll(self):
        while True:
            with self.changed:
                self.changed.wait_for(lambda: self.address or self.closed)
                if self.closed:
                    return
                address, setting = self.address, self.setting
            try:
                status = get_board_status(address)
                issue = ""
            except (OSError, HTTPException, ValueError) as error:
                status = None
                issue = str(error)
            with self.changed:
                if self.closed:
                    return
                if setting != self.setting:
                    continue
                self.error = issue
                if status is not None:
                    self.current = status
                    self.last_seen = time.monotonic()
                    self.video.observe(address, status, self.stream_source(address, status))
                    try:
                        self.history.add(address, status, self.asset)
                    except sqlite3.Error as error:
                        self.error = f"無法儲存借還紀錄：{error}"
                elif time.monotonic() - self.last_seen > STALE_SECONDS:
                    self.video.choose(None)
                self.changed.wait_for(lambda: self.closed or setting != self.setting, timeout=POLL_SECONDS)


class Handler(BaseHTTPRequestHandler):
    def __init__(self, *args, station, **kwargs):
        self.station = station
        super().__init__(*args, **kwargs)

    def log_message(self, *_):
        # Regular status polling does not need a log entry.
        pass

    def reply(self, body, content_type, status=200):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(body)

    def reply_json(self, payload, status=200):
        self.reply(json.dumps(payload, ensure_ascii=False).encode(), "application/json; charset=utf-8", status)

    def local_host(self):
        port = self.server.server_port
        return self.headers.get("Host") in (f"127.0.0.1:{port}", f"localhost:{port}")

    def do_GET(self):
        try:
            if not self.local_host():
                return self.reply_json({"error": "請用本機位址開啟看板。"}, 403)
            url = urlsplit(self.path)
            query = parse_qs(url.query)
            if url.path == "/api/status":
                return self.reply_json(self.station.snapshot())
            if url.path == "/api/history":
                return self.reply_json(self.station.history_page(max(1, int(query.get("page", [1])[0]))))
            if url.path == "/video.mjpg":
                return self.stream(int(query.get("generation", [-1])[0]))
            if url.path in ("/", "/app.js", "/styles.css"):
                file = ROOT / "web" / ("index.html" if url.path == "/" else url.path[1:])
                return self.reply(file.read_bytes(), mimetypes.guess_type(file.name)[0] + "; charset=utf-8")
            self.reply_json({"error": "找不到頁面"}, 404)
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            pass
        except ValueError:
            self.reply_json({"error": "參數格式不符"}, 400)

    def do_POST(self):
        try:
            if not self.local_host() or self.headers.get("Origin") not in (None, f"http://{self.headers.get('Host')}"):
                return self.reply_json({"error": "請從本機看板設定開發板。"}, 403)
            if self.path != "/api/board":
                return self.reply_json({"error": "找不到頁面"}, 404)
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 1024:
                raise ValueError
            payload = json.loads(self.rfile.read(length))
            address = private_address(payload["address"].strip())
        except (ValueError, AttributeError, TypeError, KeyError):
            return self.reply_json({"error": "請輸入 AMB82 的區網 IPv4 位址，例如 192.168.50.80。"}, 400)
        self.station.connect(address)
        self.reply_json({"address": address})

    def do_DELETE(self):
        if not self.local_host() or self.headers.get("Origin") not in (None, f"http://{self.headers.get('Host')}"):
            return self.reply_json({"error": "請從本機看板清除紀錄。"}, 403)
        if self.path != "/api/history":
            return self.reply_json({"error": "找不到頁面"}, 404)
        try:
            self.station.clear_history()
        except sqlite3.Error:
            return self.reply_json({"error": "暫時無法清除借還紀錄，請再試一次。"}, 500)
        self.reply_json({"cleared": True})

    def stream(self, generation):
        if not self.station.snapshot()["cameraActive"] or not self.station.video.active(generation):
            return self.reply_json({"error": "相機未開啟"}, 409)
        self.connection.settimeout(4)
        self.send_response(200)
        self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=stationframe")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        sequence = -1
        while True:
            result = self.station.video.next_frame(generation, sequence)
            if result is None:
                return
            sequence, frame = result
            if frame is None:
                readable, _, _ = select.select([self.connection], [], [], 0)
                if readable:
                    return
                continue
            header = f"--stationframe\r\nContent-Type: image/jpeg\r\nContent-Length: {len(frame)}\r\n\r\n"
            self.wfile.write(header.encode("ascii") + frame + b"\r\n")
            self.wfile.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--board", type=private_address, help="AMB82 開發板的區網 IPv4 位址")
    parser.add_argument("--port", type=int, default=8765, help="本機網頁連接埠")
    parser.add_argument("--asset", default="水壺", help="舊版韌體的器材名稱")
    parser.add_argument("--database", type=Path, default=ROOT / "data" / "loans.sqlite3")
    parser.add_argument("--open", action="store_true", help="啟動後用預設瀏覽器開啟")
    args = parser.parse_args()

    video = CameraFeed(shutil.which("ffmpeg"), args.database.parent / "recordings")
    station = Station(args.board, args.asset, History(args.database), video)
    with ThreadingHTTPServer(("127.0.0.1", args.port), partial(Handler, station=station)) as server:
        video.start()
        threading.Thread(target=station.poll, daemon=True, name="station").start()
        address = f"http://127.0.0.1:{server.server_port}"
        print(f"器材借還站已啟動：{address}", flush=True)
        if args.open:
            webbrowser.open(address)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            station.close()
            video.stop()


if __name__ == "__main__":
    main()
