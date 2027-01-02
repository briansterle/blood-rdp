# /// script
# requires-python = ">=3.11"
# ///
"""Benchmark any RDP client against any RDP server, over emulated links.

    uv run bench/bench.py quick                     one workload, one link, about a minute
    uv run bench/bench.py full                      every workload on every link
    uv run bench/bench.py check                     test the harness itself
    uv run bench/bench.py list                      clients, servers and links
    uv run bench/bench.py report DIR                print the report of an earlier run again
    uv run bench/bench.py clean                     remove what a crashed run left behind

Compare several pairs by giving --pair more than once. They run alternately, and
the first one is the baseline of the comparison:

    uv run bench/bench.py quick --pair xfreerdp:shadow --pair blood:blood

It needs Linux with sudo, and: gcc make iproute-tc iperf3 ethtool libXtst-devel
libXext-devel freetype-devel dejavu-sans-mono-fonts xorg-x11-server-Xvfb, and for
the xrdp server xorgxrdp. BLOOD_BIN names the folder with the Blood binaries.

How it works
  The client and the server run in network namespaces of their own, joined by a
  router that adds delay, loss and a rate limit. The server shares an X display
  on which a seeded scene plays. The client draws into an Xvfb whose pixels a
  small C program reads from shared memory. Everything uses one clock.

What the numbers mean
  latency   From a mouse button at the client (XTEST) until all of a 48x48 box has
            changed colour at the client. "there" is the way to the probe program
            on the server's desktop, "back" the way from its drawing to the client.
            "local" is the same without RDP: the floor. Trials without an answer
            count as infinitely slow, they are not left out. Results include the
            detection time, below 0.1 ms on an idle machine (resolution_us per trial).
  frames/s  Frames whose eight number marks have all arrived. "torn" counts the
            frames of which only a part was seen.
  late      From the drawing of a frame on the server to its arrival at the client.
  gap       The longest time without a new complete frame.
  bytes     All bytes on the sender's network card: headers and resent packets too.
  CPU       Of the client or server with all its children, plus that of the X server on
            its side, 100% = one core. Compare the sums: xrdp captures the screen inside
            its X server, the others do it themselves. The X server on the server's side
            also draws the scene; the "local" rows show how much that is.
  quality   PSNR of five pictures at the client against the scene, drawn again from
            its seed. Compare speed only at similar quality. Below 30 dB during motion
            usually means a mix of two frames.
  connect   From the first TCP SYN until every 16x16 tile of the desktop is there.

What it cannot tell
  Xvfb has no vsync and no monitor: the latency of a real display comes on top.
  All clients decode and draw without a GPU here. Sound, clipboard, resizing and
  several monitors are not measured. Typing, scrolling and dragging are played on
  the server, so only the latency clicks travel from the client. Loss is random
  for every packet; real Wi-Fi loses packets in bursts.
"""
import argparse, datetime, gzip, json, os, platform, random, subprocess, sys, time
from pathlib import Path

import adapters, lab as lab_module, session, stats
from lab import HERE, PROFILES, Lab, measure_link

WORKLOADS = ("idle", "typing", "scroll", "drag", "video")


def sh(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()


def parse_pairs(texts):
    """"client:server" texts to adapter pairs, and the reasons for those that cannot run."""
    pairs, unsupported = [], []
    for text in texts:
        c, _, s = text.partition(":")
        if c not in adapters.CLIENTS or s not in adapters.SERVERS:
            sys.exit(f"Unknown pair {text}. Clients: {', '.join(adapters.CLIENTS)}. Servers: {', '.join(adapters.SERVERS)}.")
        client, server = adapters.CLIENTS[c], adapters.SERVERS[s]
        why = client.unavailable or server.unavailable
        if why:
            unsupported.append(f"{c} > {s}: not supported yet ({why})")
            continue
        unsupported += [f"{c} > {s}, {metric}: not supported yet ({(client.cannot | server.cannot)[metric]})" for metric in adapters.METRICS if metric in client.cannot | server.cannot]
        pairs.append((client, server))
    return pairs, unsupported


def metadata(args, pairs, unsupported):
    return {
        "started": datetime.datetime.now().astimezone().isoformat(timespec="seconds"), "argv": sys.argv, "args": vars(args) | {"func": None},
        "pairs": [[c.name, s.name] for c, s in pairs], "unsupported": unsupported,
        "versions": {**{f"client {c.name}": c.version() for c, _ in pairs}, **{f"server {s.name}": s.version() for _, s in pairs},
                     "Xvfb": sh("rpm", "-q", "xorg-x11-server-Xvfb"), "python": platform.python_version(), "kernel": platform.release(),
                     "font": sh("rpm", "-q", "dejavu-sans-mono-fonts"), "harness": sh("git", "-C", str(HERE), "describe", "--always", "--dirty")},
        "machine": {"cpu": next((l.split(":")[1].strip() for l in open("/proc/cpuinfo") if l.startswith("model name")), "?"), "cores": os.cpu_count(),
                    "loadavg_start": os.getloadavg(), "tcp": sh("sysctl", "-n", "net.ipv4.tcp_congestion_control")},
        "size": list(args.size), "links": [], "commands": {},
    }


def write(out, records, meta):
    (out / "meta.json").write_text(json.dumps(meta, indent=1))
    cells = stats.summarise(records)
    (out / "summary.json").write_text(json.dumps(cells, indent=1))
    (out / "report.md").write_text(stats.report(cells, records, meta))


def load(d):
    with gzip.open(d / "raw.jsonl.gz", "rt") as f:
        return [json.loads(line) for line in f], json.loads((d / "meta.json").read_text())


def size(text):
    width, _, height = text.partition("x")
    if not (width.isdigit() and height.isdigit() and int(width) >= 1280 and int(height) >= 720):
        raise argparse.ArgumentTypeError("a size is written as 1920x1080, and 1280x720 is the smallest")
    return int(width), int(height)


def measure(args):
    session.set_size(*args.size)
    pairs, unsupported = parse_pairs(args.pair)
    for u in unsupported:
        print(u)
    if not pairs:
        sys.exit("Nothing to measure.")
    nets, workloads = [PROFILES[n] for n in args.net], args.workload
    meta = metadata(args, pairs, unsupported)
    if os.getloadavg()[0] > os.cpu_count() / 4:
        print(f"Warning: the machine is busy (load {os.getloadavg()[0]:.1f}). Affected results get a *.")
    out = Path(args.out) if args.out else HERE / "results" / time.strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=True)
    records, started = [], time.monotonic()
    total = args.rounds * len(workloads) * (len(nets) * len(pairs) + 1)
    try:
        with Lab() as lab, gzip.open(out / "raw.jsonl.gz", "wt") as raw:
            for p in nets:
                lab.shape(p)
                meta["links"].append({"profile": p.name, "about": p.about, "netem": p.netem(1)} | measure_link(lab, quick=args.command == "quick", loss=p.loss_pct > 0))
            for rnd in range(args.rounds):
                # Every round visits every cell once, in another order. Pairs alternate within a cell: A B, B A, A B ...
                cells = [(w, p) for w in workloads for p in nets]
                random.Random(rnd).shuffle(cells)
                todo = [(w, None, None, None) for w in workloads]
                for i, (w, p) in enumerate(cells):
                    order = pairs[(rnd + i) % len(pairs):] + pairs[:(rnd + i) % len(pairs)]
                    todo += [(w, p, c, s) for c, s in order]
                for w, p, c, s in todo:
                    seed = 1000 * (rnd + 1) + WORKLOADS.index(w)  # all pairs of a round get the same scene, clicks and losses
                    waited = lab.wait_until_quiet(stats.BUSY, 5 if args.command == "quick" else 60)
                    if p:
                        lab.shape(p, seed)
                    rec = session.run(lab, c, s, w, seed=seed, seconds=args.seconds, trials=args.trials, input=args.input,
                                      wants=["latency"] if c is None and args.command == "quick" else None)
                    rec |= {"round": rnd, "profile": p.name if p else "-", "waited_for_quiet_s": waited}
                    records.append(rec)
                    raw.write(json.dumps(rec) + "\n")
                    raw.flush()
                    lat = stats.quantile(stats.latencies(rec), .5)
                    print(f"[{len(records)}/{total} {time.monotonic() - started:4.0f}s] round {rnd + 1} {w:7} {rec['profile']:9} {rec['client']} > {rec['server']}: "
                          f"median {stats.num(lat)} ms" + "".join(f"\n    ERROR {e[:400]}" for e in rec["errors"]), flush=True)
                    if len(records) % 10 == 0:
                        write(out, records, meta | {"commands": lab.commands})
            meta["commands"] = lab.commands
            meta["machine"]["loadavg_end"] = os.getloadavg()
    finally:
        if records:  # also after Ctrl-C: what is measured is measured
            write(out, records, meta)
    print("\n" + (out / "report.md").read_text())
    print(f"Written to {out}")


def cmd_list(_):
    for kind, all_ in (("client", adapters.CLIENTS), ("server", adapters.SERVERS)):
        for a in all_.values():
            lacks = "; ".join(f"no {m}: {why}" for m, why in a.cannot.items())
            print(f"{kind} {a.name}: " + (f"not supported yet: {a.unavailable}" if a.unavailable else f"{a.version()}{'; ' + lacks if lacks else ''}"))
    for p in PROFILES.values():
        print(f"link {p.name}: {p.about}")


def cmd_report(args):
    records, meta = load(Path(args.dir))
    write(Path(args.dir), records, meta)
    print((Path(args.dir) / "report.md").read_text())


def cmd_check(args):
    import checks
    sys.exit(checks.main(args.only))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)
    for cmd, nets, work, rounds, trials, seconds in (("quick", ["broadband"], ["typing"], 3, 10, 3), ("full", list(PROFILES), list(WORKLOADS), 5, 20, 6)):
        p = sub.add_parser(cmd)
        p.add_argument("--pair", action="append", metavar="CLIENT:SERVER", help="may be given more than once; the first is the baseline")
        p.add_argument("--net", nargs="+", default=nets, choices=PROFILES)
        p.add_argument("--workload", nargs="+", default=work, choices=WORKLOADS)
        p.add_argument("--rounds", type=int, default=rounds, help="fresh sessions per cell")
        p.add_argument("--trials", type=int, default=trials, help="latency trials per session")
        p.add_argument("--seconds", type=float, default=seconds, help="length of the workload phase")
        p.add_argument("--input", choices=("button", "key"), default="button")
        p.add_argument("--size", type=size, default=(1280, 720), metavar="WxH", help="of the desktop")
        p.add_argument("--out", help="result folder")
        p.set_defaults(func=measure)
    sub.add_parser("list").set_defaults(func=cmd_list)
    p = sub.add_parser("report"); p.add_argument("dir"); p.set_defaults(func=cmd_report)
    p = sub.add_parser("check"); p.add_argument("only", nargs="*"); p.set_defaults(func=cmd_check)
    sub.add_parser("clean").set_defaults(func=lambda _: lab_module.clean())
    args = ap.parse_args()
    if hasattr(args, "pair"):
        args.pair = args.pair or ["xfreerdp:shadow"]
        if args.rounds * args.trials < 30:
            print("Warning: fewer than 30 latency trials per cell. Do not draw conclusions from this run.")
    try:
        args.func(args)
    finally:
        adapters.remove_copies()


if __name__ == "__main__":
    main()
