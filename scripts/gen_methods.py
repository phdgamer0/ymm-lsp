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
# the table is several raw strings side by side (cl refuses one of more than 16,380 bytes): join them all
rows = ''.join(re.findall(r'R"ROWS\((.*?)\)ROWS"', src, re.S))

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
globs = {}  # global function rows: name -> [(params text, returns)]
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
    if recv == '':
        globs.setdefault(name, []).append((params, ret))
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

# global functions: every row name (not the internal `__` ones, not the conversions that are also type names) with its
# parameter names, types and defaults, one signature per distinct shape of parameter names. The hand-written entries of
# gen_builtins.py keep their docs.
DOC = {
    'eprint': 'Write the values separated by spaces to standard error, without a newline.',
    'eprintln': 'Write the values separated by spaces to standard error, then a newline.',
    'abs': 'Absolute value of a number.', 'round': 'Round to the nearest integer, or to `digits` decimals: `round(2.567, %digits = 1)`.',
    'clamp': 'Limit a value to the range `lo`..`hi`.', 'divmod': 'Quotient and remainder as a tuple.',
    'all': 'True if every element of the iterable is true.', 'any': 'True if any element of the iterable is true.',
    'chr': 'The character of a code point.', 'ord': 'The code point of a one-character string.',
    'enumerate': 'Pairs (index, element) of an iterable.', 'zip': 'Tuples of the elements of several iterables, side by side.',
    'repr': 'Text of a value as the program would write it.', 'reversed': 'The elements of a sequence in reverse order.',
    'sorted': 'A sorted copy of an iterable (`%reverse = true` for the other direction).',
    'sleep': 'Pause the current task for the given seconds.', 'yield': 'Let other tasks run.', 'current_task': 'The task that runs this code.',
}
skip = re.compile(r'^(__|[A-Z]|u?int\d+$|byte$|float(32|64)$|c_)')
have = {f['name']: f for f in data['functions']}
for name, rs in sorted(globs.items()):
    if skip.match(name):
        continue
    sigs, seen = [], set()
    for params, ret in rs:
        names = tuple(x.split(":")[0].strip() for x in split_top(params))
        if names in seen:
            continue
        seen.add(names)
        sigs.append('%s(%s)%s' % (name, params, ' -> ' + ret if ret else ''))
    f = have.get(name)
    if f is None:
        f = {'name': name, 'sig': '', 'doc': DOC.get(name, 'Built-in function.')}
        data['functions'].append(f)
    f['sig'] = sigs[0]
    if len(sigs) > 1:
        f['sigs'] = sigs
    else:
        f.pop('sigs', None)
data['functions'].sort(key=lambda f: f['name'])
data['methods'] = {k: v for k, v in sorted(methods.items())}
open(p, 'w').write(json.dumps(data, indent=1, ensure_ascii=False) + '\n')
print('methods:', {k: len(v) for k, v in sorted(methods.items())}, 'untyped:', untyped)
