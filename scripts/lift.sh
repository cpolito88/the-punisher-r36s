#!/bin/bash
# Seeds (vtables, RTTI), catalog and lifting of an exe. Runs in the punisher-build container (or on a host with
# python3, capstone and pefile). Usage:
#   scripts/lift.sh <analysis exe> <work directory> [catalog|lift|all]   (default: all)
# Example from the host:
#   docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:/src" -w /src punisher-build \
#     scripts/lift.sh work/punisher.analysis.exe work/lift
# The generated code goes to <directory>/gen (ignored by git, like all of work/).
set -euo pipefail
EXE="$1"; L="$2"; STEP="${3:-all}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PCRECOMP="${PCRECOMP:-$ROOT/work/pcrecomp}"
[ -f "$PCRECOMP/.punisher-patched" ] || "$ROOT/scripts/setup_pcrecomp.sh" "$PCRECOMP"
mkdir -p "$L"
t0=$(date +%s); step() { echo; echo "=== [+$(( $(date +%s) - t0 ))s] $*"; }
if [ "$STEP" = catalog ] || [ "$STEP" = all ]; then
  step "seed vtable/RTTI"
  python3 "$PCRECOMP/tools/cpp/vtable_scan.py" "$EXE" --seeds "$L/vtable_seeds.json"
  python3 "$PCRECOMP/tools/cpp/rtti.py" "$EXE" --seeds "$L/rtti_seeds.json"
  python3 - "$L" "$ROOT/config/seeds.txt" "$ROOT/config/crt_native.txt" <<'PY'
import json, sys
d = sys.argv[1]; seen, out = set(), []
for n in ("vtable_seeds.json", "rtti_seeds.json"):
    for e in json.load(open(f"{d}/{n}")):
        if e["address"] not in seen:
            seen.add(e["address"]); out.append(e)
for cfg in sys.argv[2:]:                            # config/seeds.txt, config/crt_native.txt
    for line in open(cfg):
        line = line.split("#", 1)[0].strip()
        if line:
            a = int(line.split()[0], 16)
            if a not in seen:
                seen.add(a); out.append({"address": a, "note": cfg})
json.dump(out, open(f"{d}/seeds_all.json", "w")); print(f"{len(out)} seed")
PY
  step "catalog"
  python3 "$ROOT/scripts/run_lift.py" catalog "$EXE" "$L/seeds_all.json" "$L/catalog.json"
fi
if [ "$STEP" = lift ] || [ "$STEP" = all ]; then
  step "lifting"
  rm -rf "$L/gen"; mkdir -p "$L/gen"
  python3 "$ROOT/scripts/run_lift.py" lift "$EXE" "$L/catalog.json" "$L/gen"
fi
step "done"
