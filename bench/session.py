"""One session: start a fresh server and client, measure, and remove them again."""
import json, os, shutil, subprocess, time
from pathlib import Path

from lab import SERVER_IP, TOOLS, remove_display, wait_for

PORT = 34000
LOCAL = "local"  # the pseudo pair without any RDP: the floor


def set_size(width, height):
    global W, H, POINTER, BOX
    W, H = width, height
    POINTER, BOX = (W - 150, H - 40), (W - 184 + 120, H - 72 + 8)  # the same places as in scene.c


set_size(1280, 720)


def free_displays(count):
    """X display numbers from :100 up that nobody uses."""
    free = [n for n in range(100, 200) if not Path(f"/tmp/.X11-unix/X{n}").exists() and not Path(f"/tmp/.X{n}-lock").exists()]
    return free[:count]


class Screen:
    """An X server without a monitor. With Xvfb, `fb` is its picture as a file in shared memory."""

    def __init__(self, lab, role, number, home=None, custom=None):
        self.number, self.display, self.fb = number, f":{number}", None
        (lab.tmp / f"display-{number}").touch()  # for the cleanup after a crash
        if custom:
            cmd, env = custom(self.display, f"{W}x{H}", home)
        else:
            d = lab.tmp / f"fb-{role}"
            shutil.rmtree(d, ignore_errors=True)
            d.mkdir()
            self.fb, env = d / "Xvfb_screen0", {}
            cmd = ["Xvfb", self.display, "-screen", 0, f"{W}x{H}x24", "-fbdir", d, "-nolisten", "tcp", "-noreset", "-s", 0]
        self.proc = lab.start(f"x-{role}", cmd, env=env)

    def ready(self):
        wait_for(f"display {self.display}", lambda: Path(f"/tmp/.X11-unix/X{self.number}").exists() and (not self.fb or self.fb.exists()), 10, self.proc)
        time.sleep(0.1)
        # X draws the pointer into the picture, so put it where nobody compares.
        subprocess.run([TOOLS / "watch", "park", "--display", self.display, "--pointer-x", str(POINTER[0]), "--pointer-y", str(POINTER[1])], check=True)

    def remove(self):
        remove_display(self.number)


def watcher(lab, name, cmd, screen, *args, ns=None, root=False):
    return lab.start(name, [TOOLS / "watch", cmd, "--fb", screen.fb, "--width", W, "--height", H, *args], ns=ns, root=root, stdout=subprocess.PIPE)


def json_lines(proc, timeout):
    out, _ = proc.popen.communicate(timeout=timeout)
    if proc.popen.returncode:
        raise RuntimeError(f"{proc.name} failed: {' | '.join(proc.tail())}")
    return [json.loads(line) for line in out.splitlines()]


def log_rows(proc, kind):
    """The rows that show and probe print: kind, then whole numbers. The last line may still be incomplete."""
    return [[int(x) for x in line.split()[1:]] for line in proc.log.read_text().split("\n")[:-1] if line.startswith(kind + " ")]


def run(lab, client, server, workload, *, seed=1, seconds=5, trials=12, warmup=2.0, input="button", timeout_ms=3000,
        probe_args=(), show_args=(), wants=None):
    """Measure one session and return its raw record. client = server = None measures the desktop itself.

    `wants` limits the metrics. An error ends the session, and the record then says so; what was
    measured before it stays in the record.
    """
    local = client is None
    wants = set(wants or ("connect", "latency", "frames", "bytes", "cpu", "quality"))
    if not local:
        wants -= set(client.cannot) | set(server.cannot)
    rec = {"client": LOCAL if local else client.name, "server": LOCAL if local else server.name, "workload": workload,
           "seed": seed, "input": input, "loadavg_start": os.getloadavg()[0], "started": time.time(), "errors": []}
    home = lab.tmp / "home"
    shutil.rmtree(home, ignore_errors=True)  # a new home per session: no certificate and no cache from the last one
    home.mkdir()
    screens, procs, srv, cli = {}, [], None, None
    before_all = lab.machine()

    def start(*a, **kw):
        procs.append(lab.start(*a, **kw))
        return procs[-1]

    try:
        numbers = free_displays(2)
        screens["server"] = Screen(lab, "server", numbers[0], home, None if local else server.screen)
        if not local:
            screens["client"] = Screen(lab, "client", numbers[1])
        procs += [s.proc for s in screens.values()]
        for s in screens.values():
            s.ready()
        eye = screens["server" if local else "client"]  # the screen that the person looks at
        desk = {"DISPLAY": screens["server"].display}

        size = ["--width", W, "--height", H]
        show = start("show", [TOOLS / "show", "--workload", workload, "--seed", seed, *size, *show_args], env=desk)
        wait_for("the scene", lambda: "ready" in show.log.read_text(), 10, show)
        probe = start("probe", [TOOLS / "probe", *size, *probe_args], env=desk)  # second, so that it is on top
        wait_for("the probe", lambda: "ready" in probe.log.read_text(), 10, probe)
        if not local:
            srv = start("server", server.command(SERVER_IP, PORT, home), ns="server", env=desk)
            wait_for("the server", lambda: lab.listening(PORT), 15, srv)
            look = watcher(lab, "watch-connect", "connect", eye, "--port", PORT, "--seed", seed, "--timeout-ms", 20000, ns="client", root=True)
            procs.append(look)
            look.popen.stdout.readline()  # it says that it is ready
            spawned = time.monotonic_ns()
            rec["trials_planned"] = trials if "latency" in wants else 0  # from here on, a missing answer is the pair's fault
            cli = start("client", client.command(SERVER_IP, PORT, f"{W}x{H}", home), ns="client",
                        env={"DISPLAY": eye.display, "XDG_CONFIG_HOME": home / "client-config"} | client.env)
            rec["connect"] = json_lines(look, 25)[-1] | {"spawn": spawned}
            if not rec["connect"]["complete"]:
                raise RuntimeError(f"no complete picture after 20 s ({rec['connect']['tiles_here']} of {rec['connect']['tiles']} tiles); "
                                   f"client: {' | '.join(cli.tail(3))}; server: {' | '.join(srv.tail(3))}")

        rec.setdefault("trials_planned", trials if "latency" in wants else 0)
        time.sleep(warmup / 2)
        lab.signal(show, "USR1")  # from here on the workload runs
        time.sleep(warmup / 2)

        if wants & {"frames", "bytes", "cpu", "quality"}:
            sides = {"client": cli, "server": srv, "x_client": screens.get("client"), "x_server": screens["server"], "scene": show}
            sides = {k: getattr(v, "proc", v) for k, v in sides.items() if v}
            cpu = lambda: {k: lab.cpu_s(v) for k, v in sides.items()}
            look = watcher(lab, "watch-frames", "frames", eye, "--workload", workload, "--seed", seed, "--seconds", seconds,
                           "--from", max([0] + [r[0] for r in log_rows(show, "frame")][-1:]) if local else 0)
            procs.append(look)
            look.popen.stdout.readline()  # it says that it is ready
            m0, c0, t0 = lab.machine(), cpu(), time.monotonic_ns()
            n0 = [lab.bytes(s) for s in ("client", "server")]
            time.sleep(seconds)
            n1 = [lab.bytes(s) for s in ("client", "server")]
            c1, t1 = cpu(), time.monotonic_ns()
            m1 = lab.machine()
            seen = json_lines(look, 60)[-1]
            rec["phase"] = {
                "start": t0, "end": t1, "cpu_s": {k: round(c1[k] - c0[k], 6) for k in c0},
                "client_received": n1[0][0] - n0[0][0], "client_sent": n1[0][1] - n0[0][1],
                "server_received": n1[1][0] - n0[1][0], "server_sent": n1[1][1] - n0[1][1],
                "foreign_cores": lab.foreign_load(m0, m1)[0], "stolen_cores": lab.foreign_load(m0, m1)[1]}
            rec["seen"] = seen

        if "latency" in wants and trials:
            look = watcher(lab, "watch-latency", "latency", eye, "--display", eye.display, "--trials", trials, "--seed", seed,
                           "--pointer-x", POINTER[0], "--pointer-y", POINTER[1], "--box-x", BOX[0], "--box-y", BOX[1], "--input", input, "--timeout-ms", timeout_ms)
            procs.append(look)
            rows = json_lines(look, 60 + trials * (timeout_ms / 1000 + 6))
            rec["trials"] = [r for r in rows if "trial" in r and r["trial"] >= 0]
            rec["warmup_trials"] = [r for r in rows if "trial" in r and r["trial"] < 0]
            rec["errors"] += [f"latency stopped early: {r['gave_up']}, {r['trials_left']} trials not done" for r in rows if "gave_up" in r]
            events = log_rows(probe, "input")
            for t in rec["trials"]:  # when did the input reach the server's desktop, and when was the answer drawn there?
                hit = next((e for e in events if e[0] == t["down"] and t["inject"] <= e[1] <= t["all"]), None)
                t["at_probe"], t["probe_drawn"] = hit[1:] if hit else (None, None)
        rec["drawn"] = log_rows(show, "frame")  # [n, before, after]
        for p in (cli, srv):
            if p and not p.alive():
                rec["errors"].append(f"{p.name} ended during the session: {' | '.join(p.tail(3))}")
    except (RuntimeError, subprocess.TimeoutExpired, OSError) as e:
        rec["errors"].append(str(e))
    finally:
        for p in procs:
            if p.name in ("client", "server"):
                rec[f"{p.name}_log"] = p.tail(15)
        pids = (cli.cgroup / "cgroup.procs").read_text().split() if cli and cli in lab.procs else []
        if procs:
            lab.stop(*[p for p in procs if p in lab.procs])
        for pid in pids:  # xfreerdp leaves this file behind when it is killed
            Path(f"/dev/shm/com.freerdp.xfreerdp.tsmf_{int(pid):016X}").unlink(missing_ok=True)
        for s in screens.values():
            s.remove()
    foreign, stolen = lab.foreign_load(before_all, lab.machine())
    rec |= {"foreign_cores": foreign, "stolen_cores": stolen}
    return rec
