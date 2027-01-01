"""Checks of the harness itself: give it a known truth, and see whether it reports that truth.

Each check is a function that yields (what, expected, got, passed).
"""
import json, math, os, subprocess, time

import adapters, session, stats
from lab import PROFILES, SERVER_IP, Lab, Profile, measure_link, sudo, udp_rate, wait_for


def median_latency(recs):
    return stats.quantile([x for r in recs for x in stats.latencies(r)], .5)


def near(got, want, tolerance):
    return got is not None and math.isfinite(got) and abs(got - want) <= tolerance


def check_link(lab):
    """The emulated links have the delay, loss and rate that their names promise."""
    for p in PROFILES.values():
        lab.shape(p)
        m = measure_link(lab, loss=p.loss_pct > 0)
        want = 2 * p.delay_ms
        yield f"{p.name}: average RTT, ms", f"{want:g}", f"{m['rtt_avg_ms']:.2f}", near(m["rtt_avg_ms"], want, 1 + p.jitter_ms * 0.4)
        loss, n = 100 * (1 - (1 - p.loss_pct / 100) ** 2), m["ping_count"]
        sigma = 100 * math.sqrt(max(loss / 100 * (1 - loss / 100), 1e-9) / n)
        yield f"{p.name}: round-trip loss of {n} packets, %", f"{loss:.2f}", f"{m['round_trip_loss_pct']:.2f}", near(m["round_trip_loss_pct"], loss, 4 * sigma + 0.01)
        if p.mbit:
            got = udp_rate(lab, 2 * p.mbit)
            yield f"{p.name}: rate when twice as much is sent, Mbit/s", f"{p.mbit:.1f}", f"{got:.1f}", near(got, p.mbit, 0.05 * p.mbit)
        yield f"{p.name}: TCP reaches, Mbit/s down / up (information)", "-", f"{m['down_mbit']} / {m['up_mbit']}", True


def check_bytes(lab):
    """The byte counters agree with a transfer of known size."""
    for p, size in ((PROFILES["lan"], 20_000_000), (PROFILES["badwifi"], 2_000_000)):
        lab.shape(p, seed=7)
        server = lab.start("iperf", ["iperf3", "-s", "-p", 34999], ns="server")
        wait_for("iperf3", lambda: lab.listening(34999), 5, server)
        c0, s0 = lab.bytes("client"), lab.bytes("server")
        r = sudo("ip", "netns", "exec", lab.ns["client"], "iperf3", "-J", "-R", "-n", size, "-c", SERVER_IP, "-p", 34999)
        c1, s1 = lab.bytes("client"), lab.bytes("server")
        lab.stop(server)
        end = json.loads(r.stdout)["end"]
        payload = end["sum_sent"]["bytes"]
        want = payload + math.ceil(payload / 1448) * 66 + end["sum_sent"]["retransmits"] * 1514
        got = s1[1] - s0[1]
        yield f"{p.name}: server sent {payload} bytes of payload; on the wire", f"{want}", f"{got}", near(got, want, 0.01 * want)
        lost = 100 * (1 - (c1[0] - c0[0]) / got)
        yield f"{p.name}: part that the client did not receive, %", f"{p.loss_pct:g}", f"{lost:.2f}", near(lost, p.loss_pct, 0.05 if not p.loss_pct else 1)


def check_cpu(lab):
    """CPU time includes children that have already ended."""
    p = lab.start("burn", ["sh", "-c", "timeout 1 sh -c 'while :; do :; done'; timeout 1 sh -c 'while :; do :; done'; sleep 30"])
    time.sleep(3)
    got = lab.cpu_s(p)
    lab.stop(p)
    yield "two children that each worked for 1 s, CPU seconds", "2.00", f"{got:.2f}", near(got, 2, 0.1)


def check_load(lab):
    """Work by other programs is noticed, and the harness's own is not mistaken for it."""
    got = []
    for burners in (0, 3):
        others = [subprocess.Popen(["timeout", "9", "sh", "-c", "while :; do :; done"]) for _ in range(burners)]
        got.append(session.run(lab, None, None, "video", seconds=4, trials=5)["foreign_cores"])
        for p in others:
            p.wait()
    yield "three busy programs outside, CPU cores more than without", "3", f"{got[1] - got[0]:.2f} ({got[0]:.2f} without)", near(got[1] - got[0], 3, 0.6)


def check_delay(lab):
    """A probe that answers 25 ms later gives 25 ms more, in the floor measurement."""
    recs = {0: [], 25: []}
    for i in range(3):
        for d in (0, 25) if i % 2 == 0 else (25, 0):
            recs[d].append(session.run(lab, None, None, "idle", seed=i, trials=15, wants=["latency"], probe_args=["--delay-ms", d]))
    a, b = median_latency(recs[0]), median_latency(recs[25])
    yield "floor without RDP, median ms", "below 1", f"{a:.3f}", a < 1
    yield "25 ms added in the probe, difference of medians, ms", "25", f"{b - a:.3f}", near(b - a, 25, 0.5)


def check_delay_rdp(lab):
    """The same through a real client and server, and a longer link."""
    c, s = adapters.CLIENTS["xfreerdp"], adapters.SERVERS["shadow"]
    plain, slow = PROFILES["lan"], Profile("lan+50", "", delay_ms=25)
    cases = {"plain": (plain, 0), "probe": (plain, 100), "link": (slow, 0)}
    recs = {k: [] for k in cases}
    for i in range(3):
        for k in list(cases)[i:] + list(cases)[:i]:
            lab.shape(cases[k][0])
            recs[k].append(session.run(lab, c, s, "idle", seed=i, trials=15, wants=["latency"], probe_args=["--delay-ms", cases[k][1]]))
    m = {k: median_latency(v) for k, v in recs.items()}
    # shadow looks at the screen a fixed number of times per second, so a delay is rounded to its next look
    yield f"xfreerdp > shadow ({m['plain']:.1f} ms): 100 ms added in the probe, ms", "100", f"{m['probe'] - m['plain']:.1f}", near(m["probe"] - m["plain"], 100, 20)
    yield "xfreerdp > shadow: 50 ms RTT added to the link, ms", "50", f"{m['link'] - m['plain']:.1f}", near(m["link"] - m["plain"], 50, 20)


def check_silence(lab):
    """A desktop that never answers is reported as no answer, not as a fast or a missing result."""
    r = session.run(lab, None, None, "idle", trials=10, wants=["latency"], probe_args=["--dead", 1], timeout_ms=500)
    yield "a probe that never answers", "no answer, and an error", f"{stats.num(median_latency([r]))}, {len(r['errors'])} error", median_latency([r]) == math.inf and bool(r["errors"])


def check_frames(lab):
    """A known frame rate and a known stall."""
    r = stats.frames(session.run(lab, None, None, "drag", seconds=5, trials=0, wants=["frames"], show_args=["--fps", 20]))
    yield "scene at 20 frames/s, frames/s seen", "20", f"{r['seen'] / r['seconds']:.2f}", near(r["seen"] / r["seconds"], 20, 0.3)
    yield "its longest gap, ms", "50", f"{r['gap']:.1f}", near(r["gap"], 50, 6)
    r = stats.frames(session.run(lab, None, None, "video", seconds=5, trials=0, wants=["frames"], show_args=["--freeze-at", 200, "--freeze-ms", 600]))
    yield "scene that stops for 600 ms, longest gap, ms", "600 to 625", f"{r['gap']:.1f}", 595 <= r["gap"] <= 625
    yield "frames seen before they were drawn", "0", str(r["impossible"]), r["impossible"] == 0
    yield "picture quality without RDP", "exact (99)", f"{min(r['psnr'])}", min(r["psnr"]) == 99


def check_picture(lab):
    """A wrong first picture is not taken for the right one."""
    screen = session.Screen(lab, "server", session.free_displays(1)[0])
    screen.ready()
    show = lab.start("show", [session.TOOLS / "show", "--seed", 1], env={"DISPLAY": screen.display})
    wait_for("the scene", lambda: "ready" in show.log.read_text(), 10, show)
    for seed, want in ((1, True), (2, False)):
        look = session.watcher(lab, "look", "connect", screen, "--port", 1, "--seed", seed, "--timeout-ms", 1000, ns="client", root=True)
        r = session.json_lines(look, 10)[-1]
        lab.stop(look)
        yield f"scene 1 compared with scene {seed}", "complete" if want else "not complete", f"{r['tiles_here']} of {r['tiles']} tiles", bool(r["complete"]) == want
    lab.stop(show, screen.proc)
    screen.remove()


def main(only):
    todo = {k[6:]: f for k, f in globals().items() if k.startswith("check_")}
    failed = 0
    print(f"load {os.getloadavg()[0]:.2f}, harness {subprocess.run(['git', 'describe', '--always', '--dirty'], capture_output=True, text=True, cwd=session.TOOLS.parent).stdout.strip()}")
    with Lab() as lab:
        for name in only or todo:
            print(f"\n{name}: {todo[name].__doc__.splitlines()[0]}", flush=True)
            try:
                for what, want, got, ok in todo[name](lab):
                    failed += not ok
                    print(f"  {'ok  ' if ok else 'FAIL'} {what}: expected {want}, got {got}", flush=True)
            except Exception as e:
                failed += 1
                print(f"  FAIL stopped by {type(e).__name__}: {e}", flush=True)
            lab.shape(PROFILES["lan"])
    print(f"\n{'All checks passed.' if not failed else f'{failed} FAILED.'}")
    return 1 if failed else 0
