"""One adapter per client and per server. Each is a black box that speaks RDP.

An adapter says how to start the program and what the harness can measure with
it. `cannot` maps a metric to the reason why not. The metrics are: connect,
latency, frames, bytes, cpu, quality.
"""
import hashlib, os, re, shutil, subprocess
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

METRICS = ("connect", "latency", "frames", "bytes", "cpu", "quality")
BLOOD = Path(os.environ.get("BLOOD_BIN", Path(__file__).resolve().parent.parent / "out"))
COPIES = Path(__file__).resolve().parent / "build" / f"blood-{os.getpid()}"


@dataclass
class Client:
    name: str
    command: Callable  # (host, port, size, home) -> argv
    version: Callable
    env: dict = field(default_factory=dict)
    cannot: dict = field(default_factory=dict)
    unavailable: str = ""  # why it cannot run at all


@dataclass
class Server:
    name: str
    command: Callable  # (ip, port, home) -> argv
    version: Callable
    screen: Callable | None = None  # (display, size, home) -> argv, env of the X server it needs instead of Xvfb
    cannot: dict = field(default_factory=dict)
    unavailable: str = ""


def rpm(*names):
    out = subprocess.run(["rpm", "-q", *names], capture_output=True, text=True).stdout.split()
    return lambda: " ".join(out)


def blood_binary(name):
    """A private copy, because the original is rebuilt in place. Same bytes for a whole run."""
    src, dst = BLOOD / name, COPIES / name
    if not dst.exists():
        COPIES.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
    return str(dst)


def blood_version(name):
    def read():
        data = Path(blood_binary(name)).read_bytes()
        return f"{name} sha256 {hashlib.sha256(data).hexdigest()[:12]}, built {int((BLOOD / name).stat().st_mtime)}"
    return read


def remove_copies():
    shutil.rmtree(COPIES, ignore_errors=True)


def missing(path):
    return "" if Path(path).exists() else f"{path} does not exist"


def xfreerdp(*extra):
    return lambda host, port, size, home: [
        "xfreerdp", f"/v:{host}:{port}", "/u:bench", "/p:bench", "/cert:ignore", "/sec:tls", f"/size:{size}",
        "-decorations", "/window-position:0x0", "/log-level:WARN", *extra]


def xrdp(ip, port, home):
    """xrdp straight onto the Xorg that `xrdp_screen` starts: no sesman, no login, no root and no system user.
    Everything else is the packaged configuration, with its codecs and frame rates."""
    conf = Path("/etc/xrdp/xrdp.ini").read_text()
    globals_, sessions = conf.split("[Xorg]")
    rates = re.findall(r"(?m)^\w+_frame_interval=\d+$", sessions)
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", home / "key.pem", "-out", home / "cert.pem",
                    "-days", "30", "-subj", "/CN=bench"], check=True, capture_output=True)
    for key, value in {"port": f"tcp://{ip}:{port}", "certificate": home / "cert.pem", "key_file": home / "key.pem", "security_layer": "tls",
                       "autorun": "bench", "runtime_user": "", "runtime_group": "", "LogFile": home / "xrdp.log", "EnableSyslog": "false"}.items():
        globals_, n = re.subn(rf"(?m)^{key}=.*$", f"{key}={value}", globals_, count=1)
        assert n, f"xrdp.ini has no {key}"
    socket = next(home.glob("xrdp_display_*"))
    (home / "xrdp.ini").write_text("\n".join([globals_, "[bench]", "name=bench", "lib=libxup.so", "username=na", "password=na", f"port={socket}", *rates, ""]))
    return ["xrdp", "--nodaemon", "--config", home / "xrdp.ini"]


def xrdp_screen(display, size, home):
    w, h = size.split("x")
    return (["/usr/libexec/Xorg", display, "-config", "xrdp/xorg.conf", "-noreset", "-nolisten", "tcp", "-s", "0", "-logfile", home / "xorg.log"],
            {"XRDP_SOCKET_PATH": home, "XRDP_START_WIDTH": w, "XRDP_START_HEIGHT": h})


CLIENTS = {c.name: c for c in [
    Client("xfreerdp", xfreerdp(), rpm("freerdp", "freerdp-libs", "openh264")),
    Client("blood", lambda host, port, size, home: [blood_binary("blood-rdp"), host, "--port", port, "-u", "bench", "--size", size],
           blood_version("blood-rdp"), env={"SDL_VIDEO_DRIVER": "x11", "BLOOD_RDP_PASSWORD": "bench"}, unavailable=missing(BLOOD / "blood-rdp")),
]}

SERVERS = {s.name: s for s in [
    Server("shadow", lambda ip, port, home: [
        "freerdp-shadow-cli", f"/bind-address:{ip}", f"/port:{port}", "/sec:tls", "-sec-nla", "-auth", "/log-level:WARN"],
        rpm("freerdp-server", "freerdp-libs", "openh264")),
    Server("blood", lambda ip, port, home: [blood_binary("blood-rdp-server"), "--bind", ip, "--port", port],
           blood_version("blood-rdp-server"), unavailable=missing(BLOOD / "blood-rdp-server")),
    Server("xrdp", xrdp, rpm("xrdp", "xorgxrdp", "openh264"), screen=xrdp_screen, unavailable=missing("/usr/lib64/xorg/modules/libxorgxrdp.so")),
    Server("gnome-remote-desktop", lambda *_: [], lambda: "", unavailable="no adapter yet: needs a headless GNOME session"),
]}
