"""Native profile by function, from the samples of PUNISHER_PROF_NATIVE (src/host/prof.c).

    uv run scripts/prof_symbols.py <prof_pcs.txt> [--lib name=local copy ...] [--report N] [--top 40] [--nm nm]

prof_pcs.txt holds one section per profiler report ("# frame N"): the process's code mappings ("map" lines, as in
/proc/self/maps) and "address link-register count" lines. Each address is put in its mapping; it is named with the symbols of
a local copy of that file: the game binary (give the one that ran, with its symbols) and any library passed with
--lib (e.g. --lib libmali.so=work/r36s/libs/libmali.so; stripped libraries only have their dynamic symbols).
Addresses in other files count for the file. --report picks a section (default: the last one; 0 = all of them).
--callers also lists, for the busiest functions outside the game binary, the callers seen in the link register
(right for leaf functions such as memcpy; for the others it is where they last called something).
"""
import argparse
import bisect
import collections
import os
import subprocess


def symbols(nm: str, path: str) -> tuple[list[int], list[str]]:
    pairs = {}
    for flags in (["-n", "--defined-only"], ["-n", "--defined-only", "-D"]):
        r = subprocess.run([nm, *flags, path], capture_output=True, text=True)
        for line in r.stdout.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[1] in "tTwWiI":
                pairs.setdefault(int(parts[0], 16), parts[2])
    addrs = sorted(pairs)
    return addrs, [pairs[a] for a in addrs]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("pcs")
    ap.add_argument("--binary", help="local copy of the game binary that ran")
    ap.add_argument("--lib", action="append", default=[], help="name=path of a local copy of a library")
    ap.add_argument("--nm", default="nm")
    ap.add_argument("--report", type=int, default=-1)
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--callers", type=int, default=0, help="callers of the N busiest library functions")
    a = ap.parse_args()

    sections: list[dict] = []
    for line in open(a.pcs):
        if line.startswith("#"):
            sections.append({"maps": [], "pcs": []})
        elif line.startswith("map ") and sections:
            f = line.split()
            lo, hi = (int(x, 16) for x in f[1].split("-"))
            sections[-1]["maps"].append((lo, hi, int(f[3], 16), f[6] if len(f) > 6 else "[anon]"))
        elif line.strip() and sections:
            f = line.split()
            pc, lr, n = (f[0], f[1], f[2]) if len(f) == 3 else (f[0], "0", f[1])
            sections[-1]["pcs"].append((int(pc, 16), int(lr, 16), int(n)))
    if not sections:
        raise SystemExit("no samples")
    picked = sections if a.report == 0 else [sections[a.report if a.report < 0 else a.report - 1]]

    local = dict(kv.split("=", 1) for kv in a.lib)
    syms: dict[str, tuple[list[int], list[str]] | None] = {}

    def local_copy(path: str) -> str | None:
        base = os.path.basename(path)
        if a.binary and base == os.path.basename(a.binary) or base == "punisher":
            return a.binary
        return local.get(base)

    def name_of(sec: dict, pc: int) -> tuple[str, str]:
        m = next((m for m in sec["maps"] if m[0] <= pc < m[1]), None)
        if not m:
            return "(no mapping: kernel or JIT)", "(none)"
        lo, _, off, path = m
        base = os.path.basename(path)
        lc = local_copy(path)
        if lc and lc not in syms:
            syms[lc] = symbols(a.nm, lc)
        if not lc or not syms[lc] or not syms[lc][0]:
            return f"[{base}]", base
        addrs, names = syms[lc]
        va = pc - lo + off      # file offset; equal to the virtual address for the code of these files
        i = bisect.bisect_right(addrs, va) - 1
        return f"{names[i] if i >= 0 else '?'} [{base}]", base

    by_func: collections.Counter[str] = collections.Counter()
    by_file: collections.Counter[str] = collections.Counter()
    callers: dict[str, collections.Counter[str]] = collections.defaultdict(collections.Counter)
    game = os.path.basename(a.binary) if a.binary else "punisher"
    total = 0
    for sec in picked:
        for pc, lr, n in sec["pcs"]:
            total += n
            fn, base = name_of(sec, pc)
            by_file[base] += n
            by_func[fn] += n
            if a.callers and base != game:
                callers[fn][name_of(sec, lr)[0] if lr else "?"] += n
    print(f"{total} samples\nby file:")
    for name, n in by_file.most_common(12):
        print(f"{100.0 * n / total:6.1f}%  {name}")
    print("by function:")
    for name, n in by_func.most_common(a.top):
        print(f"{100.0 * n / total:6.1f}%  {name}")
    if a.callers:
        print("callers of the busiest library functions:")
        for name, n in [x for x in by_func.most_common() if x[0] in callers][: a.callers]:
            print(f"{100.0 * n / total:6.1f}%  {name}")
            for c, cn in callers[name].most_common(6):
                print(f"          {100.0 * cn / total:6.1f}%  <- {c}")


if __name__ == "__main__":
    main()
