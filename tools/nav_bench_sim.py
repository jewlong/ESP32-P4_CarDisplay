#!/usr/bin/env python3
"""
Bench simulator for ESP32-P4 Wi-Fi MJPEG Navigation Mirroring (Phase 1 & Phase 2).
- Serves Phase 1 HTTP/1.0 multipart MJPEG on --http-port (default 8080, path /stream.mjpeg)
- Serves Phase 2 Binary TCP MJPEG on --bin-port (default 5000, 12B LE header + Baseline JPEG)
- Listens for Phase 2 UDP multi-touch snapshots on --udp-port (default 5001) and logs
  track_id, coordinates, ACTIVE/RELEASE/CANCEL flags, and sequence continuity.

Requires Pillow (`pip install pillow`) to generate crisp 1024x600 / 512x300 map-like test frames.
"""

import argparse
import io
import socket
import struct
import threading
import time

try:
    from PIL import Image, ImageDraw
except ImportError:
    Image = None
    ImageDraw = None

NAV_BIN_MAGIC = 0x47504A4D  # "MJPG" LE
NAV_TOUCH_MAGIC = 0x4354    # "TC" LE
FLAG_CANCEL = 1 << 0
FLAG_ACTIVE = 1 << 1


def make_test_jpeg(seq: int, width: int, height: int, quality: int) -> bytes:
    if Image is None:
        raise RuntimeError("Pillow is required to synthesize test JPEGs: pip install pillow")
    img = Image.new("RGB", (width, height), (242, 245, 248))
    draw = ImageDraw.Draw(img)

    # Simulated road grid & route highlight for street-name readability testing
    for x in range(0, width, 128):
        draw.line([(x, 0), (x, height)], fill=(210, 215, 222), width=3)
    for y in range(0, height, 100):
        draw.line([(0, y), (width, y)], fill=(210, 215, 222), width=3)

    # Blue navigation route ribbon + moving marker
    draw.line([(width // 2, height - 40), (width // 2, height // 2), (width - 120, 140)],
              fill=(26, 115, 232), width=14)
    marker_x = (seq * 16) % (width - 80) + 40
    draw.ellipse([(marker_x - 14, 48 - 14), (marker_x + 14, 48 + 14)],
                 fill=(234, 67, 53), outline=(255, 255, 255), width=3)

    # Top green Google Maps turn banner
    draw.rectangle([(16, 12), (460, 88)], fill=(15, 118, 69))
    draw.text((32, 26), f"TURN RIGHT -> ZHONGXIAO E. RD ({width}x{height} Q={quality})", fill=(255, 255, 255))
    draw.text((32, 54), f"Frame #{seq:06d}  |  250 m  |  ETA 12 min", fill=(220, 255, 230))
    draw.text((width // 2 + 18, height // 2 + 10), "Sec. 4, Ren'ai Rd / Dunhua S. Rd", fill=(32, 33, 36))

    buf = io.BytesIO()
    img.save(buf, format="JPEG", quality=quality, progressive=False, subsampling="4:2:0")
    return buf.getvalue()


def run_udp_touch_logger(port: int) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", port))
    print(f"[UDP] Listening for GT911 multi-touch snapshots on 0.0.0.0:{port}")
    last_seq = -1
    while True:
        data, addr = sock.recvfrom(256)
        if len(data) < 8:
            print(f"[UDP] Short packet ({len(data)}B) from {addr}")
            continue
        magic, flags, count, seq = struct.unpack_from("<HBBI", data, 0)
        if magic != NAV_TOUCH_MAGIC:
            print(f"[UDP] Bad magic 0x{magic:04X} from {addr}")
            continue
        dup = " (DUP)" if seq == last_seq else ""
        last_seq = seq
        pts = []
        for i in range(count):
            off = 8 + i * 6
            if off + 6 <= len(data):
                tid, _rsv, x, y = struct.unpack_from("<BBHH", data, off)
                pts.append(f"id={tid}@({x},{y})")
        tag = "CANCEL" if (flags & FLAG_CANCEL) else ("ACTIVE" if (flags & FLAG_ACTIVE) else "RELEASE")
        print(f"[UDP] seq={seq}{dup} {tag} cnt={count} {' '.join(pts)}")


def handle_http_client(conn: socket.socket, addr, width: int, height: int, fps: float, quality: int) -> None:
    print(f"[HTTP] Client connected: {addr}")
    try:
        req = conn.recv(1024).decode("ascii", errors="ignore")
        first_line = req.splitlines()[0] if req else ""
        print(f"[HTTP] Request: {first_line}")
        boundary = b"frame"
        hdr = (
            b"HTTP/1.0 200 OK\r\n"
            b"Cache-Control: no-cache\r\n"
            b"Content-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n"
        )
        conn.sendall(hdr)
        seq = 0
        period = 1.0 / max(fps, 0.5)
        while True:
            t0 = time.monotonic()
            seq += 1
            jpg = make_test_jpeg(seq, width, height, quality)
            part = (
                b"--" + boundary + b"\r\n"
                b"Content-Type: image/jpeg\r\n"
                + f"Content-Length: {len(jpg)}\r\n\r\n".encode("ascii")
                + jpg
                + b"\r\n"
            )
            conn.sendall(part)
            dt = time.monotonic() - t0
            if dt < period:
                time.sleep(period - dt)
    except (BrokenPipeError, ConnectionResetError, OSError) as exc:
        print(f"[HTTP] Client {addr} disconnected: {exc}")
    finally:
        conn.close()


def handle_bin_client(conn: socket.socket, addr, width: int, height: int, fps: float, quality: int) -> None:
    print(f"[BIN] Client connected: {addr}")
    try:
        seq = 0
        period = 1.0 / max(fps, 0.5)
        while True:
            t0 = time.monotonic()
            seq += 1
            jpg = make_test_jpeg(seq, width, height, quality)
            pkt = struct.pack("<III", NAV_BIN_MAGIC, seq, len(jpg)) + jpg
            conn.sendall(pkt)
            dt = time.monotonic() - t0
            if dt < period:
                time.sleep(period - dt)
    except (BrokenPipeError, ConnectionResetError, OSError) as exc:
        print(f"[BIN] Client {addr} disconnected: {exc}")
    finally:
        conn.close()


def serve_tcp(port: int, handler, width: int, height: int, fps: float, quality: int, label: str) -> None:
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", port))
    srv.listen(4)
    print(f"[{label}] Listening on 0.0.0.0:{port} ({width}x{height} @ {fps} fps, Q={quality})")
    while True:
        conn, addr = srv.accept()
        threading.Thread(
            target=handler, args=(conn, addr, width, height, fps, quality), daemon=True
        ).start()


def main() -> None:
    parser = argparse.ArgumentParser(description="ESP32-P4 Nav Mirroring Bench Simulator")
    parser.add_argument("--http-port", type=int, default=8080)
    parser.add_argument("--bin-port", type=int, default=5000)
    parser.add_argument("--udp-port", type=int, default=5001)
    parser.add_argument("--width", type=int, default=1024)
    parser.add_argument("--height", type=int, default=600)
    parser.add_argument("--fps", type=float, default=8.0)
    parser.add_argument("--quality", type=int, default=85)
    args = parser.parse_args()

    threading.Thread(target=run_udp_touch_logger, args=(args.udp_port,), daemon=True).start()
    threading.Thread(
        target=serve_tcp,
        args=(args.http_port, handle_http_client, args.width, args.height, args.fps, args.quality, "HTTP"),
        daemon=True,
    ).start()
    serve_tcp(args.bin_port, handle_bin_client, args.width, args.height, args.fps, args.quality, "BIN")


if __name__ == "__main__":
    main()
