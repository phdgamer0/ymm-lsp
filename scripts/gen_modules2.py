#!/usr/bin/env python3
"""Add the standard library of 2026-12 to data/builtins.json (run after gen_lang.py; idempotent).

* signature rows of the strict checker (src/strict_sigs.cpp, `@Module.fn(types) -> result`) become `signatures` of the
  module: new modules (Process, Hash, Encoding, Csv, Json, Itertools, Collections, Ffi) and the functions the older
  modules gained (Os.Exists, Os.Walk, Os.Glob, Os.Run, Regex.span, ...). The structured functions already in the file win.
* classes written in y-- (src/stdymm/*.ymm, exported by src/std_ymm.cpp): Collections.Deque, DefaultDict, OrderedMap,
  CappedList, BitSet, FixedArray, Time.Date, DateTime, TimeDelta and the datetime_* functions, Random.Generator, Process.Child.
* values: System.stdin / stdout / stderr.
* the module Types: its `define type` names (src/stdymm/types.ymm) as `types`.

usage: python3 scripts/gen_modules2.py [path/to/y---lang]
"""
import json, os, re, sys

here = os.path.dirname(os.path.abspath(__file__))
lang = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', '..', 'y---lang')
path = os.path.join(here, '..', 'data', 'builtins.json')
data = json.load(open(path))
rd = lambda *p: open(os.path.join(lang, *p), encoding='utf-8').read()

MODULES = ['Process', 'Hash', 'Encoding', 'Csv', 'Json', 'Itertools', 'Collections', 'Ffi', 'Os', 'Time', 'Regex', 'System', 'Random', 'Math']
DOC = {
    'Process': 'Run other programs without a shell: `Process.run(args)`, `Process.which(name)`, `Process.start(args)` for a child that runs on.',
    'Hash': 'Hashes of text and files: `sha256`, `sha1`, `md5` (hex), `crc32`, `fast`, `sha256_file`, `md5_file`.',
    'Encoding': 'Text encodings: base64 (also URL safe), hex, URL percent encoding. `ValueError` on bad input.',
    'Csv': 'Comma separated values: `parse(text, sep)` gives rows of cells, `stringify(rows, sep)` writes them.',
    'Json': 'JSON text: `parse(str)` gives a json value, `stringify(value, indent)` writes it.',
    'Itertools': 'Combinatorics and sequence helpers: `chain product zip_longest combinations permutations windows group_runs`.',
    'Collections': 'Counters, bisection and the classes Deque, DefaultDict, OrderedMap, CappedList, BitSet, FixedArray (docs/collections-2.md).',
    'Ffi': 'Raw memory, callbacks and errno for `extern` blocks (docs/ffi.md): `alloc free read_bytes write_bytes cstr errno strerror callback sizeof null`.',
}
MODDOC_KEEP = set(m['module'] for m in data['modules'])

# ---- rows ---------------------------------------------------------------------------------------------------------
rows = {m: [] for m in MODULES}
for ln in rd('src', 'strict_sigs.cpp').splitlines():
    m = re.match(r'^@(\w+)\.', ln)
    if m and m.group(1) in rows and ' -> ' in ln:
        fn = re.match(r'^@\w+\.(\w+)', ln).group(1)
        if m.group(1) == 'Process' and fn not in ('run', 'which'):
            continue  # the other rows are the helpers of Process.Child (src/stdymm/child.ymm)
        rows[m.group(1)].append(ln.strip())

def module(name):
    for m in data['modules']:
        if m['module'] == name:
            return m
    m = {'module': name, 'doc': DOC.get(name, ''), 'functions': [], 'values': []}
    data['modules'].append(m)
    return m

for name, rs in rows.items():
    m = module(name)
    if not m.get('doc'):
        m['doc'] = DOC.get(name, '')
    m['signatures'] = rs

# ---- classes and functions written in y-- --------------------------------------------------------------------------
def split_top(s):
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch in '[(':
            depth += 1
        elif ch in '])':
            depth -= 1
        if ch == ',' and depth == 0:
            out.append(cur)
            cur = ''
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return out

def callable_of(name, params, ret, doc=''):
    ps = []
    for p in split_top(params):
        p = p.strip()
        mm = re.match(r'(?:(@const|@|\$|const)\s+)?(\w+)\s*:\s*(.*?)(?:\s*=\s*(.*))?$', p)
        if not mm:
            continue
        ps.append({'name': mm.group(2), 'type': mm.group(3).strip(), 'optional': mm.group(4) is not None})
    return {'name': name, 'params': ps, 'returns': (ret or '').strip(), 'doc': doc}

exports = re.findall(r'\{"(\w+)",\s*"(\w+)",\s*"([\w.]+)"\}', rd('src', 'std_ymm.cpp'))
for mod, name, fname in exports:
    if name.startswith('Native'):
        continue
    src = rd('src', 'stdymm', fname)
    m = module(mod)
    cm = re.search(r'((?:^~.*\n)*)^define class %s(\[[^\]]*\])?:' % name, src, re.M)
    if cm:
        doc = ' '.join(l.lstrip('~ ').strip() for l in cm.group(1).splitlines())
        doc = re.split(r'(?<=\.)\s', doc)[0] if doc else ''
        body = src[cm.end():]
        end = re.search(r'^\}', body, re.M)
        body = body[:end.start()] if end else body
        pub = body.split('#protected:')[0].split('#private:')[0]
        cls = {'name': name, 'doc': doc, 'methods': [], 'properties': []}
        for fm in re.finditer(r'^      define function (\w+)\((.*?)\)(?:\s*->\s*([^:{]*?))?:\s*\{', pub, re.M):
            fn = callable_of(fm.group(1), fm.group(2), fm.group(3))
            if fn['name'] == '__construct__':
                fn['name'] = name
                cls['constructor'] = fn
            elif not fn['name'].startswith('__') or fn['name'] in ('__count__',):
                if not fn['name'].startswith('__'):
                    cls['methods'].append(fn)
        for pm in re.finditer(r'let self\.(\w+): ([^=\n]+?)\s*=', pub):
            if not any(p['name'] == pm.group(1) for p in cls['properties']):
                cls['properties'].append({'name': pm.group(1), 'type': pm.group(2).strip(), 'doc': ''})
        m.setdefault('classes', [])
        m['classes'] = [c for c in m['classes'] if c['name'] != name] + [cls]
    else:
        fm = re.search(r'^define function %s\((.*?)\)(?:\s*->\s*([^:{]*?))?:\s*\{' % name, src, re.M)
        if fm:
            fn = callable_of(name, fm.group(1), fm.group(2))
            m['functions'] = [f for f in m['functions'] if f['name'] != name] + [fn]
            m['functions'][-1]['sig'] = ''

# ---- values -----------------------------------------------------------------------------------------------------------
sysm = module('System')
for n, t, d in (('stdin', 'InStream', 'Standard input: `read_line()`, `read()`, `lines()`; `read_line` raises EOFError at the end.'),
                ('stdout', 'OutStream', 'Standard output: `write(str)`, `write_line(str?)`, `flush()`.'),
                ('stderr', 'OutStream', 'Standard error: `write(str)`, `write_line(str?)`, `flush()`.')):
    if not any(v['name'] == n for v in sysm['values']):
        sysm['values'].append({'name': n, 'type': t, 'doc': d})

# ---- the module Types: the `define type` lines of src/stdymm/types.ymm --------------------------------------------------
tm = module('Types')
tm['doc'] = 'Ready-made type names: `import Number, Integral from Types` or `Types.Number`. `Ordered` is a constraint (only in `[T: Ordered]`).'
tm['types'] = []
for ln in rd('src', 'stdymm', 'types.ymm').splitlines():
    mm = re.match(r'^define type (\w+(?:\[[^\]]*\])?)\s*=\s*(.*)$', ln)
    if mm:
        rhs = mm.group(2).strip()
        tm['types'].append({'name': mm.group(1).split('[')[0], 'type': mm.group(1) + ' = ' + rhs,
                            'doc': ('A constraint: `%s`.' if rhs.startswith('has ') else 'A type name: `%s`.') % rhs})

json.dump(data, open(path, 'w'), indent=1, ensure_ascii=False)
open(path, 'a').write('\n')
print('modules: ' + ', '.join('%s %d rows/%d fn/%d cls' % (m['module'], len(m.get('signatures', [])), len(m['functions']), len(m.get('classes', []))) for m in data['modules']), file=sys.stderr)
