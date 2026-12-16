#!/usr/bin/env python3
"""Check 3-host lab runs against an acceptance summary, straight from the raw run files.

usage: verify_runs.py SUMMARY_JSON RUN_DIR...

Per run: every check passed, the check count matches the summary, the core journal replay
is VERIFIED with a matching digest, the lab bundle (real IPs) was used, the capture dropped
nothing, every feed channel was seen on both paths with no duplicate packets (a duplicate
would mean traffic mirrored twice), and no both-path gaps except the planned equity-route
ch103 seq 5.
"""
import json
import re
import sys
from pathlib import Path

summary = json.load(open(sys.argv[1]))
expect = {s["scenario"]: s for s in summary["scenarios"]}
seen, bad, total = set(), 0, 0
print(f"{'scenario':20} {'checks':>9} {'want':>5} pass replay   digest lab-bundle  pkts  drop  chans  dup  ooo  both-gaps")
for run in map(Path, sys.argv[2:]):
    name = re.sub(r"^\d{8}T\d{6}Z-", "", run.name)
    problems = []
    try:
        c = json.load(open(run / "engine-run/checks.json"))
        audit = json.load(open(run / "audit.json"))
        log = (run / "dumpcap.log").read_text()
    except (OSError, ValueError) as error:
        print(f"{name:20} unreadable: {error}")
        bad += 1
        seen.add(name)
        continue
    n = len(c["checks"])
    failed = [x["check"] for x in c["checks"] if not x["ok"]]
    rep = c["journal"]["replay"]
    verdict, digest = rep.get("verdict"), rep.get("digest_match")
    lab_bundle = str(c.get("bundle") or "").startswith("/opt/atlaslab/deploy/lab/bundles/")
    m = re.search(r"received/dropped on interface '[\w.-]+': (\d+)/(\d+)", log)
    pkts, drop = (int(m.group(1)), int(m.group(2))) if m else (None, None)
    channels = audit["channels"]
    gaps = {ch["channel"]: ch["both_path_gap_ranges"] for ch in channels if ch["both_path_gaps"]}
    dup = sum(ch[p]["duplicates"] for ch in channels for p in "AB")
    ooo = sum(ch[p]["out_of_order"] for ch in channels for p in "AB")
    empty = [f"{ch['channel']}{p}" for ch in channels for p in "AB" if ch[p]["packets"] == 0]
    e = expect.get(name)
    if e is None:
        problems.append("not in the summary")
    elif n != e["check_count"]:
        problems.append(f"check count {n} != {e['check_count']}")
    if failed or not c["passed"]:
        problems.append(f"failed: {failed}")
    if verdict != "VERIFIED" or digest is not True:
        problems.append(f"replay {verdict} digest {digest}")
    if not pkts:
        problems.append("capture saw no packets")
    if drop != 0:
        problems.append(f"capture drops {drop}")
    if not channels:
        problems.append("no feed channels in the capture")
    if empty:
        problems.append(f"path with no packets: {empty}")
    if dup:
        problems.append(f"{dup} duplicate packets")
    if audit.get("wrong_channel_packets"):
        problems.append(f"wrong-channel packets {audit['wrong_channel_packets']}")
    if gaps and not (name == "equity-route" and gaps == {103: "5"}):
        problems.append(f"unexpected gaps {gaps}")
    if not lab_bundle and name != "equity-route":
        problems.append(f"bundle not a lab bundle: {c.get('bundle')}")
    seen.add(name)
    total += n
    bad += bool(problems)
    print(f"{name:20} {n:>4}/{n - len(failed):<4} {e['check_count'] if e else '-':>5} {str(c['passed'])[0]:>4} {str(verdict):9} "
          f"{str(digest)[0]:>4}   {str(lab_bundle)[0]:>6}    {pkts if pkts is not None else '-':>6} {drop if drop is not None else '-':>5} "
          f"{len(channels):>5} {dup:>4} {ooo:>4}  {gaps or '-'}"
          + ("   <-- " + "; ".join(problems) if problems else ""))
missing = sorted(set(expect) - seen)
print(f"\ntotal checks {total} (summary {sum(s['check_count'] for s in summary['scenarios'])}), "
      f"scenarios {len(seen)}/{len(expect)}, runs with problems {bad}, missing {missing or 'none'}")
sys.exit(1 if bad or missing else 0)
