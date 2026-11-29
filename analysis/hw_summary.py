#!/usr/bin/env python3
"""hw_summary.py — summarise the cross-hardware campaign (scripts/hw_campaign.sh).

Reads every machine folder in results/hw/ (and, unless --no-legion, the paper's
own Legion campaigns: results/final_v3 gcc shuffled and results/nested), and
writes

  results/hw/summary.csv   one row per machine, group, keys, mode, structure, n
  results/hw/summary.md    the tables for the revision: speed relative to the
                           reference structure at 2^20 and at each machine's
                           largest size, and the cross-machine checksum check

Reference structures, as in the paper: btree8_bl_a64 for groups AF and AB; for
group B the faster of splus8 and splus16 in each session ("the faster S+ tree",
results/nested/PLAN.md).

How a number is formed: within one session, the median over repetitions; across
sessions, the median of those. A ratio is formed within each session (both
structures were timed in the same run, interleaved) and the median of the
per-session ratios is reported. "all" in the `wins` column means the structure
was faster than the reference in every session, "none" slower in every
session, otherwise "mixed" — the claim rule used throughout the paper.

Standard library only:  python3 analysis/hw_summary.py [--include-quick] [--no-legion]
"""
import csv
import glob
import os
import re
import statistics
import sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HW = os.path.join(ROOT, "results", "hw")
INCLUDE_QUICK = "--include-quick" in sys.argv
LEGION = "--no-legion" not in sys.argv

SETS = {
    "AF": ["sorted_array", "btree8_bl_a64", "fusion8", "fusion8_bf", "fusion8_c", "fusion16_w"],
    "AB": ["sorted_array", "btree8_bl_a64", "btree8", "btree8_bl", "btree8_a64", "btree16_bl_a64"],
    "B":  ["sorted_array", "btree8_bl", "splus8", "splus16", "clusterjump", "rs18_e16", "pgm16", "spline32"],
}
REF = {"AF": "btree8_bl_a64", "AB": "btree8_bl_a64", "B": "splus_best"}

# runs[(machine, group, keys, mode, session)] = {(structure, n): [ns, ...]}
runs = defaultdict(lambda: defaultdict(list))
checks = defaultdict(set)      # (group-free) (keys, seed-session, structure, n) -> {checksum}
checks_by_machine = defaultdict(lambda: defaultdict(set))
cpu_name = {}


def read_csv(path, machine, group, keys, mode, session, only=None):
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            s = r["structure"]
            if only and s not in only:
                continue
            n = int(r["n"])
            runs[(machine, group, keys, mode, session)][(s, n)].append(float(r["ns_per_query"]))
            checks_by_machine[(keys, group[0], session, s, n)][machine].add(r["checksum"])


# --- the machines run with hw_campaign.sh -------------------------------------
for d in sorted(glob.glob(os.path.join(HW, "*"))):
    if not os.path.isdir(d):
        continue
    machine = os.path.basename(d)
    if machine.endswith("-quick") and not INCLUDE_QUICK:
        continue
    mt = os.path.join(d, "machine.txt")
    if os.path.exists(mt):
        m = re.search(r"Model name:\s*(.+)", open(mt).read())
        cpu_name[machine] = m.group(1).strip() if m else "?"
    for p in glob.glob(os.path.join(d, "*.csv")):
        m = re.match(r"(AF|AB|B)_(uniform|clustered|nested)_(tput|lat)_s(\d+)\.csv$", os.path.basename(p))
        if m:
            read_csv(p, machine, m.group(1), m.group(2), m.group(3), int(m.group(4)))

# --- the paper's own Legion campaigns (native Windows, g++ 16) ----------------
if LEGION:
    cpu_name["legion-native"] = "Intel Core Ultra 7 255HX (paper campaign)"
    for p in glob.glob(os.path.join(ROOT, "results", "final_v3", "gcc_*_shuffled_s*.csv")):
        m = re.match(r"gcc_(tput|lat)_shuffled_s(\d+)\.csv$", os.path.basename(p))
        if m:
            for g in ("AF", "AB"):
                read_csv(p, "legion-native", g, "uniform", m.group(1), int(m.group(2)), set(SETS[g]))
    for p in glob.glob(os.path.join(ROOT, "results", "nested", "*_nested_s*.csv")):
        m = re.match(r"(tput|lat)_nested_s(\d+)\.csv$", os.path.basename(p))
        if m:
            read_csv(p, "legion-native", "B", "nested", m.group(1), int(m.group(2)), set(SETS["B"]))

if not runs:
    sys.exit("no results found under results/hw/")

# --- per-session medians, then across sessions --------------------------------
per_session = defaultdict(dict)   # (machine, group, keys, mode, n) -> {session: {structure: median}}
for (machine, group, keys, mode, session), cells in runs.items():
    for (s, n), xs in cells.items():
        per_session[(machine, group, keys, mode, n)].setdefault(session, {})[s] = statistics.median(xs)

rows = []
for (machine, group, keys, mode, n), sess in sorted(per_session.items()):
    for st in sess.values():
        if group == "B" and "splus8" in st and "splus16" in st:
            st["splus_best"] = min(st["splus8"], st["splus16"])
    ref = REF[group]
    for s in SETS[group] + (["splus_best"] if group == "B" else []):
        ns = [st[s] for st in sess.values() if s in st]
        if not ns:
            continue
        ratios = [st[s] / st[ref] for st in sess.values() if s in st and ref in st]
        faster = [st[s] < st[ref] for st in sess.values() if s in st and ref in st]
        wins = "all" if faster and all(faster) else "none" if faster and not any(faster) else "mixed"
        rows.append({
            "machine": machine, "cpu": cpu_name.get(machine, "?"), "group": group, "keys": keys,
            "mode": mode, "structure": s, "n": n, "log2n": n.bit_length() - 1, "sessions": len(ns),
            "median_ns": round(statistics.median(ns), 3),
            "ref": ref, "ratio_to_ref": round(statistics.median(ratios), 3) if ratios else "",
            "faster_than_ref": wins if s != ref else "",
        })

os.makedirs(HW, exist_ok=True)
with open(os.path.join(HW, "summary.csv"), "w", newline="") as f:
    w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
    w.writeheader()
    w.writerows(rows)

# --- checksum agreement across machines ---------------------------------------
agree = disagree = 0
bad = []
for key, by_machine in checks_by_machine.items():
    sums = set().union(*by_machine.values())
    if len(by_machine) < 2:
        continue
    if len(sums) == 1:
        agree += 1
    else:
        disagree += 1
        bad.append((key, {m: sorted(v) for m, v in by_machine.items()}))

# --- the markdown tables -------------------------------------------------------
machines = sorted({r["machine"] for r in rows})
idx = {(r["machine"], r["group"], r["keys"], r["mode"], r["structure"], r["log2n"]): r for r in rows}
out = []
out.append("# Cross-hardware replication — summary\n")
out.append("Generated by `analysis/hw_summary.py`. Ratios are time relative to the reference "
           "(below 1 = faster than the reference); `all`/`none`/`mixed` = faster in all, no, or some sessions.\n")
out.append("## Machines\n")
out.append("| label | CPU |\n|---|---|")
for m in machines:
    out.append(f"| {m} | {cpu_name.get(m, '?')} |")
out.append("")
out.append(f"## Checksums\n\nCells timed on two or more machines with identical key sets: {agree} agree, "
           f"{disagree} disagree." + (" **Investigate the disagreements before using these results.**" if disagree else
                                    " Every machine returned the same answers.") + "\n")
for key, by in bad[:20]:
    out.append(f"- {key}: {by}")


def table(group, keys, mode, log2n_choice):
    sts = SETS[group] + (["splus_best"] if group == "B" else [])
    hdr = "| structure | " + " | ".join(machines) + " |"
    lines = [hdr, "|---|" + "---|" * len(machines)]
    any_cell = False
    for s in sts:
        cells = []
        for m in machines:
            lg = log2n_choice(m, group, keys, mode)
            r = idx.get((m, group, keys, mode, s, lg)) if lg else None
            if r:
                any_cell = True
                cells.append(f"{r['ratio_to_ref']} ({r['faster_than_ref'] or 'ref'}) @2^{lg}, {r['median_ns']} ns")
            else:
                cells.append("—")
        lines.append(f"| {s} | " + " | ".join(cells) + " |")
    return lines if any_cell else []


def at(lg):
    return lambda m, g, k, mo: lg


def largest(m, g, k, mo):
    lgs = [r["log2n"] for r in rows if r["machine"] == m and r["group"] == g and r["keys"] == k and r["mode"] == mo]
    return max(lgs) if lgs else None


for group, keysets in (("AF", ["uniform"]), ("AB", ["uniform"]), ("B", ["uniform", "clustered", "nested"])):
    for keys in keysets:
        for mode in ("tput", "lat"):
            for label, choice in (("n = 2^20", at(20)), ("each machine's largest n", largest)):
                t = table(group, keys, mode, choice)
                if t:
                    out.append(f"## Group {group}, {keys} keys, {'throughput' if mode == 'tput' else 'latency'}, {label}\n")
                    out.append(f"Reference: `{REF[group]}`.\n")
                    out.extend(t)
                    out.append("")

with open(os.path.join(HW, "summary.md"), "w") as f:
    f.write("\n".join(out) + "\n")
print(f"wrote results/hw/summary.csv ({len(rows)} rows) and results/hw/summary.md; "
      f"machines: {', '.join(machines)}; checksums: {agree} agree, {disagree} disagree")
