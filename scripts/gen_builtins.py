#!/usr/bin/env python3
"""Generate data/builtins.json: keywords, built-in functions, built-in modules.
usage: gen_builtins.py [path-to-y---lang-checkout] > data/builtins.json"""
import json, re, sys, glob, os

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", "..", "y---lang")

KEYWORDS = ["let", "define", "function", "return", "if", "elif", "else", "for", "while", "do", "then", "break",
            "continue", "skip", "try", "catch", "finally", "throw", "assert", "switch", "case", "default", "import",
            "from", "class", "inherits", "const", "lambda", "cached", "delete", "omit", "in", "is", "and", "or", "not",
            "xor", "nand", "nor", "nxor", "true", "false", "None", "self", "obj", "as"]
# one-liners are written by hand: builtins.cpp carries no docs
FUNCS = {
    "print": ("print(*values)", "Write the values separated by spaces, without a newline."),
    "println": ("println(*values)", "Write the values separated by spaces, then a newline."),
    "input": ("input(prompt?)", "Read a line from standard input, optionally after printing a prompt."),
    "length": ("length(x)", "Number of elements of a list, string, set, tuple, dict or vector."),
    "typeof": ("typeof(x)", "Name of the type of a value."),
    "int": ("int(x)", "Convert a value to int."),
    "bigint": ("bigint(x)", "Convert a value to an arbitrary-size integer."),
    "float": ("float(x)", "Convert a value to float."),
    "bool": ("bool(x)", "Convert a value to bool."),
    "string": ("string(x)", "Convert a value to a string."),
    "range": ("range(end)", "Lazy sequence of integers: range(end) is 0 up to end, range(start, end) start up to end, range(start, end, step) with a step (negative counts down); the end is not included."),
    "list": ("list(x?)", "Build a list from an iterable, or an empty list."),
    "set": ("set(x?)", "Build a set from an iterable, or an empty set."),
    "tuple": ("tuple(x?)", "Build a tuple from an iterable."),
    "dict": ("dict(pairs?)", "Build a dictionary from pairs, or an empty one."),
    "pair": ("pair(key, value)", "Build a key/value pair."),
    "sum": ("sum(list)", "Sum of the elements of a collection."),
    "max": ("max(*values)", "Largest of the arguments, or of one collection."),
    "min": ("min(*values)", "Smallest of the arguments, or of one collection."),
    "swap": ("swap(@a, @b)", "Exchange the values of two variables."),
    "isLocked": ("isLocked(x)", "True if the value is locked against changes."),
    "isConst": ("isConst(x)", "True if the value is constant."),
    "exit": ("exit(code?)", "Stop the program with an exit code."),
}

def parse_module(path):
    t = open(path, encoding="utf-8").read()
    if "not part of the ymm binary" in t[:600]:
        return None  # Socket: an external library, ships its own json
    m = re.search(r"MODULE:\s*(\w+)\s*\n(?:STATUS:.*?\n)?PURPOSE:\s*(.*?)\n\n", t, re.S)
    name = m.group(1)
    mod = {"module": name, "doc": " ".join(m.group(2).split()), "functions": [], "values": []}
    cm = re.search(r"Constants exported by the \w+ module:\n(.*?)\n\n", t, re.S)
    if cm:
        for ln in cm.group(1).splitlines():
            c = re.match(r"\s+(\w+)\s*=\s*(\S+)\s*(.*)", ln)
            if c:
                mod["values"].append({"name": c.group(1), "type": "float", "doc": f"{c.group(1)} = {c.group(2)} {c.group(3)}".strip()})
    for sec in re.split(r"\n─+\n", t)[1:]:
        n = re.search(r"NAME\n\s+(\w+) - (\w+) module", sec)
        if not n:
            continue  # e.g. SocketObj methods
        syn = re.search(r"SYNOPSIS\n\s+(.*?)\n\n", sec, re.S)
        syn = " ".join(syn.group(1).split()) if syn else n.group(1) + "()"
        desc = re.search(r"DESCRIPTION\n(.*?)\n\n", sec, re.S)
        doc = " ".join(desc.group(1).split()) if desc else ""
        doc = re.split(r"(?<=\.)\s", doc)[0] if doc else ""
        sm = re.match(r"(.*?)\s*\b" + re.escape(n.group(1)) + r"\((.*)\)\s*$", syn)
        ret = sm.group(1) if sm else ""
        params = []
        if sm and sm.group(2).strip():
            for p in re.split(r",\s*(?![^()]*\))", sm.group(2)):
                p = p.strip()
                if p == "...":
                    params.append({"name": "...", "type": "", "optional": True, "variadic": True})
                    continue
                pn, _, pt = p.partition(":")
                params.append({"name": pn.strip(), "type": pt.strip(), "optional": "?" in pn})
        mod["functions"].append({"name": n.group(1), "params": params, "returns": ret, "doc": doc, "sig": syn})
    return mod

mods = [m for m in (parse_module(p) for p in sorted(glob.glob(os.path.join(root, "Documentations/LibDoc/*/*.txt")))) if m]
# overloads: the first is the `sig`; signature help lists all of them
OVERLOADS = {"range": ["range(end)", "range(start, end)", "range(start, end, step)"], "max": ["max(collection)", "max(*values)"],
             "min": ["min(collection)", "min(*values)"]}
out = {"keywords": KEYWORDS,
       "functions": [dict({"name": k, "sig": v[0], "doc": v[1]}, **({"sigs": OVERLOADS[k]} if k in OVERLOADS else {})) for k, v in FUNCS.items()],
       "modules": mods}
json.dump(out, sys.stdout, indent=1, ensure_ascii=False)
print()
