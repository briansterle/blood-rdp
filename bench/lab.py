"""The lab: network namespaces, emulated links, cgroups and processes.

    client namespace --veth-- router namespace --veth-- server namespace

The delay, rate and loss sit in the router, on each of its two outgoing sides.
They must not sit in the client or server namespace: there the local TCP stack
notices a dropped packet at once and would never have to recover from a loss.
"""
import fcntl, json, math, os, re, shutil, signal, subprocess, time
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE / "build"
CGROUPS = Path("/sys/fs/cgroup")
PREFIX = "bloodbench"
CLIENT_IP, SERVER_IP = "10.199.1.2", "10.199.2.2"


@dataclass(frozen=True)
class Profile:
    """One emulated link. Delay, jitter and loss apply once in each direction."""
    name: str
    about: str
    delay_ms: float = 0
    jitter_ms: float = 0
    loss_pct: float = 0
    mbit: float = 0  # 0 = not limited

    def netem(self, seed):
        if not (self.delay_ms or self.mbit or self.loss_pct):
            return None
        # A queue of 50 ms beside the packets that are on their way, like a decent router.
        packets = math.ceil(self.mbit * 1e6 * (self.delay_ms + 50) / 1000 / 12000) if self.mbit else 10000
        args = ["netem", "limit", str(max(packets, 100)), "delay", f"{self.delay_ms}ms"]
        if self.jitter_ms:
            args += [f"{self.jitter_ms}ms", "distribution", "normal"]
        if self.loss_pct:
            args += ["loss", "random", f"{self.loss_pct}%"]
        if self.mbit:
            args += ["rate", f"{self.mbit}mbit"]  # with a rate, netem also keeps packets in order despite jitter
        return args + ["seed", str(seed)]


PROFILES = {p.name: p for p in [
    Profile("lan", "no limits, a direct virtual cable"),
    Profile("broadband", "20 ms RTT, 50 Mbit/s", delay_ms=10, mbit=50),
    Profile("far", "80 ms RTT, 50 Mbit/s", delay_ms=40, mbit=50),
    Profile("badwifi", "40 ms RTT, 5 ms jitter and 1% loss each way, 20 Mbit/s", delay_ms=20, jitter_ms=5, loss_pct=1, mbit=20),
]}

# what FreeRDP prints on every start
NOISE = re.compile("warn_credential_args|log_build_warn|tls_verify_certificate|load_map_from_xkbfile")


def sudo(*cmd, check=True, **kw):
    return subprocess.run(["sudo", "-n", *map(str, cmd)], check=check, capture_output=True, text=True, **kw)


@dataclass
class Proc:
    name: str
    popen: subprocess.Popen
    log: Path
    cmd: list
    cgroup: Path | None = None

    def alive(self):
        return self.popen.poll() is None

    def tail(self, n=5):
        lines = self.log.read_text(errors="replace").strip().splitlines()
        return [x for x in lines if not NOISE.search(x)][-n:]


@dataclass
class Lab:
    """Owns everything a run creates, and removes it again."""
    id: str = field(default_factory=lambda: f"{PREFIX}-{os.getpid()}")
    procs: list = field(default_factory=list)
    commands: dict = field(default_factory=dict)  # name -> the exact command line, for the record

    def __enter__(self):
        self.lock = open(f"/tmp/{PREFIX}.lock", "w")
        try:
            fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise SystemExit("Another benchmark is running. Two at once would disturb each other.")
        signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
        subprocess.run(["make", "-s", "-C", str(HERE / "c")], check=True)
        self.tmp = Path("/dev/shm") / self.id  # memory, so that no disk write disturbs a framebuffer
        self.tmp.mkdir()
        self.cgroup = CGROUPS / self.id
        self.ns = {side: f"{self.id}-{side}" for side in ("client", "router", "server")}
        try:
            self._create()
        except BaseException:
            self.__exit__()
            raise
        return self

    def _create(self):
        c, r, s = self.ns.values()
        script = [f"modprobe -a sch_netem veth; mkdir {self.cgroup}"]
        for n in (c, r, s):
            script.append(f"ip netns add {n}; ip netns exec {n} sysctl -qw net.ipv6.conf.all.disable_ipv6=1 "
                          "net.ipv6.conf.default.disable_ipv6=1 net.ipv4.tcp_no_metrics_save=1; ip -n " + n + " link set lo up")
        script += [
            f"ip link add cli netns {c} type veth peer name rcli netns {r}",
            f"ip link add srv netns {s} type veth peer name rsrv netns {r}",
            f"ip -n {c} addr add {CLIENT_IP}/24 dev cli; ip -n {r} addr add 10.199.1.1/24 dev rcli",
            f"ip -n {s} addr add {SERVER_IP}/24 dev srv; ip -n {r} addr add 10.199.2.1/24 dev rsrv",
            f"ip netns exec {r} sysctl -qw net.ipv4.ip_forward=1",
        ]
        for n, dev in ((c, "cli"), (r, "rcli"), (r, "rsrv"), (s, "srv")):
            # Real links carry packets of at most 1500 bytes. Without this, one "loss" would drop up to 64 KB.
            script.append(f"ip netns exec {n} ethtool -K {dev} tso off gso off gro off lro off tx off rx off 2>/dev/null; ip -n {n} link set {dev} up")
        script += [f"ip -n {c} route add default via 10.199.1.1", f"ip -n {s} route add default via 10.199.2.1"]
        r_ = sudo("bash", "-ec", "\n".join(script), check=False)
        if r_.returncode:
            raise SystemExit(f"Could not build the test network: {r_.stderr}")
        # One idle process per side, so that its network counters can be read from /proc without sudo.
        self.holder = {side: self.start(f"hold-{side}", ["sleep", "infinity"], ns=side) for side in ("client", "server")}
        time.sleep(0.2)
        self.holder_pid = {side: int((p.cgroup / "cgroup.procs").read_text().split()[0]) for side, p in self.holder.items()}

    def __exit__(self, *_):
        for s in (signal.SIGINT, signal.SIGTERM):  # uv passes Ctrl-C on a second time: that must not stop the cleanup
            signal.signal(s, signal.SIG_IGN)
        sudo("bash", "-c", f"""
            test -e {self.cgroup}/cgroup.kill && echo 1 > {self.cgroup}/cgroup.kill
            sleep 0.3
            for n in {' '.join(self.ns.values())}; do ip netns del $n; done
            find {self.cgroup} -depth -type d -exec rmdir {{}} +""", check=False)
        for p in self.procs:
            try:
                p.popen.wait(3)
            except subprocess.TimeoutExpired:
                pass
        for f in self.tmp.glob("display-*"):
            remove_display(f.name.split("-")[1])
        shutil.rmtree(self.tmp, ignore_errors=True)
        self.lock.close()

    def shape(self, profile, seed=1):
        """Give both directions of the link this profile."""
        for i, dev in enumerate(("rcli", "rsrv")):
            sudo("ip", "netns", "exec", self.ns["router"], "tc", "qdisc", "del", "dev", dev, "root", check=False)
            if args := profile.netem(seed + i):
                sudo("ip", "netns", "exec", self.ns["router"], "tc", "qdisc", "add", "dev", dev, "root", *args)

    def start(self, name, cmd, ns=None, env=None, root=False, stdout=None):
        """Start a process in its own cgroup, and in a namespace if asked. Returns at once."""
        cg = self.cgroup / name
        log = self.tmp / f"{name}.log"
        inner = ["env", "-i", *[f"{k}={v}" for k, v in self.env(env).items()], *map(str, cmd)]
        if not root:
            inner = ["setpriv", f"--reuid={os.getuid()}", f"--regid={os.getgid()}", "--init-groups", *inner]
        if ns:
            inner = ["ip", "netns", "exec", self.ns[ns], *inner]
        join = f'mkdir -p {cg} && echo $$ > {cg}/cgroup.procs && exec "$@"'
        with open(log, "w") as out:
            p = subprocess.Popen(["sudo", "-n", "sh", "-c", join, "sh", *inner], stdin=subprocess.DEVNULL,
                                 stdout=stdout or out, stderr=out, text=True, start_new_session=True)
        self.commands[name] = " ".join(map(str, cmd))
        proc = Proc(name, p, log, list(map(str, cmd)), cg)
        self.procs.append(proc)
        return proc

    def env(self, extra):
        home = self.tmp / "home"
        home.mkdir(exist_ok=True)
        return {"HOME": home, "USER": "bench", "PATH": "/usr/bin:/usr/sbin", "LANG": "C.UTF-8", "XDG_RUNTIME_DIR": home} | (extra or {})

    def stop(self, *procs):
        """Kill these processes with all their children, and nothing else."""
        procs = [p for p in procs if p]
        kill = "; ".join(f"echo 1 > {p.cgroup}/cgroup.kill" for p in procs)
        sudo("sh", "-c", kill, check=False)
        for p in procs:
            p.popen.wait(5)
            self.procs.remove(p)
        for _ in range(20):
            if sudo("rmdir", *[p.cgroup for p in procs], check=False).returncode == 0:
                break
            time.sleep(0.05)

    def signal(self, proc, sig):
        sudo("sh", "-c", f"kill -{sig} $(cat {proc.cgroup}/cgroup.procs)")

    def cpu_s(self, proc):
        """CPU seconds of a process and all its children, also the ones that have ended."""
        return int(re.search(r"usage_usec (\d+)", (proc.cgroup / "cpu.stat").read_text())[1]) / 1e6

    def bytes(self, side):
        """(received, sent) on one side's network card, with Ethernet, IP and TCP headers and resent packets."""
        dev = {"client": "cli", "server": "srv"}[side]
        for line in Path(f"/proc/{self.holder_pid[side]}/net/dev").read_text().splitlines():
            if line.strip().startswith(dev + ":"):
                f = line.split(":")[1].split()
                return int(f[0]), int(f[8])
        raise RuntimeError("the network card is gone")

    def listening(self, port):
        want = f":{port:04X}"
        for kind in ("tcp", "tcp6"):
            for line in Path(f"/proc/{self.holder_pid['server']}/net/{kind}").read_text().splitlines()[1:]:
                f = line.split()
                if f[1].endswith(want) and f[3] == "0A":
                    return True
        return False

    def machine(self):
        """A sample for `foreign_load`: clock, busy and stolen CPU seconds of the machine, and this run's own."""
        f = [int(x) for x in Path("/proc/stat").read_text().split("\n")[0].split()[1:]]
        tick = os.sysconf("SC_CLK_TCK")
        own = int(re.search(r"usage_usec (\d+)", (self.cgroup / "cpu.stat").read_text())[1]) / 1e6 + sum(os.times()[:2])  # not its ended children: the cgroup has them already
        return time.monotonic(), (sum(f[:8]) - f[3] - f[4] - f[7]) / tick, f[7] / tick, own

    def wait_until_quiet(self, cores, timeout):
        """Wait until other programs use fewer CPU cores than this. Returns the seconds waited."""
        start = time.monotonic()
        while True:
            a = self.machine()
            time.sleep(0.5)
            if self.foreign_load(a, self.machine())[0] < cores or time.monotonic() - start > timeout:
                return round(time.monotonic() - start - 0.5, 1)

    @staticmethod
    def foreign_load(a, b):
        """CPU cores that other programs kept busy between two samples, and cores that the VM's host took away."""
        t = b[0] - a[0]
        return round(max(0, (b[1] - a[1]) - (b[3] - a[3])) / t, 2), round((b[2] - a[2]) / t, 3)


def wait_for(what, test, timeout, *procs):
    """Wait until test() is true. Fail with the log of a process that ended too early."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if test():
            return
        for p in procs:
            if not p.alive():
                raise RuntimeError(f"{p.name} ended early: {' | '.join(p.tail())}")
        time.sleep(0.02)
    raise RuntimeError(f"waited {timeout} s in vain for {what}" + "".join(f"; {p.name}: {' | '.join(p.tail(3))}" for p in procs))


def udp_rate(lab, mbit):
    """Mbit/s that arrive at the client when the server sends `mbit` of UDP: the limit itself, whatever TCP makes of the losses."""
    server = lab.start("iperf", ["iperf3", "-s", "-p", 34999], ns="server")
    wait_for("iperf3", lambda: lab.listening(34999), 5, server)
    r = sudo("ip", "netns", "exec", lab.ns["client"], "iperf3", "-J", "-u", "-R", "-l", 1400, "-b", f"{mbit}M", "-t", 4, "-c", SERVER_IP, "-p", 34999, check=False)
    lab.stop(server)
    end = json.loads(r.stdout)["end"]["sum_received"]
    return end["bytes"] * 8 / end["seconds"] / 1e6 * 1442 / 1400  # as the link counts it, with headers


def measure_link(lab, quick=False, loss=True):
    """What the emulated link really does now: RTT from ping, and the rate from iperf3 in each direction."""
    count, gap = (100, 0.01) if quick else (3000, 0.002) if loss else (500, 0.002)  # a small loss needs many packets
    ping = sudo("ip", "netns", "exec", lab.ns["client"], "ping", "-q", "-c", count, "-i", gap, "-W", 1, SERVER_IP, check=False).stdout
    lost = float(re.search(r"([\d.]+)% packet loss", ping)[1])
    rtt = [float(x) for x in re.search(r"= ([\d./]+) ms", ping)[1].split("/")]
    out = {"ping_count": count, "rtt_min_ms": rtt[0], "rtt_avg_ms": rtt[1], "rtt_max_ms": rtt[2], "rtt_mdev_ms": rtt[3], "round_trip_loss_pct": lost}
    seconds = 1 if quick else 5
    server = lab.start("iperf", ["iperf3", "-s", "-p", 34999], ns="server")
    wait_for("iperf3", lambda: lab.listening(34999), 5, server)
    for direction, flag in (("up", []), ("down", ["-R"])):
        r = sudo("ip", "netns", "exec", lab.ns["client"], "iperf3", "-J", "-c", SERVER_IP, "-p", 34999, "-t", seconds, *flag, check=False)
        end = json.loads(r.stdout).get("end", {})
        out[f"{direction}_mbit"] = round(end["sum_received"]["bits_per_second"] / 1e6, 1) if "sum_received" in end else None
    lab.stop(server)
    return out


def remove_display(number):
    """Remove the lock and socket of an X server that is gone."""
    lock = Path(f"/tmp/.X{number}-lock")
    if lock.exists() and not Path(f"/proc/{lock.read_text().strip()}").exists():
        lock.unlink()
        Path(f"/tmp/.X11-unix/X{number}").unlink(missing_ok=True)


def clean():
    """Remove what a crashed run left behind. Running benchmarks are not touched."""
    gone = lambda p: not Path(f"/proc/{p.name.split('-')[1]}").exists()
    for copies in filter(gone, TOOLS.glob("blood-*")):
        shutil.rmtree(copies)
    for name in sorted({p.name for d in (CGROUPS, Path("/dev/shm")) for p in d.glob(f"{PREFIX}-*") if gone(p)}):
        lab = Lab(id=name)
        lab.tmp, lab.cgroup = Path("/dev/shm") / name, CGROUPS / name
        lab.ns = {side: f"{lab.id}-{side}" for side in ("client", "router", "server")}
        lab.lock = open("/dev/null")
        lab.__exit__()
        print("removed", lab.id)
