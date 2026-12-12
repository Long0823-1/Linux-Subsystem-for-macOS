#!/usr/bin/env python3
"""Probe a running lsm-guest-agent over its TCP protocol.

Used to verify guest-agent linkage on guests LSM cannot yet drive
end-to-end (legacy macOS): connects, collects GuestStats, window
descriptors and window frames, optionally launches an app bundle and
sends a text input event. Prints one JSON object; exit 0 only when
stats + at least one descriptor + at least one frame were seen.

Usage: lsm-agent-probe.py [host] [port] [--seconds N]
                           [--launch /Applications/Calculator.app]
                           [--text TEXT]
"""
import argparse, json, socket, struct, sys, time

MAGIC = 0x57534D31
HDR = struct.Struct("<IHHHHI")  # magic, version, channel, type, flags, seq... see below
# FrameHeader: u32 magic, u16 version, u16 channel, u16 type, u16 flags,
# u32 seq, u32 payload_size (packed, little-endian)
HDR = struct.Struct("<IHHHHII")
DESC = struct.Struct("<QQIIiiiifBBH")
FRAME = struct.Struct("<QIIIIIIIIQQ")


def send(sock, channel, mtype, payload=b"", seq=1):
    sock.sendall(HDR.pack(MAGIC, 1, channel, mtype, 0, seq, len(payload)) + payload)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host", nargs="?", default="127.0.0.1")
    ap.add_argument("port", nargs="?", type=int, default=4445)
    ap.add_argument("--seconds", type=float, default=15)
    ap.add_argument("--launch", default="")
    ap.add_argument("--text", default="")
    args = ap.parse_args()

    result = {"stats": None, "windows": [], "frames": 0, "frame_bytes": 0,
              "launched": bool(args.launch), "text_sent": False}
    deadline = time.time() + args.seconds
    with socket.create_connection((args.host, args.port), timeout=10) as sock:
        sock.settimeout(2)
        # Rootless visible + nominal density, like lsmd on Window mode.
        send(sock, 2, 0x0127, struct.pack("<I", 1))
        send(sock, 2, 0x0126, struct.pack("<fI", 1.0, 1))
        if args.launch:
            send(sock, 1, 0x0010, args.launch.encode())
        buf = b""
        text_at = time.time() + 5 if args.text else None
        while time.time() < deadline:
            if text_at and time.time() >= text_at and result["windows"]:
                wid = result["windows"][0]["window_id"]
                send(sock, 2, 0x0124, args.text.encode())
                result["text_sent"] = True
                text_at = None
            try:
                chunk = sock.recv(1 << 20)
            except socket.timeout:
                continue
            if not chunk:
                break
            buf += chunk
            while len(buf) >= HDR.size:
                magic, ver, channel, mtype, flags, seq, size = HDR.unpack_from(buf)
                if magic != MAGIC or size > 64 * 1024 * 1024:
                    print(json.dumps({"error": "bad frame header"}))
                    return 1
                if len(buf) < HDR.size + size:
                    break
                payload = buf[HDR.size:HDR.size + size]
                buf = buf[HDR.size + size:]
                if mtype == 0x0017:
                    result["stats"] = payload.decode("utf-8", "replace")
                elif mtype in (0x0100, 0x0102) and size >= DESC.size:
                    (wid, parent, pid, style, x, y, w, h, scale,
                     visible, focused, tlen) = DESC.unpack_from(payload)
                    title = payload[DESC.size:DESC.size + tlen].decode(
                        "utf-8", "replace")
                    entry = {"window_id": wid, "pid": pid, "x": x, "y": y,
                             "width": w, "height": h, "visible": visible,
                             "focused": focused, "title": title}
                    result["windows"] = [e for e in result["windows"]
                                         if e["window_id"] != wid] + [entry]
                elif mtype == 0x0103 and size >= FRAME.size:
                    result["frames"] += 1
                    result["frame_bytes"] += size
            if (result["stats"] and result["windows"]
                    and result["frames"] > 0 and not text_at):
                break
    print(json.dumps(result, ensure_ascii=False))
    ok = bool(result["stats"] and result["windows"] and result["frames"] > 0)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
