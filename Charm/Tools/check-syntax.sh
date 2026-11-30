#!/usr/bin/env bash
# Fast compile check of individual CHARM sources without touching the build tree.
# Usage: Tools/check-syntax.sh Source/ui/PathView.cpp [more.cpp ...]
# Uses the flags CMake generated for the plugin target (build/compile_commands.json).
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
db="$here/build/compile_commands.json"
[ -f "$db" ] || { echo "configure first: cmake -S $here -B $here/build"; exit 2; }
cmd=$(python3 - "$db" <<'PY'
import json, sys, shlex
db = json.load(open(sys.argv[1]))
for e in db:
    if e["file"].endswith("Source/PluginEditor.cpp") and "Charm.dir" in e.get("output", e.get("command", "")):
        args = shlex.split(e["command"]) if "command" in e else e["arguments"]
        out = []
        skip = False
        for a in args:
            if skip: skip = False; continue
            if a in ("-o", "-MF", "-MT", "-c"): skip = a != "-c"; continue
            if a.endswith("PluginEditor.cpp") or a.startswith("-flto"): continue
            if a in ("-MD",): continue
            out.append(a)
        print(" ".join(shlex.quote(a) for a in out)); break
PY
)
status=0
for f in "$@"; do
  echo "== $f"
  (cd "$here/build" && eval "$cmd -fsyntax-only -Wno-unused-parameter \"$here/$f\"") || status=1
done
exit $status
