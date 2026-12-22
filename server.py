#!/usr/bin/env python3
"""Server dashboard parkir (hanya library bawaan Python, tanpa pip install).

Jalankan:  python server.py
Buka    :  http://localhost:5000
"""
import csv
import hmac
import io
import json
import os
import socket
import sqlite3
import threading
import time
from datetime import datetime, timedelta
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

# ===================== PENGATURAN =====================
SECRET = "muhammad"   # harus SAMA dengan SERVER_KEY di kode ESP32
PORT = 5000
ONLINE_WINDOW_S = 30  # perangkat dianggap online jika terlihat dalam 30 detik terakhir
# ======================================================

BASE = os.path.dirname(os.path.abspath(__file__))
DB = os.path.join(BASE, "parkir.db")
INDEX = os.path.join(BASE, "index.html")

device = {"last_seen": None, "rssi": None}
device_lock = threading.Lock()


def db():
    conn = sqlite3.connect(DB, timeout=10)
    conn.row_factory = sqlite3.Row
    return conn


def init_db():
    with db() as c:
        c.execute(
            """CREATE TABLE IF NOT EXISTS events (
                   id INTEGER PRIMARY KEY AUTOINCREMENT,
                   ts INTEGER NOT NULL,
                   uid TEXT,
                   nama TEXT,
                   status TEXT NOT NULL)"""
        )
        c.execute("CREATE INDEX IF NOT EXISTS idx_events_ts ON events(ts)")


def touch_device(rssi=None):
    with device_lock:
        device["last_seen"] = int(time.time())
        if rssi is not None:
            device["rssi"] = rssi


def day_bounds(d):
    start = datetime(d.year, d.month, d.day)
    return int(start.timestamp()), int((start + timedelta(days=1)).timestamp())


def summary(date_str):
    try:
        d = datetime.strptime(date_str, "%Y-%m-%d").date()
    except (TypeError, ValueError):
        d = datetime.now().date()
    s, e = day_bounds(d)
    with db() as c:
        masuk = c.execute(
            "SELECT COUNT(*) FROM events WHERE status='DITERIMA' AND ts>=? AND ts<?", (s, e)
        ).fetchone()[0]
        ditolak = c.execute(
            "SELECT COUNT(*) FROM events WHERE status='DITOLAK' AND ts>=? AND ts<?", (s, e)
        ).fetchone()[0]
        total = c.execute("SELECT COUNT(*) FROM events WHERE status='DITERIMA'").fetchone()[0]
        people = [
            dict(r)
            for r in c.execute(
                """SELECT nama, COUNT(*) AS jumlah, MIN(ts) AS pertama, MAX(ts) AS terakhir
                   FROM events WHERE status='DITERIMA' AND ts>=? AND ts<?
                   GROUP BY nama ORDER BY pertama""",
                (s, e),
            )
        ]
        # 14 hari terakhir sampai tanggal terpilih
        days = []
        for i in range(13, -1, -1):
            dd = d - timedelta(days=i)
            ds, de = day_bounds(dd)
            row = c.execute(
                """SELECT SUM(status='DITERIMA'), SUM(status='DITOLAK')
                   FROM events WHERE ts>=? AND ts<?""",
                (ds, de),
            ).fetchone()
            days.append({"tanggal": dd.isoformat(), "masuk": row[0] or 0, "ditolak": row[1] or 0})
        recent = [
            dict(r)
            for r in c.execute(
                "SELECT ts, nama, uid, status FROM events ORDER BY id DESC LIMIT 20"
            )
        ]
    with device_lock:
        last_seen, rssi = device["last_seen"], device["rssi"]
    now = int(time.time())
    return {
        "date": d.isoformat(),
        "masuk": masuk,
        "orang": len(people),
        "ditolak": ditolak,
        "total": total,
        "people": people,
        "days": days,
        "recent": recent,
        "device": {
            "online": last_seen is not None and now - last_seen <= ONLINE_WINDOW_S,
            "last_seen": last_seen,
            "rssi": rssi,
        },
        "server_time": now,
    }


def export_csv():
    out = io.StringIO()
    w = csv.writer(out)
    w.writerow(["Waktu", "Nama", "UID", "Status"])
    with db() as c:
        for r in c.execute("SELECT ts, nama, uid, status FROM events ORDER BY id"):
            w.writerow([datetime.fromtimestamp(r["ts"]).strftime("%Y-%m-%d %H:%M:%S"), r["nama"], r["uid"], r["status"]])
    return ("\ufeff" + out.getvalue()).encode("utf-8")


def lan_ip():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except OSError:
        try:
            return socket.gethostbyname(socket.gethostname())
        except OSError:
            return "127.0.0.1"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass  # sunyikan log bawaan

    def _send(self, code, body, ctype="application/json; charset=utf-8", extra=None):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def _json(self, code, obj):
        self._send(code, json.dumps(obj, ensure_ascii=False))

    def do_GET(self):
        u = urlparse(self.path)
        if u.path in ("/", "/index.html"):
            try:
                with open(INDEX, "rb") as f:
                    self._send(200, f.read(), "text/html; charset=utf-8")
            except OSError:
                self._send(500, "index.html tidak ditemukan di folder yang sama dengan server.py", "text/plain; charset=utf-8")
        elif u.path == "/api/summary":
            q = parse_qs(u.query)
            self._json(200, summary(q.get("date", [None])[0]))
        elif u.path == "/api/export.csv":
            self._send(200, export_csv(), "text/csv; charset=utf-8",
                       {"Content-Disposition": 'attachment; filename="parkir_log.csv"'})
        else:
            self._json(404, {"error": "tidak ditemukan"})

    def do_POST(self):
        u = urlparse(self.path)
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(min(length, 4096)).decode("utf-8", "replace")
        p = {k: v[0] for k, v in parse_qs(raw).items()}
        for k, v in parse_qs(u.query).items():
            p.setdefault(k, v[0])

        if not hmac.compare_digest(p.get("kunci", ""), SECRET):
            self._json(403, {"error": "kunci salah"})
            return

        if u.path == "/api/ping":
            try:
                rssi = int(p.get("rssi", ""))
            except ValueError:
                rssi = None
            touch_device(rssi)
            self._json(200, {"ok": True})
        elif u.path == "/api/log":
            status = "DITERIMA" if p.get("status") == "DITERIMA" else "DITOLAK"
            try:
                lalu = max(0, min(int(p.get("lalu", "0")), 7 * 86400))
            except ValueError:
                lalu = 0
            ts = int(time.time()) - lalu
            nama = (p.get("nama") or "-")[:40]
            uid = (p.get("uid") or "-")[:30]
            with db() as c:
                c.execute("INSERT INTO events(ts, uid, nama, status) VALUES (?,?,?,?)", (ts, uid, nama, status))
            touch_device()
            print("[%s] %-9s %s (%s)" % (datetime.fromtimestamp(ts).strftime("%H:%M:%S"), status, nama, uid))
            self._json(200, {"ok": True})
        else:
            self._json(404, {"error": "tidak ditemukan"})


def main():
    init_db()
    server = ThreadingHTTPServer(("0.0.0.0", PORT), Handler)
    ip = lan_ip()
    print("=" * 60)
    print(" Dashboard parkir berjalan")
    print("  Buka di laptop     : http://localhost:%d" % PORT)
    print("  Alamat untuk ESP32 : http://%s:%d" % (ip, PORT))
    print("  (isi alamat itu ke SERVER_URL di kode ESP32)")
    print("  Tekan Ctrl+C untuk berhenti")
    print("=" * 60)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nServer dihentikan.")
        server.server_close()


if __name__ == "__main__":
    main()
