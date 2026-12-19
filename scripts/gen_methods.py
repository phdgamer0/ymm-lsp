#!/usr/bin/env python3
"""Built-in methods of y-- values (str, list, tuple, set, dict, int, float, range, vector, file) for completion,
signature help and types, written into data/builtins.json under "methods".

Source: the strict checker's signature rows in y---lang/src/strict_sigs.cpp (typed, one row per overload), plus the
VM's own method names from `ymm --dump-methods` for methods without a row (untyped).

usage: python3 scripts/gen_methods.py [path/to/y---lang] [path/to/ymm]
"""
import json, os, re, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
lang = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', '..', 'y---lang')
ymm = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser('~/.yenv/bin/ymm')

src = open(os.path.join(lang, 'src', 'strict_sigs.cpp')).read()
rows = src[src.index('R"ROWS(') + 7: src.index(')ROWS"')]

# receiver pattern -> the kinds of values it applies to (the LSP's type names)
KINDS = {'str': ['str'], 'list[T]': ['list'], 'seq[T]': ['list', 'tuple'], 'seq[list[U]]': ['list', 'tuple'],
         'list[list[U]]': ['list'], 'seq[tuple[K, V]]': ['list', 'tuple'], 'set[T]': ['set'], 'dict[K, V]': ['dict'],
         'tuple[T, ...]': ['tuple'], 'bytes': ['bytes'], 'fixed': ['fixed'], 'vector[T]': ['vector'], 'vector[int]': ['vector'], 'file': ['file'],
         'path': ['path'], 'permission': ['permission'], 'serial': ['serial'],
         'num': ['int', 'float'], 'int': ['int'], 'float': ['float'], 'bigint': ['bigint'], 'range': ['range']}
VM_KIND = {'string': 'str', 'list': 'list', 'tuple': 'tuple', 'set': 'set', 'dict': 'dict', 'int': 'int',
           'range': 'range', 'vector': 'vector', 'file': 'file', 'bytes': 'bytes'}


def split_top(s, sep=','):
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch in '[(':
            depth += 1
        elif ch in '])':
            depth -= 1
        if ch == sep and depth == 0:
            out.append(cur.strip())
            cur = ''
            continue
        cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


methods = {}
for line in rows.split('\n'):
    line = line.strip()
    if not line or line.startswith('#'):
        continue
    mutates = line.startswith('!')
    if mutates:
        line = line[1:]
    arrow = line.rfind(') -> ')
    head, ret = line[:arrow + 1], line[arrow + 5:].strip()
    open_ = head.index('(')
    callee, params = head[:open_], head[open_ + 1:-1]
    dot = callee.rfind('.')
    recv, name = callee[:dot], callee[dot + 1:]
    if recv == '' or recv.startswith('@'):
        continue  # global and module functions: data/builtins.json has them
    if recv not in KINDS:
        print('unknown receiver', recv, file=sys.stderr)
        continue
    for kind in KINDS[recv]:
        methods.setdefault(kind, []).append({'recv': recv, 'name': name, 'params': split_top(params),
                                             'returns': ret, 'mutates': mutates})

# names the VM has without a typed row
try:
    out = subprocess.run([ymm, '--dump-methods'], capture_output=True, text=True, timeout=60).stdout
except Exception as e:
    print('no ymm --dump-methods:', e, file=sys.stderr)
    out = ''
untyped = 0
for line in out.split('\n'):
    parts = line.split()
    if len(parts) != 2 or parts[0] not in VM_KIND:
        continue
    kind, name = VM_KIND[parts[0]], parts[1]
    if not any(m['name'] == name for m in methods.get(kind, [])):
        methods.setdefault(kind, []).append({'recv': kind, 'name': name, 'params': None, 'returns': '', 'mutates': False})
        untyped += 1

p = os.path.join(here, '..', 'data', 'builtins.json')
data = json.load(open(p))
data['methods'] = {k: v for k, v in sorted(methods.items())}
open(p, 'w').write(json.dumps(data, indent=1, ensure_ascii=False) + '\n')
print('methods:', {k: len(v) for k, v in sorted(methods.items())}, 'untyped:', untyped)
