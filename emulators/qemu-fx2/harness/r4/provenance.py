#!/usr/bin/env python3
# r4/provenance.py: write r4/r3_clip_provenance.md from r3review/results.jsonl, the run folders and the queue scripts
import json, glob, hashlib, os, re, subprocess
os.chdir(os.path.expanduser("~/fx2-work"))
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
CL = REPO + "/artifacts/qemu-fx2/clips/"
md5 = lambda p: hashlib.md5(open(p, "rb").read()).hexdigest()
qs = sorted(glob.glob("r3/*.sh") + glob.glob("r3/runs2/*.sh") + glob.glob("r3/runs3/*.sh"))
def qline(run, es):
    # every queue line that starts this run; a run re-queued later (queue3/queue4) has several. Take the last one
    # whose ES file name matches the plugin's mcsim= ES, else the last one.
    hits = []
    for q in qs:
        if "save" in q or "check" in q or "pass" in q: continue
        for n, l in enumerate(open(q), 1):
            if l.lstrip().startswith("#"): continue
            if re.search(r"(^run %s |[ /]%s (?=\S)|\b%s \$CFX)" % (run, run, run), l) and "echo" not in l.split(run)[0][-12:]:
                hits.append(("%s:%d" % (q, n), l.strip()))
    # the queue log with the latest line naming this run tells which script started the saved run
    last = None
    for lg in glob.glob("r3/queue*.log") + glob.glob("r3/runs2/queue*.log") + glob.glob("r3/runs3/queue*.log"):
        for ln in open(lg, errors="replace"):
            m = re.match(r"(\d\d:\d\d:\d\d) .*\b%s\b" % re.escape(run), ln)
            if m and (last is None or m.group(1) >= last[0]): last = (m.group(1), lg[:-4] + ".sh")
    if last: hits = [h for h in hits if h[0].startswith(last[1] + ":")] or hits
    good = [h for h in hits if os.path.basename(es) in h[1]] or hits
    return (good[-1] + (len(hits),)) if hits else ("-", "-", 0)
rows = []; ok = 0
for l in open("r3review/results.jsonl"):
    r = json.loads(l); run = r["runs"][0]
    con1 = open(run + "/con.log", errors="replace").readline()
    b = re.search(r"(\S*/qemu-system-aarch64)", con1).group(1)
    m = re.search(r"mcsim=([^,']*)", con1); pe = m.group(1) if m else "-"
    clip_md5 = md5(CL + r["folder"] + "/C0001.MP4")
    v = open(run + "/verify.txt").read(); vm = re.search(r"md5 ([0-9a-f]{32})", v).group(1)
    good = clip_md5 == r["md5"] == vm and b == r["con1_bin"] and pe == r["es"]; ok += good
    qf, ql, nh = qline(run, pe)
    if nh > 1: qf += " [inference: run queued %d times; this is the script whose log names it last]" % nh
    rows.append((r["folder"], clip_md5, run, b.split("/")[3], r["es"].replace(os.path.expanduser("~") + "/fx2-work/", ""),
                 md5(r["es"])[:12], "yes" if good else "NO", qf, ql))
out = ["# Round-3 clip provenance (md5 -> run folder -> binary -> ES)", "",
 "Written in round 4 by `~/fx2-work/r4/provenance.py`. The round-3 clip folders have no run.txt for Runs 2 and",
 "Runs 3 clips (harness/r3/runs2/save.sh did not write one; fixed in round 4). Existing clip folders are not changed,",
 "so this table ties each clip back to its run instead.", "",
 "Sources: `~/fx2-work/r3review/results.jsonl` (clip review), line 1 of each run's con.log (binary path and the",
 "plugin's `mcsim=` ES), each run's verify.txt (md5), the clip's C0001.MP4 (md5 re-computed now) and the queue",
 "scripts in `~/fx2-work/r3/` (`harness/r3/`).", "",
 "Check column: yes = saved C0001.MP4 md5 = results.jsonl md5 = verify.txt md5, con.log binary = results.jsonl",
 "binary, and con.log `mcsim=` = the ES the header check used (results.jsonl). %d of %d rows are yes." % (ok, len(rows)), "",
 "All ES paths are under `~/fx2-work/`. Every ES listed regenerates byte-identically with the current",
 "`tools/mcsim_es.py` (log: `~/fx2-work/r4/es_md5_check.log`).", "",
 "Queue line: some runs were queued more than once (queue.sh, then queue3.sh or queue4.sh after a fix). The line",
 "shown is in the script whose queue log names the run last, and whose ES matches the con.log `mcsim=` ES",
 "[inference: the logs give times, not the command line].", "",
 "Binary: `sony-fx2-qemu-cfx` = `~/sony-fx2-qemu-cfx/build/qemu-system-aarch64`; `sony-fx2-qemu-11.1.3` = main tree.", "",
 "| clip folder (`clips/`) | C0001.MP4 md5 | run folder (`~/fx2-work/`) | binary tree | ES | ES md5 (12) | check | queue line |",
 "|---|---|---|---|---|---|---|---|"]
for f, m, run, b, es, em, g, qf, ql in rows:
    out.append("| %s | `%s` | `%s` | %s | `%s` | `%s` | %s | `%s` |" % (f, m, run, b, es, em, g, qf.replace("r3/", "r3/")))
out += ["", "Queue lines in full (variables such as `$R`, `$H4`, `$F` are set at the top of each queue script):", ""]
for f, m, run, b, es, em, g, qf, ql in rows:
    out.append("- `%s` (%s): `%s`" % (run, qf, ql.replace("`", "'")))
open("r4/r3_clip_provenance.md", "w").write("\n".join(out) + "\n")
print(ok, len(rows))
