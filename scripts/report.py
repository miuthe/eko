#!/usr/bin/env python3
"""Turn one fault scenario into a PASS/FAIL verdict and an HTML report.

    scripts/report.py ecu.csv events.csv [-o report.html]

ecu.csv comes from "demo-ecu -o", events.csv from "ekod -l". Both are stamped
with the target's monotonic clock. For every fault, the application must
  1. detect it, and leave the OK state, within --detect-ms;
  2. return to OK within --recover-ms of the fault ending.
It must also stay OK whenever no fault explains a change.

Exit status: 0 all passed, 1 something failed, 2 unusable input.
"""
import argparse
import csv
import html
import json
import re
import sys

STATES = ("OK", "DEGRADED", "SAFE")


class InputError(Exception):
    pass


def load(path, columns):
    try:
        with open(path, newline="", encoding="utf-8") as fp:
            rows = list(csv.DictReader(fp))
    except OSError as e:
        raise InputError(f"{path}: {e.strerror}") from e
    if not rows:
        raise InputError(f"{path}: no data")
    for number, row in enumerate(rows, 2):
        if any(row.get(c) is None for c in columns):
            raise InputError(f"{path}:{number}: expected columns {', '.join(columns)}")
        try:
            for c in columns:
                if c in ("t_ms", "accel_x_g"):
                    row[c] = float(row[c])
        except ValueError:
            raise InputError(f"{path}:{number}: not a number") from None
        if "state" in columns and row["state"] not in STATES:
            raise InputError(f"{path}:{number}: unknown state {row['state']!r}")
    return rows


def find_faults(events):
    """List the faults, each with its start and end time (None if never ended)."""
    faults, active = [], {}
    for e in events:
        device, kind, detail, t = e["device"], e["event"], e["detail"], e["t_ms"]
        if kind == "inject" and detail.startswith("fault "):
            fault = {"device": device, "name": detail[len("fault "):], "start": t, "end": None}
        elif kind == "kill":
            fault = {"device": device, "name": "driver killed", "start": t, "end": None}
        elif kind in ("inject", "restart"):
            # "clear" ends injected faults; a restart ends everything, because
            # the new driver starts without faults.
            keep = []
            for f in active.get(device, []):
                if kind == "inject" and f["name"] == "driver killed":
                    keep.append(f)
                else:
                    f["end"] = t
                    if kind == "restart":
                        match = re.search(r"back in ([\d.]+) ms", detail)
                        f["restart_ms"] = float(match.group(1)) if match else None
            active[device] = keep
            continue
        else:
            continue
        faults.append(fault)
        active.setdefault(device, []).append(fault)
    return faults


def judge(samples, events, detect_ms, recover_ms):
    """Return (faults with verdicts, unexplained samples)."""
    faults = find_faults(events)
    if not faults:
        raise InputError("no fault in the event log: nothing to judge")
    for f in faults:
        f.update(cause=None, detect=None, recover=None, recovered_at=None, problem=None)
        limit = f["start"] + detect_ms
        # A fault already cleared cannot be credited for a later detection,
        # except a killed driver, which may be back before the next cycle.
        if f["end"] is not None and f["name"] != "driver killed":
            limit = min(limit, f["end"])
        seen = next((s for s in samples if f["start"] <= s["t_ms"] <= limit
                     and s["diag"] != "none" and s["state"] != "OK"), None)
        if seen is None:
            f["problem"] = "not detected"
            continue
        f["cause"] = seen["diag"]
        f["detect"] = seen["t_ms"] - f["start"]
        if f["end"] is None:
            f["problem"] = "never ended"
            continue
        since = max(f["end"], seen["t_ms"])
        back = next((s for s in samples if s["t_ms"] >= since and s["state"] == "OK"), None)
        if back is None:
            f["problem"] = "did not recover"
            continue
        f["recovered_at"] = back["t_ms"]
        f["recover"] = back["t_ms"] - f["end"]
        if f["recover"] > recover_ms:
            f["problem"] = "recovered too late"

    first_ok = next((i for i, s in enumerate(samples) if s["state"] == "OK"), None)
    if first_ok is None:
        raise InputError("the application never reached OK")
    for f in faults:
        if f["recovered_at"] is not None:
            f["until"] = f["recovered_at"]
        elif f["problem"] == "not detected" and f["end"] is not None:
            f["until"] = f["end"] + recover_ms      # a late reaction is not a false alarm
        else:
            f["until"] = float("inf")
    unexplained = [s for s in samples[first_ok:] if s["state"] != "OK" and
                   not any(f["start"] <= s["t_ms"] < f["until"] for f in faults)]
    return faults, unexplained


def ms(value):
    return "-" if value is None else f"{value:.0f} ms"


def print_verdict(faults, unexplained, ok):
    print(f"{'':6}{'fault':34}{'detected as':14}{'detected in':>12}{'recovered in':>14}")
    for f in faults:
        print(f"{'FAIL' if f['problem'] else 'PASS':6}{f['device'] + ' ' + f['name']:34}"
              f"{f['cause'] or '-':14}{ms(f['detect']):>12}{ms(f['recover']):>14}"
              f"{'  ' + f['problem'] if f['problem'] else ''}")
    print(f"{'FAIL' if unexplained else 'PASS':6}no false alarm"
          + (f": {len(unexplained)} unexplained cycles" if unexplained else ""))
    passed = sum(not f["problem"] for f in faults)
    print(f"VERDICT: {'PASS' if ok else 'FAIL'} ({passed}/{len(faults)} faults handled)")


# ---- HTML -------------------------------------------------------------------

W, LEFT, RIGHT = 960, 78, 12
PLOT_TOP, PLOT_H, STRIP_TOP, STRIP_H = 34, 170, 226, 22
H = 290

CSS = """
:root{--page:#f9f9f9;--card:#fff;--ink:#191919;--ink2:#666;--grid:#e7e7e7;--axis:#c2c2c2;
--series:#257de0;--band:#191919;--ok:#0aac23;--warn:#fbb315;--crit:#dc3c3d}
@media(prefers-color-scheme:dark){:root{--page:#0b0b0b;--card:#191919;--ink:#efefef;
--ink2:#9c9c9c;--grid:#303030;--axis:#474747;--series:#338ced;--band:#efefef}}
*{box-sizing:border-box}
body{margin:0;background:var(--page);color:var(--ink);font:16px/1.5 system-ui,sans-serif}
main{max-width:1040px;margin:0 auto;padding:40px 20px}
h1{font-size:30px;line-height:1.2;margin:0 0 4px}h2{font-size:18px;margin:0 0 4px}
p{margin:0;color:var(--ink2)}
.card{background:var(--card);border:1px solid var(--grid);border-radius:10px;padding:20px;
margin-top:24px;overflow-x:auto}
svg{display:block;width:100%;min-width:640px;height:auto;margin-top:12px}
svg text{font:12px system-ui,sans-serif;fill:var(--ink2)}
.key{display:flex;gap:18px;flex-wrap:wrap;color:var(--ink2);font-size:14px;margin-top:8px}
.dot{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:6px}
table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums}
th,td{text-align:left;padding:9px 10px;border-bottom:1px solid var(--grid);white-space:nowrap}
th{color:var(--ink2);font-weight:500;font-size:14px}.n{text-align:right}
.mark{font-weight:600}.mark::before{content:"";display:inline-block;width:10px;height:10px;
border-radius:50%;margin-right:8px;background:var(--ok)}.mark.bad::before{background:var(--crit)}
#read{min-height:1.5em;font-variant-numeric:tabular-nums;font-size:14px;margin-top:8px}
"""

JS = """
const svg=document.querySelector('svg'),line=document.getElementById('cross'),
read=document.getElementById('read'),idle=read.textContent;
svg.addEventListener('pointermove',e=>{
 const b=svg.getBoundingClientRect(),x=(e.clientX-b.left)*D.w/b.width;
 const t=D.t0+(x-D.l)/(D.w-D.l-D.r)*(D.t1-D.t0);
 if(t<D.t0||t>D.t1)return;
 let i=0,j=D.s.length-1;
 while(i<j){const m=(i+j)>>1;D.s[m][0]<t?i=m+1:j=m;}
 const s=D.s[i];line.setAttribute('x1',x);line.setAttribute('x2',x);line.style.display='';
 read.textContent=((s[0]-D.t0)/1000).toFixed(2)+' s   '+s[1].toFixed(3)+' g   '+s[2]
  +(s[3]!=='none'?'   ('+s[3]+')':'');
});
svg.addEventListener('pointerleave',()=>{line.style.display='none';read.textContent=idle;});
"""


def chart(samples, faults):
    t0, t1 = samples[0]["t_ms"], samples[-1]["t_ms"]
    span = max(t1 - t0, 1.0)
    peak = max(0.1, max(abs(s["accel_x_g"]) for s in samples) * 1.15)

    def x(t):
        return LEFT + (min(max(t, t0), t1) - t0) / span * (W - LEFT - RIGHT)

    def y(g):
        return PLOT_TOP + (1 - g / peak) / 2 * PLOT_H

    out = [f'<svg viewBox="0 0 {W} {H}" role="img" aria-label="Acceleration used by the '
           'application and its state over time, with the injected faults">']
    for n, f in enumerate(faults, 1):
        a = x(f["start"])
        b = max(x(t1 if f["end"] is None else f["end"]), a + 2)
        out.append(f'<rect x="{a:.1f}" y="{PLOT_TOP}" width="{b - a:.1f}" '
                   f'height="{STRIP_TOP + STRIP_H - PLOT_TOP}" fill="var(--band)" opacity=".08"/>'
                   f'<text x="{(a + b) / 2:.1f}" y="{PLOT_TOP - 8}" text-anchor="middle" '
                   f'style="fill:var(--ink);font-weight:600">{n}</text>')
    for g in (peak, 0.0, -peak):
        out.append(f'<line x1="{LEFT}" x2="{W - RIGHT}" y1="{y(g):.1f}" y2="{y(g):.1f}" '
                   f'stroke="var(--{"axis" if g == 0 else "grid"})"/>'
                   f'<text x="{LEFT - 8}" y="{y(g) + 4:.1f}" text-anchor="end">{g:+.2f} g</text>')
    points = " ".join(f'{x(s["t_ms"]):.1f},{y(s["accel_x_g"]):.1f}' for s in samples)
    out.append(f'<polyline points="{points}" fill="none" stroke="var(--series)" '
               'stroke-width="2" stroke-linejoin="round"/>')

    # One rectangle per uninterrupted state.
    colors = dict(zip(STATES, ("ok", "warn", "crit")))
    out.append(f'<text x="{LEFT - 8}" y="{STRIP_TOP + 15}" text-anchor="end">state</text>')
    start = 0
    for i in range(1, len(samples) + 1):
        if i == len(samples) or samples[i]["state"] != samples[start]["state"]:
            a = x(samples[start]["t_ms"])
            b = x(samples[min(i, len(samples) - 1)]["t_ms"])
            state = samples[start]["state"]
            out.append(f'<rect x="{a:.1f}" y="{STRIP_TOP}" width="{max(b - a, 1):.1f}" '
                       f'height="{STRIP_H}" fill="var(--{colors[state]})">'
                       f'<title>{state}</title></rect>')
            start = i
    step = next((k for k in (1, 2, 5, 10, 30, 60, 120) if span / 1000 / k <= 12), 300)
    for sec in range(0, int(span / 1000) + 1, step):
        out.append(f'<text x="{x(t0 + sec * 1000):.1f}" y="{STRIP_TOP + STRIP_H + 20}" '
                   f'text-anchor="middle">{sec} s</text>')
    out.append(f'<line id="cross" y1="{PLOT_TOP}" y2="{STRIP_TOP + STRIP_H}" '
               'stroke="var(--ink2)" style="display:none"/></svg>')
    return "".join(out), {
        "w": W, "l": LEFT, "r": RIGHT, "t0": t0, "t1": t1,
        "s": [[s["t_ms"], s["accel_x_g"], s["state"], s["diag"]] for s in samples]}


def build_html(samples, faults, unexplained, ok, detect_ms, recover_ms):
    esc = html.escape
    svg, data = chart(samples, faults)
    rows = []
    for n, f in enumerate(faults, 1):
        restart = f.get("restart_ms")
        rows.append(
            f'<tr><td>{n}</td><td><span class="mark{" bad" if f["problem"] else ""}">'
            f'{esc("FAIL: " + f["problem"] if f["problem"] else "PASS")}</span></td>'
            f'<td>{esc(f["device"] + " " + f["name"])}</td><td>{esc(f["cause"] or "-")}</td>'
            f'<td class="n">{ms(f["detect"])}</td><td class="n">{ms(f["recover"])}</td>'
            f'<td class="n">{"-" if restart is None else f"{restart:.2f} ms"}</td></tr>')
    passed = sum(not f["problem"] for f in faults)
    alarm = (f"{len(unexplained)} control cycles left OK without a fault to explain it."
             if unexplained else "No false alarm: without a fault, it stayed OK.")
    key = "".join(f'<span><span class="dot" style="background:var(--{c})"></span>{s}</span>'
                  for s, c in zip(STATES, ("ok", "warn", "crit")))
    payload = json.dumps(data).replace("<", "\\u003c")
    return f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>eKo crash-test report</title><style>{CSS}</style></head><body><main>
<h1><span class="mark{'' if ok else ' bad'}">{'PASS' if ok else 'FAIL'}</span>: {passed} of {len(faults)} faults handled</h1>
<p>{len(samples)} control cycles. {alarm}</p>
<section class="card"><h2>Acceleration used by the application, and its state</h2>
<p id="read">Numbered bands are faults. Move over the chart to read values.</p>{svg}
<div class="key">{key}</div></section>
<section class="card"><h2>Verdict per fault</h2>
<p>Pass: detected within {detect_ms:.0f} ms, and back to OK within {recover_ms:.0f} ms of the fault ending.</p>
<table><thead><tr><th>#</th><th>Verdict</th><th>Fault</th><th>Detected as</th>
<th class="n">Detected in</th><th class="n">Recovered in</th><th class="n">Driver restart</th></tr></thead>
<tbody>{''.join(rows)}</tbody></table></section>
</main><script>const D={payload};{JS}</script></body></html>
"""


def main(argv=None):
    p = argparse.ArgumentParser(description="Judge a fault scenario.")
    p.add_argument("ecu")
    p.add_argument("events")
    p.add_argument("-o", "--output", help="write an HTML report")
    p.add_argument("--detect-ms", type=float, default=500.0)
    p.add_argument("--recover-ms", type=float, default=500.0)
    a = p.parse_args(argv)
    try:
        samples = load(a.ecu, ("t_ms", "accel_x_g", "state", "diag"))
        events = load(a.events, ("t_ms", "device", "event", "detail"))
        samples.sort(key=lambda s: s["t_ms"])
        events.sort(key=lambda e: e["t_ms"])
        faults, unexplained = judge(samples, events, a.detect_ms, a.recover_ms)
    except InputError as e:
        print(f"report.py: {e}", file=sys.stderr)
        return 2
    ok = not unexplained and not any(f["problem"] for f in faults)
    print_verdict(faults, unexplained, ok)
    if a.output:
        with open(a.output, "w", encoding="utf-8", newline="\n") as fp:
            fp.write(build_html(samples, faults, unexplained, ok, a.detect_ms, a.recover_ms))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
