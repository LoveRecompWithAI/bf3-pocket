#!/usr/bin/env python3
# Python 3.12+, tools/ios_usb_debug.py, Linux x86_64 -> iPhone USB (usbmuxd:28333) + LAN Live Telemetry & Command Bridge

import argparse
import os
import plistlib
import select
import shutil
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

USBMUXD_PATHS = ("/var/run/usbmuxd", "/run/usbmuxd", "/run/host/var/run/usbmuxd", "/run/host/run/usbmuxd")
DEFAULT_PORT = 28333
BUNDLE_ID = "io.bf3recomp.ios"
REPO_ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = REPO_ROOT / "RENDU IOS"
LAST_IP_CACHE = OUT_DIR / ".last_iphone_ip"
IPA_PATH = REPO_ROOT / "ios" / "BF3App.ipa"
XTOOL_BIN = shutil.which("xtool") or str(Path.home() / ".local" / "bin" / "xtool")


def find_usbmuxd_socket() -> str | None:
    for p in USBMUXD_PATHS:
        if os.path.exists(p):
            return p
    return None


def usbmux_request(sock: socket.socket, payload: dict, tag: int = 1) -> dict:
    body = plistlib.dumps(payload, fmt=plistlib.FMT_XML)
    header = struct.pack("<IIII", 16 + len(body), 1, 8, tag)
    sock.sendall(header + body)
    resp_hdr = b""
    while len(resp_hdr) < 16:
        chunk = sock.recv(16 - len(resp_hdr))
        if not chunk:
            raise ConnectionError("usbmuxd closed connection during header read")
        resp_hdr += chunk
    length, _version, _msg_type, _rtag = struct.unpack("<IIII", resp_hdr)
    body_len = length - 16
    resp_body = b""
    while len(resp_body) < body_len:
        chunk = sock.recv(body_len - len(resp_body))
        if not chunk:
            raise ConnectionError("usbmuxd closed connection during plist read")
        resp_body += chunk
    return plistlib.loads(resp_body)


def list_usb_devices() -> list[dict]:
    mux_path = find_usbmuxd_socket()
    if not mux_path:
        return []
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(1.5)
            s.connect(mux_path)
            resp = usbmux_request(
                s,
                {
                    "MessageType": "ListDevices",
                    "ClientVersionString": "bf3-usb-debug",
                    "ProgName": "bf3-usb-debug",
                    "kLibUSBMuxVersion": 3,
                },
                tag=1,
            )
    except (BlockingIOError, OSError):
        return []
    out = []
    for entry in resp.get("DeviceList", []):
        props = entry.get("Properties", {})
        conn_type = props.get("ConnectionType", "USB")
        out.append(
            {
                "device_id": entry.get("DeviceID"),
                "udid": props.get("SerialNumber", ""),
                "connection": conn_type,
                "product_id": props.get("ProductID", 0),
            }
        )
    out.sort(key=lambda d: (0 if d["connection"] == "USB" else 1, d["device_id"] or 0))
    return out


def _local_subnet_prefix() -> str | None:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.0.2.1", 80))  # TEST-NET-1: no packet is sent, only picks the local interface
            ip = s.getsockname()[0]
            parts = ip.split(".")
            if len(parts) == 4 and parts[0] in ("192", "10", "172"):
                return ".".join(parts[:3])
    except OSError:
        pass
    return "192.168.1"


def discover_lan_iphone(port: int = DEFAULT_PORT) -> str | None:
    candidates: list[str] = []
    if LAST_IP_CACHE.exists():
        try:
            cached = LAST_IP_CACHE.read_text(encoding="utf-8").strip()
            if cached:
                candidates.append(cached)
        except OSError:
            pass
    env_ip = os.environ.get("BF3_DEVICE_IP", "").strip()
    if env_ip and env_ip not in candidates:
        candidates.append(env_ip)

    for ip in candidates:
        try:
            with socket.create_connection((ip, port), timeout=0.25):
                return ip
        except OSError:
            pass

    # Fast UDP broadcast probe (< 40 ms)
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as usock:
            usock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            usock.settimeout(0.05)
            usock.sendto(b"BF3_DISCOVER", ("255.255.255.255", port))
            prefix = _local_subnet_prefix()
            if prefix:
                usock.sendto(b"BF3_DISCOVER", (f"{prefix}.255", port))
            data, addr = usock.recvfrom(256)
            if data.startswith(b"@@SYS@@"):
                ip = addr[0]
                try:
                    OUT_DIR.mkdir(parents=True, exist_ok=True)
                    LAST_IP_CACHE.write_text(ip, encoding="utf-8")
                except OSError:
                    pass
                return ip
    except OSError:
        pass

    # Fast non-blocking TCP scan of the /24 subnet in 64-host batches (~120 ms total)
    prefix = _local_subnet_prefix()
    if not prefix:
        return None
    hosts = [f"{prefix}.{i}" for i in range(1, 255) if f"{prefix}.{i}" not in candidates]
    batch_size = 64
    for i in range(0, len(hosts), batch_size):
        batch = hosts[i : i + batch_size]
        socks: dict[socket.socket, str] = {}
        for ip in batch:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.setblocking(False)
            try:
                err = s.connect_ex((ip, port))
                if err == 0:
                    for other in socks:
                        other.close()
                    s.close()
                    try:
                        OUT_DIR.mkdir(parents=True, exist_ok=True)
                        LAST_IP_CACHE.write_text(ip, encoding="utf-8")
                    except OSError:
                        pass
                    return ip
                socks[s] = ip
            except OSError:
                s.close()
        if socks:
            _, wlist, _ = select.select([], list(socks.keys()), [], 0.12)
            found_ip: str | None = None
            for ws in wlist:
                if ws.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) == 0:
                    found_ip = socks[ws]
                    break
            for s in socks:
                s.close()
            if found_ip:
                try:
                    OUT_DIR.mkdir(parents=True, exist_ok=True)
                    LAST_IP_CACHE.write_text(found_ip, encoding="utf-8")
                except OSError:
                    pass
                return found_ip
    return None


def connect_iphone_stream(port: int = DEFAULT_PORT, udid: str | None = None, host: str | None = None) -> tuple[socket.socket, str]:
    if host:
        s = socket.create_connection((host, port), timeout=2.5)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            OUT_DIR.mkdir(parents=True, exist_ok=True)
            LAST_IP_CACHE.write_text(host, encoding="utf-8")
        except OSError:
            pass
        return s, f"tcp://{host}:{port}"

    devices = list_usb_devices()
    if udid:
        devices = [d for d in devices if d["udid"] == udid]

    if devices:
        target = devices[0]
        mux_path = find_usbmuxd_socket()
        if mux_path:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(2.0)
            try:
                s.connect(mux_path)
                port_be = socket.htons(port)
                resp = usbmux_request(
                    s,
                    {
                        "MessageType": "Connect",
                        "ClientVersionString": "bf3-usb-debug",
                        "ProgName": "bf3-usb-debug",
                        "DeviceID": int(target["device_id"]),
                        "PortNumber": int(port_be),
                    },
                    tag=2,
                )
                res = resp.get("Number", -1)
                if res != 0:
                    s.close()
                    raise ConnectionRefusedError(f"usbmuxd Connect port {port} returned {res} (BF3App not running yet)")
                s.settimeout(None)
                return s, f"usb://{target['udid']}:{port} ({target['connection']})"
            except ConnectionRefusedError:
                s.close()
                raise
            except (BlockingIOError, OSError):
                s.close()

    # Fallback automatic LAN discovery when usbmuxd is busy or unavailable
    lan_ip = discover_lan_iphone(port=port)
    if lan_ip:
        s = socket.create_connection((lan_ip, port), timeout=2.5)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return s, f"tcp://{lan_ip}:{port} (auto-LAN)"

    raise FileNotFoundError("no_usb_or_lan_device")


def rotate_file(path: Path) -> None:
    if path.exists() and path.stat().st_size > 0:
        prev = path.with_suffix(".prev" + path.suffix)
        try:
            shutil.copy2(path, prev)
        except OSError:
            pass


def run_cmd_once(command: str, port: int, udid: str | None, host: str | None, wait_sec: float) -> int:
    try:
        sock, endpoint = connect_iphone_stream(port=port, udid=udid, host=host)
    except Exception as exc:
        print(f"[usb-err] impossible de joindre BF3App ({exc})", file=sys.stderr)
        return 2

    with sock:
        print(f"[usb] connecté à {endpoint}", file=sys.stderr)
        sock.sendall((command.strip() + "\n").encode("utf-8"))
        deadline = time.monotonic() + wait_sec
        buf = b""
        got_sys = False
        while time.monotonic() < deadline:
            rem = max(0.05, deadline - time.monotonic())
            rlist, _, _ = select.select([sock], [], [], min(0.25, rem))
            if not rlist:
                if got_sys:
                    break
                continue
            chunk = sock.recv(8192)
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode("utf-8", errors="replace")
                if line.startswith("@@SYS@@ "):
                    msg = line[len("@@SYS@@ "):]
                    print(msg)
                    if not msg.startswith("CONNECTED "):
                        got_sys = True
                        if command.strip().upper() not in ("DUMP", "FLUSH"):
                            return 0
                elif command.strip().upper() in ("DUMP", "FLUSH"):
                    if line.startswith("@@DIAG@@ "):
                        print(line[len("@@DIAG@@ "):])
                    elif line.startswith("@@TRACE@@ "):
                        print(line[len("@@TRACE@@ "):])
    return 0


def watch_live(port: int, udid: str | None, host: str | None, quiet_frames: bool, duration: float) -> int:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    diag_path = OUT_DIR / "bf3_diagnostic.log"
    trace_path = OUT_DIR / "bf3_vulkan_metal_trace.log"
    sys_path = OUT_DIR / "bf3_usb_sys.log"
    cmd_inbox = OUT_DIR / ".usb_cmd"

    start_wall = time.monotonic()
    interactive_stdin = sys.stdin.isatty()
    announced_wait = False

    while True:
        if duration > 0 and (time.monotonic() - start_wall) >= duration:
            return 0
        try:
            sock, endpoint = connect_iphone_stream(port=port, udid=udid, host=host)
            announced_wait = False
        except FileNotFoundError:
            if not announced_wait:
                print("[usb] En attente d'un iPhone branché en USB (déverrouillez l'iPhone et acceptez 'Se fier')...", flush=True)
                announced_wait = True
            time.sleep(0.8)
            continue
        except ConnectionRefusedError:
            if not announced_wait:
                devs = list_usb_devices()
                u = devs[0]["udid"] if devs else "?"
                print(f"[usb] iPhone détecté ({u}) — en attente du lancement de BF3App sur le port {port}...", flush=True)
                announced_wait = True
            time.sleep(0.5)
            continue
        except OSError as exc:
            if not announced_wait:
                print(f"[usb] En attente de connexion ({exc})...", flush=True)
                announced_wait = True
            time.sleep(0.8)
            continue

        rotate_file(diag_path)
        rotate_file(trace_path)
        print(f"[usb] FLUX TEMPS RÉEL ACTIF -> {endpoint}", flush=True)
        print(f"[usb] Miroir disque -> {diag_path} & {trace_path}", flush=True)
        if interactive_stdin:
            print("[usb] Commandes live disponibles au clavier : status | dump | flash | capture | preset 0/1/2 | fps 30 | rec on/off", flush=True)

        with sock, open(diag_path, "w", encoding="utf-8", buffering=1) as f_diag, open(
            trace_path, "w", encoding="utf-8", buffering=1
        ) as f_trace, open(sys_path, "a", encoding="utf-8", buffering=1) as f_sys:
            buf = b""
            while True:
                if duration > 0 and (time.monotonic() - start_wall) >= duration:
                    return 0
                if cmd_inbox.exists():
                    try:
                        pending_cmds = cmd_inbox.read_text(encoding="utf-8").strip()
                        cmd_inbox.unlink(missing_ok=True)
                        if pending_cmds:
                            for c in pending_cmds.splitlines():
                                if c.strip():
                                    sock.sendall((c.strip() + "\n").encode("utf-8"))
                    except OSError:
                        pass
                watch_fds = [sock, sys.stdin] if interactive_stdin else [sock]
                rlist, _, _ = select.select(watch_fds, [], [], 0.25)
                if not rlist:
                    continue
                if interactive_stdin and sys.stdin in rlist:
                    cmd_line = sys.stdin.readline()
                    if cmd_line:
                        sock.sendall(cmd_line.encode("utf-8"))
                if sock in rlist:
                    try:
                        chunk = sock.recv(16384)
                    except OSError:
                        chunk = b""
                    if not chunk:
                        print("[usb] Flux coupé (application fermée ou redémarrée) — reconnexion automatique...", flush=True)
                        break
                    buf += chunk
                    while b"\n" in buf:
                        raw, buf = buf.split(b"\n", 1)
                        line = raw.decode("utf-8", errors="replace")
                        if line.startswith("@@DIAG@@ "):
                            body = line[len("@@DIAG@@ "):]
                            f_diag.write(body + "\n")
                            print(f"[DIAG] {body}", flush=True)
                        elif line.startswith("@@TRACE@@ "):
                            body = line[len("@@TRACE@@ "):]
                            f_trace.write(body + "\n")
                            if not quiet_frames or ("[F] " not in body):
                                print(f"[TRACE] {body}", flush=True)
                        elif line.startswith("@@SYS@@ "):
                            smsg = line[len("@@SYS@@ "):]
                            f_sys.write(f"[{time.strftime('%H:%M:%S')}] {smsg}\n")
                            print(f"[SYS] {smsg}", flush=True)
                        else:
                            print(line, flush=True)


def deploy_and_launch(udid: str | None) -> int:
    if not Path(XTOOL_BIN).exists():
        print(f"[usb-err] xtool introuvable ({XTOOL_BIN})", file=sys.stderr)
        return 1
    if not IPA_PATH.exists():
        print(f"[usb-err] IPA introuvable ({IPA_PATH})", file=sys.stderr)
        return 1
    udid_args = ["--udid", udid] if udid else []
    install_cmd = [XTOOL_BIN, "install", "--usb", *udid_args, str(IPA_PATH)]
    launch_cmd = [XTOOL_BIN, "launch", "--usb", *udid_args, BUNDLE_ID]
    print("[usb] Installation USB de BF3App.ipa...", flush=True)
    r = subprocess.run(install_cmd)
    if r.returncode != 0:
        return r.returncode
    print("[usb] Lancement USB de io.bf3recomp.ios...", flush=True)
    subprocess.run(launch_cmd)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="BF3 iOS USB (usbmuxd) & LAN Real-Time Debug Bridge")
    sub = ap.add_subparsers(dest="mode")

    p_devs = sub.add_parser("devices", help="Lister les iPhones détectés en USB")
    p_devs.add_argument("--port", type=int, default=DEFAULT_PORT)

    p_watch = sub.add_parser("watch", help="Écouter en temps réel les logs et traces via USB/LAN")
    p_watch.add_argument("--port", type=int, default=DEFAULT_PORT)
    p_watch.add_argument("--udid", type=str, default=None)
    p_watch.add_argument("--host", type=str, default=None, help="IP Wi-Fi optionnelle si non branché en USB")
    p_watch.add_argument("--quiet-frames", action="store_true", help="Masquer les lignes [F] périodiques dans le terminal")
    p_watch.add_argument("--duration", type=float, default=0.0, help="Durée max d'écoute en secondes (0 = infini)")

    p_cmd = sub.add_parser("cmd", help="Envoyer une commande temps réel (STATUS, DUMP, FLASH, CAPTURE, PRESET, FPS)")
    p_cmd.add_argument("command", nargs="+")
    p_cmd.add_argument("--port", type=int, default=DEFAULT_PORT)
    p_cmd.add_argument("--udid", type=str, default=None)
    p_cmd.add_argument("--host", type=str, default=None)
    p_cmd.add_argument("--wait", type=float, default=1.5)

    p_deploy = sub.add_parser("deploy", help="Installer BF3App.ipa + lancer via USB + écouter en temps réel")
    p_deploy.add_argument("--port", type=int, default=DEFAULT_PORT)
    p_deploy.add_argument("--udid", type=str, default=None)
    p_deploy.add_argument("--no-watch", action="store_true")

    args = ap.parse_args()
    mode = args.mode or "watch"

    if mode == "devices":
        devs = list_usb_devices()
        if devs:
            for d in devs:
                print(f"UDID={d['udid']}  DeviceID={d['device_id']}  Type={d['connection']}  ProductID=0x{d['product_id']:04x}")
            return 0
        lan_ip = discover_lan_iphone(port=getattr(args, "port", DEFAULT_PORT))
        if lan_ip:
            print(f"LAN_IP={lan_ip}  Port={getattr(args, 'port', DEFAULT_PORT)}  Type=LAN (BF3App active)")
            return 0
        print("Aucun iPhone détecté via usbmuxd ni sur le réseau local (port 28333).")
        return 1

    if mode == "cmd":
        return run_cmd_once(" ".join(args.command), args.port, args.udid, args.host, args.wait)

    if mode == "deploy":
        rc = deploy_and_launch(args.udid)
        if rc != 0 or args.no_watch:
            return rc
        return watch_live(args.port, args.udid, None, False, 0.0)

    port = getattr(args, "port", DEFAULT_PORT)
    udid = getattr(args, "udid", None)
    host = getattr(args, "host", None)
    quiet = getattr(args, "quiet_frames", False)
    duration = getattr(args, "duration", 0.0)
    return watch_live(port, udid, host, quiet, duration)


if __name__ == "__main__":
    sys.exit(main())
