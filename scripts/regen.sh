#!/bin/sh
# Rebuild data/builtins.json from the language checkout: modules and functions, methods, keywords, types, hooks, macros, codes.
# usage: scripts/regen.sh [path/to/y---lang]   (then rerun cmake: the file is compiled into the binary)
set -e
here=$(cd "$(dirname "$0")" && pwd)
lang=${1:-$here/../../y---lang}
ymm=$lang/build/release/ymm
[ -x "$ymm" ] || ymm=$HOME/.yenv/bin/ymm
python3 "$here/gen_builtins.py" "$lang" > "$here/../data/builtins.json.new"
mv "$here/../data/builtins.json.new" "$here/../data/builtins.json"
python3 "$here/gen_methods.py" "$lang" "$ymm"
python3 "$here/gen_lang.py" "$lang" "$ymm"
python3 "$here/gen_modules2.py" "$lang"
