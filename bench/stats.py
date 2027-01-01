"""From raw session records to summary numbers and a report. Reads only what session.py wrote."""
import math, random, statistics
from collections import defaultdict


def quantile(values, q):
    """Nearest rank: always a value that was really measured. A lost answer counts as infinity, so it is not hidden."""
    v = sorted(values)
    return v[max(0, math.ceil(q * len(v)) - 1)] if v else None


def latencies(rec):
    """Milliseconds per trial. A trial without an answer, or one the session never got to, counts as infinite."""
    out = [(t["all"] - t["inject"]) / 1e6 if t["seen"] and t["valid"] else math.inf for t in rec.get("trials", [])]
    return out + [math.inf] * (rec.get("trials_planned", 0) - len(out))


def stages(rec):
    """Median milliseconds: input to probe, probe's own work, and from there to the client's screen."""
    full = [t for t in rec.get("trials", []) if t["seen"] and t.get("at_probe")]
    return [((t["at_probe"] - t["inject"]) / 1e6, (t["probe_drawn"] - t["at_probe"]) / 1e6, (t["all"] - t["probe_drawn"]) / 1e6) for t in full]


def frames(rec):
    """What the client's screen showed of the scene's frames during the workload phase."""
    if "phase" not in rec or "seen" not in rec:
        return None
    s, drawn = rec["seen"], {n: before for n, before, _ in rec.get("drawn", [])}
    begin, end = s["start"], s["end"]
    seconds = (end - begin) / 1e9
    made = [t for t in drawn.values() if begin <= t < end]
    seen = [(n, t) for n, t in s["frames"]]
    # A frame is "late" by the time from the start of its drawing on the server to its appearance at the client.
    late = [(t - drawn[n]) / 1e6 for n, t in seen if n in drawn]
    edges = [begin, *[t for _, t in seen], end]
    made_edges = [begin, *sorted(made), end]
    gap = lambda e: max(b - a for a, b in zip(e, e[1:])) / 1e6
    return {"seconds": seconds, "made": len(made), "seen": len(seen), "partial": s["partial"], "late": late,
            "gap": gap(edges) if made else None, "made_gap": gap(made_edges) if made else None,
            "impossible": sum(1 for n, t in seen if n not in drawn or t < drawn[n]), "psnr": [p for _, p in s["psnr"]]}


def bootstrap(a_rounds, b_rounds, times=2000):
    """95% interval of median(a) - median(b). Draws whole rounds first and trials second, because trials of one session resemble each other."""
    rng = random.Random(1)
    def draw(rounds):
        return statistics.median([x for r in rng.choices(rounds, k=len(rounds)) for x in rng.choices(r, k=len(r))])
    d = sorted(x - y if math.isfinite(x) or math.isfinite(y) else 0 for x, y in ((draw(a_rounds), draw(b_rounds)) for _ in range(times)))
    return d[int(times * 0.025)], d[int(times * 0.975)]


def summarise(records):
    """One entry per (profile, workload, client, server)."""
    cells = defaultdict(list)
    for r in records:
        cells[r["profile"], r["workload"], r["client"], r["server"]].append(r)
    out = []
    for (profile, workload, client, server), recs in cells.items():
        per_round = [x for x in map(latencies, recs) if x]
        lat = [x for r in per_round for x in r]
        st = [x for r in recs for x in stages(r)]
        con = [(r["connect"]["complete"] - r["connect"]["syn"]) / 1e6 if r["connect"]["complete"] else math.inf for r in recs if "connect" in r]
        fr = [f for f in map(frames, recs) if f]
        ph = [r["phase"] for r in recs if "phase" in r]
        secs = sum((p["end"] - p["start"]) / 1e9 for p in ph)
        cpu = lambda side: sum(p["cpu_s"].get(side, 0) for p in ph)
        seen, made = sum(f["seen"] for f in fr), sum(f["made"] for f in fr)
        fsecs = sum(f["seconds"] for f in fr)
        late, psnr = [x for f in fr for x in f["late"]], [x for f in fr for x in f["psnr"]]
        cell = {
            "profile": profile, "workload": workload, "client": client, "server": server,
            "sessions": len(recs), "failed": sum(1 for r in recs if r["errors"]), "errors": [e for r in recs for e in r["errors"]],
            "latency_ms": {"n": len(lat), "median": quantile(lat, .5), "p95": quantile(lat, .95), "p99": quantile(lat, .99),
                           "no_answer": sum(1 for x in lat if x == math.inf), "round_medians": [quantile(r, .5) for r in per_round],
                           "detection_ms": quantile([t["resolution_us"] / 1000 for r in recs for t in r.get("trials", [])], .95)},
            "stages_ms": [statistics.median(x[i] for x in st) for i in range(3)] if st else None,
            "connect_ms": {"n": len(con), "median": quantile(con, .5), "max": max(con)} if con else None,
            "foreign_cores": max(x["foreign_cores"] for r in recs for x in (r, r.get("phase", r))), "stolen_cores": max(x["stolen_cores"] for r in recs for x in (r, r.get("phase", r))),
            "disturbed": sum(1 for r in recs if max(x["foreign_cores"] for x in (r, r.get("phase", r))) > BUSY),
        }
        if ph:
            cell |= {
                "seconds": secs, "down_kbit_s": sum(p["server_sent"] for p in ph) * 8 / secs / 1000, "up_kbit_s": sum(p["client_sent"] for p in ph) * 8 / secs / 1000,
                "cpu_pct": {k: 100 * cpu(k) / secs for k in ("client", "server", "x_client", "x_server", "scene")},
                "cpu_ms_per_frame": {k: 1000 * (cpu(k) + cpu("x_" + k)) / seen for k in ("client", "server")} if seen else None,  # with the X servers
                "fps": seen / fsecs, "fps_made": made / fsecs, "fps_partial": sum(f["partial"] for f in fr) / fsecs,
                "longest_gap_ms": max((f["gap"] for f in fr if f["gap"]), default=None), "longest_gap_made_ms": max((f["made_gap"] for f in fr if f["made_gap"]), default=None),
                "frame_late_ms": {"median": quantile(late, .5), "p95": quantile(late, .95)} if late else None,
                "psnr_db": {"median": statistics.median(psnr), "min": min(psnr)} if psnr else None,
                "impossible_frames": sum(f["impossible"] for f in fr)}
        out.append(cell)
    return out


# ---- the report ----
BUSY = 2.0  # CPU cores used by other programs during a session, above which a result gets a mark


def num(x, digits=1):
    if x is None:
        return "-"
    return "no answer" if math.isinf(x) else f"{x:.{digits}f}" if abs(x) < 100 else f"{x:.0f}"


def table(head, rows):
    return ["| " + " | ".join(head) + " |", "|" + " --- |" * len(head), *["| " + " | ".join(map(str, r)) + " |" for r in rows], ""]


def name(c):
    return "local, no RDP" if c["client"] == "local" else f"{c['client']} > {c['server']}"


def report(cells, records, meta):
    lines = ["# Benchmark " + meta["started"], "",
             "Input to pixel in an Xvfb framebuffer. Xvfb has no vsync and no panel, so the latency of a real display comes on top. `bench.py --help` explains every number.", ""]
    nets = {m["profile"]: m for m in meta["links"]}
    if nets:
        lines += ["## Links, as measured before the run", ""]
        lines += table(["link", "meant", "RTT avg (min-max) ms", "round-trip loss", "down Mbit/s", "up Mbit/s"],
                       [[p, m["about"], f"{m['rtt_avg_ms']:.2f} ({m['rtt_min_ms']:.2f}-{m['rtt_max_ms']:.2f})", f"{m['round_trip_loss_pct']:g}%", num(m["down_mbit"]), num(m["up_mbit"])] for p, m in nets.items()])
    mark = lambda c: ("!" if c["failed"] else "") + ("*" if c["foreign_cores"] > BUSY or c["stolen_cores"] > 0.1 else "")
    order = sorted(cells, key=lambda c: (c["workload"], c["profile"] if c["client"] != "local" else "", c["client"] != "local"))

    lines += ["## Input to pixel latency, ms", ""]
    rows = []
    for c in order:
        l = c["latency_ms"]
        if not l["n"]:
            continue
        rows.append([c["workload"], "-" if c["client"] == "local" else c["profile"], name(c) + mark(c), l["n"], num(l["median"]), num(l["p95"]), num(l["p99"]),
                     f"{num(min(l['round_medians']))}-{num(max(l['round_medians']))}", " + ".join(num(x) for x in c["stages_ms"]) if c["stages_ms"] else "-", l["no_answer"]])
    lines += table(["workload", "link", "client > server", "trials", "median", "p95", "p99", "medians of rounds", "there + probe + back", "no answer"], rows)
    lines += ["\"there\" is input to the probe on the server's desktop; \"back\" is the probe's drawing to the client's screen. "
              "With fewer than 100 trials the p99 is simply the slowest trial.", ""]

    lines += ["## Frames, bytes, CPU and picture quality", ""]
    rows = []
    for c in order:
        if "seconds" not in c:
            continue
        fps = "still" if c["workload"] == "idle" else f"{num(c['fps'])} of {num(c['fps_made'])}" + (f" ({num(c['fps_partial'])} torn)" if c["fps_partial"] > c["fps"] * 1.1 + 1 else "")
        q = c["psnr_db"]
        rows.append([c["workload"], "-" if c["client"] == "local" else c["profile"], name(c) + mark(c), fps, num(c["longest_gap_ms"], 0) if c["workload"] != "idle" else "-",
                     num(c["frame_late_ms"]["median"]) if c["frame_late_ms"] else "-", num(c["down_kbit_s"], 0), num(c["up_kbit_s"], 0),
                     f"{num(c['cpu_pct']['client'])} + {num(c['cpu_pct']['x_client'])}", f"{num(c['cpu_pct']['server'])} + {num(c['cpu_pct']['x_server'])}",
                     " / ".join(num(c["cpu_ms_per_frame"][k], 2) for k in ("client", "server")) if c["cpu_ms_per_frame"] and c["workload"] != "idle" else "-",
                     ("exact" if q["min"] == 99 else f"{num(q['median'])} (min {num(q['min'])})") if q else "none"])
    lines += table(["workload", "link", "client > server", "frames/s shown of made", "longest gap ms", "frame late ms", "down kbit/s", "up kbit/s", "client + its X, CPU %", "server + its X, CPU %", "CPU ms per frame, client / server side", "quality dB"], rows)

    con = [c for c in order if c["connect_ms"]]
    if con:
        lines += ["## Connect: first SYN to the complete first picture, ms", ""]
        pooled = defaultdict(list)
        for r in records:
            if "connect" in r:
                pooled[r["profile"], r["client"], r["server"]].append((r["connect"]["complete"] - r["connect"]["syn"]) / 1e6 if r["connect"]["complete"] else math.inf)
        lines += table(["link", "client > server", "connects", "median", "max"], [[p, f"{c} > {s}", len(v), num(quantile(v, .5)), num(max(v))] for (p, c, s), v in sorted(pooled.items())])

    pairs = meta["pairs"]
    if len(pairs) > 1:
        lines += ["## Compared with the first pair, median latency", "", "An interval that includes 0 means: no difference shown.", ""]
        rows = []
        by = {(c["profile"], c["workload"], c["client"], c["server"]): c for c in cells}
        rounds = defaultdict(list)
        for r in records:
            if latencies(r):
                rounds[r["profile"], r["workload"], r["client"], r["server"]].append(latencies(r))
        for (p, w, c, s) in by:
            if [c, s] == list(pairs[0]) or c == "local":
                continue
            a, b = rounds.get((p, w, c, s)), rounds.get((p, w, *pairs[0]))
            if a and b:
                lo, hi = bootstrap(a, b)
                rows.append([w, p, f"{c} > {s}", num(statistics.median(x for r in a for x in r) - statistics.median(x for r in b for x in r)), f"{num(lo)} to {num(hi)}"])
        lines += table(["workload", "link", "client > server", "difference ms", "95% interval"], sorted(rows))
    if meta["unsupported"]:
        lines += ["## Not supported yet", "", *[f"- {u}" for u in meta["unsupported"]], ""]
    errors = sorted({f"{name(c)}, {c['workload']}, {c['profile']}: {e[:300]}" for c in cells for e in c["errors"]})
    lines += ["## Marks", "", f"- `!` at least one session had an error. `*` other programs used more than {BUSY:g} CPU cores during at least one session, or the VM's host took CPU time away.", *[f"- error: {e}" for e in errors], ""]
    odd = sum(c.get("impossible_frames", 0) for c in cells)
    if odd:
        lines += [f"- {odd} frames were seen before they were drawn or were never drawn. That is a fault of the harness: do not trust this run.", ""]
    return "\n".join(lines)
