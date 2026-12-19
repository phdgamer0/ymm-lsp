#!/usr/bin/env python3
"""Add the language tables to data/builtins.json (run after gen_builtins.py and gen_methods.py; idempotent):
keywords, types, dunders (reflection members and hooks), directives (macros), codes (ymm explain).

Names are read from the language's own sources, so a new keyword, type, hook or error code shows up on the next run.
Only the one-line docs are written here; a name found in the sources without a doc gets a generic one and is
listed on stderr.

usage: python3 scripts/gen_lang.py [path/to/y---lang] [path/to/ymm]
"""
import json, os, re, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
lang = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', '..', 'y---lang')
ymm = sys.argv[2] if len(sys.argv) > 2 else None
for cand in ([ymm] if ymm else []) + [os.path.join(lang, 'build', 'release', 'ymm'), os.path.expanduser('~/.yenv/bin/ymm')]:
    if cand and os.access(cand, os.X_OK):
        ymm = cand
        break
path = os.path.join(here, '..', 'data', 'builtins.json')
data = json.load(open(path))
src = lambda f: open(os.path.join(lang, 'src', f), encoding='utf-8').read()
missing = []

# ---- keywords: the lexer's keywordType, plus the words the parser treats specially -----------------------------
lexer = src('lexer.cpp')
body = lexer[lexer.index('TokenType keywordType'):]
body = body[:body.index('return TokenType::IDENTIFIER')]
kw = re.findall(r'w == "(\w+)"', body)
for extra in ('as', 'None', 'self', 'super', 'obj'):  # `as` binds in `is T as v`; the rest are names the language gives meaning
    if extra not in kw:
        kw.append(extra)
data['keywords'] = kw

KW_DOC = {
    'let': 'Declare a variable: `let x = 1`, `let x: int = 1`, `let const x = 1`.',
    'define': 'Define a function or class: `define function f(): {...}`, `define class C: {...}`.',
    'function': 'Used after `define`, `define lambda` and in the type `function[(A) -> R]`.',
    'class': 'Class definition and the type `class[T]` (a class value).',
    'inherits': 'Name the parent class: `define class B: inherits A: {...}`.',
    'const': 'Constant binding: `let const x`, parameter `const p`, narrowing `as const v`.',
    'is': 'Type test: `x is int`, `x is C as v` narrows x inside the block (also `is not`).',
    'as': 'Bind a narrowed value: `if x is C as v:`; `as @v` reference, `as $v` copy, `as const v`, `as @const v`.',
    'in': 'Membership, and the loop `for x in items`.',
    'skip': 'Skip iterations of the loop, then continue: `skip` (one), `skip n`; a negative count goes back.',
    'switch': '`switch x: { case a then do: {...} default do: {...} }`.',
    'lambda': '`define lambda function(x) -> T: {...}`: an anonymous function (with a capture list `<<...>>` for closures).',
    'cached': 'Cache the results of a function by its arguments.',
    'omit': 'Leave an element or argument out.',
    'delete': 'Delete a variable or field (not allowed in strict mode).',
    'throw': '`throw ValueError, "message"`.',
    'catch': '`catch ValueError as e do: {...}`.',
    'assert': '`assert condition, "message"`.',
    'import': '`import Module`, `import a, b from Module`, `import * from Module`, `import "file.ymm"`.',
    'xor': 'Logical exclusive or (also `nand`, `nor`, `nxor`).',
    'self': 'The object inside a method.',
    'obj': 'The class inside a method: its class fields.',
    'super': 'The parent class: `super(args)` in a constructor, `super.method()`.',
    'None': 'The empty value, and the type of it.',
}
data['keyword_docs'] = {k: v for k, v in KW_DOC.items() if k in kw}

# ---- types ----------------------------------------------------------------------------------------------------
parser = src('parser.cpp')
m = re.search(r'static const char \*names\[\] = \{(.*?)\};', parser, re.S)
tnames = re.findall(r'"(\w+)"', m.group(1))
for extra in ('any', 'None', 'class', 'object', 'function', 'NoType'):
    if extra not in tnames:
        tnames.append(extra)
TYPE_DOC = {
    'int': '64-bit integer; a result that leaves 64 bits becomes a bigint (`--int-overflow` changes the rule for native code).',
    'float': '64-bit floating point number.',
    'bool': '`true` or `false`.',
    'str': 'Text.', 'string': 'Text (the same type as `str`).',
    'bigint': 'Integer of any size.',
    'bytes': 'Packed bytes: `b"ab"`, `bytes(...)`.',
    'range': 'A range of integers: `a..b` (without b), `a...b` (with b).',
    'list': '`list[T]`: ordered, mutable.', 'set': '`set[T]`: unique values.', 'dict': '`dict[K, V]`: key to value map.',
    'tuple': '`tuple[A, B]` or `tuple[T, ...]`: fixed sequence; tuples compare by their first element.',
    'vector': 'Numeric vector `<1, 2, 3>`.',
    'any': 'Any value (strict mode: no static type).', 'NoType': 'Any value (the dynamic mode default).',
    'None': 'The type of `None`; `T | None` makes T optional.',
    'class': '`class[T]`: a class value; bare `class` is any class.',
    'object': '`object()`: an instance of any class; narrow it with `is C as v` before using members.',
    'function': '`function[(A, B) -> R]`: a function value.',
    'num': 'int or float (library signatures).',
    'file': 'An open file stream.',
}
for n in ('int8', 'int16', 'int32', 'int64', 'uint8', 'uint16', 'uint32', 'uint64'):
    bits = n.lstrip('uint').lstrip('int')
    TYPE_DOC[n] = f"Fixed-width {'unsigned ' if n[0] == 'u' else 'signed '}{bits}-bit integer; overflow raises OverflowError (`--release` wraps). Literal suffix `{n[0] if n[0] == 'u' else 'i'}{bits}`."
TYPE_DOC['byte'] = 'An unsigned 8-bit integer (the same as `uint8`).'
TYPE_DOC['float32'] = 'Single precision float. Literal suffix `f32`.'
TYPE_DOC['float64'] = 'Double precision float (the same as `float`). Literal suffix `f64`.'
types = []
for n in tnames:
    if n not in TYPE_DOC:
        missing.append('type ' + n)
    types.append({'name': n, 'doc': TYPE_DOC.get(n, 'Built-in type.'), 'generic': n in ('list', 'set', 'dict', 'tuple', 'class', 'function')})
data['types'] = types

# ---- dunders: reflection members and hooks -----------------------------------------------------------------
refl = src('reflection.cpp')
rm = re.search(r'names = \{(.*?)\};', refl, re.S)
reflection = re.findall(r'"(__\w+__)"', rm.group(1))
if '__super__' not in reflection:
    reflection.append('__super__')
objs = src('objects.cpp')
hm = re.search(r'names\[\] = \{(.*?)\};', objs[objs.index('magic_methods_to_string'):], re.S)
hooks = [h for h in re.findall(r'"(__\w+__)"', hm.group(1)) if h not in reflection]
REFL_DOC = {
    '__var_names__': 'Names of the variables (fields) of the object or class, as a const list.',
    '__ordered_var_names__': 'Names of the variables in declaration order.',
    '__ordered_var_pairs__': 'Pairs (name, value) in declaration order.',
    '__var_values__': 'Values of the variables.', '__var_pairs__': 'Pairs (name, value) of the variables.',
    '__var_reverse_pairs__': 'Pairs (value, name) of the variables.', '__var_count__': 'Number of variables.',
    '__variable_names__': 'Variable names grouped by access level.', '__variable_pairs__': 'Variable pairs grouped by access level.',
    '__function_names__': 'Method names grouped by access level.', '__function_count__': 'Number of methods.',
    '__all_names__': 'Names of all variables and methods.', '__all_count__': 'Number of variables and methods.',
    '__parents__': 'The direct parent classes.', '__mro__': 'The method resolution order: the class and its ancestors.',
    '__class_name__': 'The name of the class, as a string.', '__super__': 'The parent class (lexical: the class where the method is written).',
}
HOOK_DOC = {
    '__construct__': 'Constructor, run by `Class(args)`.', '__destruct__': 'Destructor, run when the last reference goes away (at scope exit).',
    '__copy__': 'Run on every copying binding (`$x`, `let y = x` for values).', '__clone__': 'Make a clone of the object.', '__ref__': 'Run when a reference is taken.',
    '__display__': 'String shown by `print`.', '__inspect__': 'String shown for the object inside a container.',
    '__call__': 'Make the object callable: `obj(args)`.', '__has__': '`x in obj`.', '__lacks__': '`x is not in obj`.',
    '__traverse__': 'Start of iteration in `for x in obj`.', '__advance__': 'Next step of iteration.',
    '__count__': '`length(obj)`.', '__at__': 'Read `obj[i]`.', '__put__': 'Write `obj[i] = v`.',
    '__negative__': 'Unary minus.', '__increment__': '`++`.', '__decrement__': '`--`.', '__invert__': 'Unary `!!` (bitwise not).',
    '__equals__': '`==` (truthiness of the object unless defined).', '__differs__': '`!=`.', '__identical__': '`===`.', '__distinct__': '`!==`.',
    '__less__': '`<`.', '__less_eq__': '`<=`.', '__greater__': '`>`.', '__greater_eq__': '`>=`.',
}
OPS = {'plus': '+', 'minus': '-', 'times': '*', 'divide': '/', 'int_divide': '//', 'power': '**', 'modulo': '%', 'xor': 'xor',
       'nand': 'nand', 'nor': 'nor', 'nxor': 'nxor', 'bit_and': '&&', 'bit_or': '||', 'bit_xor': '^^', 'bit_shl': '<<', 'bit_shr': '>>'}
def hook_doc(h):
    if h in HOOK_DOC:
        return HOOK_DOC[h]
    n = h.strip('_')
    if n.startswith('to_'):
        return f'Conversion: `{n[3:]}(obj)`.'
    r = n.startswith('r_')
    eq = n.endswith('_eq')
    core = n[2:] if r else n[:-3] if eq else n
    if core in OPS:
        return ('Right-hand operator `%s` (the left operand has no hook).' if r else 'Compound assignment `%s=`.' if eq else 'Operator `%s`.') % OPS[core]
    missing.append('hook ' + h)
    return 'Special method hook.'
dun = [{'name': n, 'kind': 'reflection', 'doc': REFL_DOC.get(n, 'Reflection member.')} for n in reflection]
dun += [{'name': n, 'kind': 'hook', 'doc': hook_doc(n)} for n in hooks]
for n in reflection:
    if n not in REFL_DOC:
        missing.append('reflection ' + n)
data['dunders'] = dun

# ---- directives (macros) -----------------------------------------------------------------------------------
dm = re.search(r'bool isDirective\(const string &n\) \{\s*return (.*?);', lexer, re.S)
dirs = re.findall(r'n == "(\w+)"', dm.group(1))
DIR_DOC = {
    'import': '`<<import>> "file.ymm"`: paste the file here, once per program (relative to this file).',
    'if': '`<<if>> condition`: keep the next block only if the condition holds (literals, macros and -D values); close with `<<endif>>`.',
    'elif': '`<<elif>> condition`: another branch of `<<if>>`.', 'else': '`<<else>>`: the last branch of `<<if>>`.', 'endif': 'Close `<<if>>`.',
    'ifdef': '`<<ifdef>> NAME`: keep the next block if NAME is a macro or a -D value; close with `<<endifdef>>`.',
    'ifndef': '`<<ifndef>> NAME`: keep the next block if NAME is not defined.', 'endifdef': 'Close `<<ifdef>>` or `<<ifndef>>`.',
    'engrave': '`<<engrave>> "file" as "name"`: embed the file as the constant `name` (a `const list[byte]`).',
}
dirs.append('replace')
DIR_DOC['replace'] = '`<<replace>> "text" with "other"`: textual macro for the rest of the program.'
for n in dirs:
    if n not in DIR_DOC:
        missing.append('directive ' + n)
data['directives'] = [{'name': n, 'doc': DIR_DOC.get(n, 'Macro directive.')} for n in dirs]

# ---- diagnostic codes ---------------------------------------------------------------------------------------
codes = []
if ymm:
    out = subprocess.run([ymm, 'explain'], capture_output=True, text=True).stdout
    for mt in re.finditer(r'^  ([EWS]\d{4})  ([\w-]+): (.*)$', out, re.M):
        codes.append({'code': mt.group(1), 'name': mt.group(2), 'doc': mt.group(3)})
if codes:
    data['codes'] = codes
elif 'codes' not in data:
    data['codes'] = []

json.dump(data, open(path, 'w'), indent=1, ensure_ascii=False)
open(path, 'a').write('\n')
print(f"keywords {len(kw)}, types {len(types)}, dunders {len(dun)}, directives {len(dirs)}, codes {len(data['codes'])}", file=sys.stderr)
for m in missing:
    print('no doc for', m, file=sys.stderr)
