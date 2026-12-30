# ymm-lsp

Language server for y-- (`.ymm`) over stdio (LSP 3.17, Content-Length framing). C++17, no dependencies at build time
(`third_party/nlohmann/json.hpp` is vendored, MIT, license in `third_party/LICENSE.MIT`).

## What it does

- Diagnostics: runs `ymm -c` on a copy of the buffer in a temp directory (entries of the document's folder are
  symlinked there, so nothing is written to your tree) and maps `error[E0013 NameError]` / `warning[W0001 ...]`
  blocks to LSP diagnostics with code, message and help lines. On type (400 ms debounce) or on save. The compiler
  is the only source for `#mode=strict` files: its strict checker's `S0001`..`S0041` (types, calls, narrowing, const,
  closure captures, libraries by their signature files) arrive like any other code, and hover shows `ymm explain` for them
  (a built-in one-line table of every `E`, `W` and `S` code is used when no compiler is found). `-D NAME` and `--release`
  can be set (`ymm.defines`, `ymm.release`); `ymm.json` next to the file works as it does for `ymm`.
- Completion: keywords, built-ins, snippets (`define function`, `define class`, `for`, `while`, `if`, `try`, ...),
  names in the file, imported modules, `Module.` members, `Module.Class.` statics/constants, `Module.Enum.` members,
  and `obj.` members when the type is known: `let x = Module.Class(...)`, `let x: Window = ...`, a parameter
  `w: Window`, `for v in list`, a method or function result (also `a.b().`), a local function's `return`, a local
  class (`self.` inside methods too). Fields come from a class doc text "fields a, b". Functions, methods and classes
  are inserted as snippets with their required parameters (`draw_circle(${1:centerX}, ...)`; Tab goes to the next).
- Methods of built-in values (`str`, `list`, `tuple`, `set`, `dict`, `int`, `float`, `range`, `vector`, file) in
  completion, signature help (every overload) and types, with the receiver's element types filled in
  (`g.union(...)` on a `set[tuple[int, int]]` gives a `set[tuple[int, int]]`). The table is generated from the
  language's strict signature rows (`y---lang/src/strict_sigs.cpp`) and `ymm --dump-methods`:
  `python3 scripts/gen_methods.py ../y---lang` writes `data/builtins.json` (then rerun `cmake`).
- New in 0.2 (the language of 2026-12-19, see `y---lang/docs/`):
  - Types: completion after `x:` in a `let` or a parameter list, after `->`, `is`, inside `list[...]` and after `|` offers
    `int float bool str bigint bytes None any`, `int8..int64 uint8..uint64 byte float32`, `list[T] set[T] dict[K, V]
    tuple[A, B] tuple[T, ...] function[(A) -> R] class[T] object()`, the file's classes and enums, library classes (`Module.`
    lists classes and enums only). Hover has a description of each type; inferred types know `3i8`, `1.5f32`, `b"ab"`,
    `T | None`, `function[(int) -> int]` (a call of it gives its result) and fixed-width methods (`wrapping_add`, `checked_add`).
  - Narrowing: `if x is C as v:` makes `v` a variable of the type `C` (members, hover, definition) and `if x is C:` narrows
    `x` inside the block (and-chains); after `as` the binding modes `@`, `$`, `const`, `@const` are offered.
  - Macros: `<<` at the start of a line lists `import if elif else endif ifdef ifndef endifdef engrave replace` (with their
    arguments as a snippet), hover describes them, `import "..."` completes `.ymm` files and installed libraries, `#` offers
    `mode=strict`, `mode=dynamic` and the class sections.
  - Reflection members (`__var_names__`, `__ordered_var_names__`, `__ordered_var_pairs__`, `__var_reverse_pairs__`, `__super__`,
    `__mro__`, `__parents__`, `__function_names__`, ...) after `.` on an object or class, the hooks (`__construct__`, `__plus__`,
    `__to_string__`, ...) after `__`, all with a description on hover.
  - Libraries: a `<Module>.json` description (the kit's output, with `properties`, `"ref": true` parameters and static
    functions) or a `ylib.json` manifest (`signatures` rows), also rows of a `ylib.json` without any other key; the richer file of
    a folder wins. Object fields show with their types, `@x` parameters as `@x`, and the editor's argument check leaves
    reference parameters alone. Libraries written in y-- (`~/.yenv/lib/ymm/<name>.ymm` or `<name>/<name>.ymm`): `import "x.ymm"`
    completion, go to definition (also of the names `import f from "x.ymm"` brings in), completion and signature help of them.
  - Strict files get no argument errors from the editor (the compiler's checker does that, with the same rules); in dynamic
    files a call inside `try: {...}` is not flagged, fixed-width ints count as ints, `@int` annotations and enum parameters
    are understood.
- New in 0.3 (the language of 2026-12-22):
  - Modules: a file with `#module [name]` is imported and never run; the compiler gives it no "missing main" error. `#` offers
    `module`, `constraint`, `mode=...` and the sections; hover describes `#module` and `#constraint`. Names after a top-level
    `#private:` line are left out of completion, signature help and go to definition for `import a from "m.ymm"` /
    `import * from "m.ymm"`; top-level `#public:` / `#private:` sections fold to the next tag or the end of the file.
  - Keywords `spawn`, `select`, `extern` (and docs for `has`, `when`, `after`), types `stack_array span bitset ordered_map ptr owned_str
    callback c_char..c_double Task Thread Channel Mutex RwLock Atomic`.
  - Library data: Process (+ Child), Hash, Encoding, Csv, Json, Itertools, Ffi, Collections (Deque, DefaultDict, OrderedMap,
    CappedList, BitSet, FixedArray), Time (Date, DateTime, TimeDelta, `datetime_*`), Random.Generator, the new Os / Regex / System /
    Math functions and `System.stdin/stdout/stderr`. `scripts/gen_modules2.py` writes them from the strict signature rows and
    `src/stdymm/*.ymm` (parameters of the rows are named `arg1`, `arg2`: the rows carry no names). The Socket library 0.2.0 is a
    normal `socket.json` description found through the library paths.
  - Diagnostics: every code up to E0076, W0049 and S0072 comes from `ymm -c` as before (the hover table has all 197 codes).
- Semantic tokens: modules (`namespace`), classes, enums, enum members, functions, methods, properties, parameters
  and variables, with `defaultLibrary` on library names, so editors color `Raylib.Window(...)` and `win.draw_circle`.
- Formatting (whole document and range): indentation by `{ ( [` nesting, lines under `#public:` / `#private:` /
  `#protected:` one level deeper, trailing whitespace, runs of blank lines, a space after commas (wider gaps kept),
  final newline. Only whitespace changes; strings and comments are left alone. Settings come from the `"format"`
  object of the nearest `ymm.json` at or above the file, else from the editor's tab size:

  ```json
  "format": { "indent_size": 4, "use_tabs": false, "max_blank_lines": 2, "trim_trailing_whitespace": true,
              "insert_final_newline": true, "space_after_comma": true, "indent_sections": true,
              "type_parens": "add", "space_before_colon": false, "space_before_brace": true,
              "break_one_line_blocks": true, "max_line_length": 100 }
  ```

  The last five are off unless set (code stays as written):
  - `type_parens`: `"add"` writes `x: int()` / `-> None()` / `list()[int]`, `"remove"` drops empty parentheses
    (`x: int() ` -> `x: int`); a default such as `int(3)` stays.
  - `space_before_colon`: the colon of a block (`if a: {`, `define function f(): {`) and of a type (`x: int`); dict
    entries, slices and `#public:` are left alone.
  - `space_before_brace`: between a block's colon and its `{`.
  - `break_one_line_blocks`: `if a: { b }` becomes three lines.
  - `max_line_length` (0 = none): a longer line is wrapped at the commas of its outermost bracket (one element per
    line, the bracket's closer on its own line), else its one-line block is opened.
- Folding ranges: blocks and brackets over several lines, block comments, runs of `~` comments, imports.
- Inlay hints: every type a variable holds in its scope after `let name` (`: function(a: int, @b) -> int` for a function or lambda, `: int | bool` when it is assigned
  something else later, `: NoType` when nothing is known), `-> T` after a function without a declared return type
  (`-> None` without `return value`, `-> self` for `__construct__`), and the inferred type after `for name` (`: Window`, `: list[list[int]]`, `: set[int]`, `: dict[str, float]`, `: tuple[int, str]`, `: vector`, also `let self.x`) and parameter names
  before call arguments (`radius:`, `@win:`, `@const color:` with the parameter's `@`/`$`/`const`; for `range` the overload by argument count: `range(end)`, `range(start, end)`, `range(start, end, step)`), left out where the argument is the parameter's name or a one-parameter built-in.
- Hover (library items, built-ins, local definitions, diagnostic codes via `ymm explain`), signature help,
  go to definition (also `import "file.ymm"` and top-level names in other workspace files), find references /
  document highlight (by name, within the file), document symbols, workspace symbols (open + workspace `.ymm` files).
- Argument checks (errors, source `ymm-lsp`) that the compiler does not make yet: the number of arguments and
  their types in calls of library functions and methods, constructors, and functions defined in the file
  (overloads: one definition must fit). Only certain types count: literals, annotations, declared return types,
  constructors, library signatures, variables whose every assignment has the same type, and arithmetic on those.
  Unknown types are never reported.
- Without a compiler everything but compiler diagnostics works; one `window/showMessage` warning is sent.

- New in 0.4 (the language of 2026-12-24):
  - `weak` / `acyclic` fields: hover on the modifier (only in `let weak self.x`, `let acyclic obj.x`; `let weak = 3` is a name), completion
    offers them after `let` inside a class. Quick fixes (`textDocument/codeAction`): W0050 reference-cycle gives "Make field `f` weak" and
    "Mark field `f` acyclic" (from the compiler's help lines), a `weak` field with a wrong type (E0008 / S0073) gives "Remove `weak`" and
    "Make the type `T | None`". W0050 is a native-build lint: for strict files with classes the server also runs `ymm --emit-cpp` (the C++ is
    discarded) and keeps only that warning.
  - Every suggestion of the compiler (`= suggestion:` plus the rewritten line, e.g. W0051 `f(a = 1)` -> `f(%a = 1)`, W0044 `const`) is a quick fix.
  - Named arguments `f(%name = value)`: completion lists `%name` for the parameters not given yet, after a typed `%` (insert `name = `) and at the start of
    an argument (insert `%name = `, sorted last); works for your own functions and methods, library functions, built-in functions and built-in methods
    (`"a,b".replace(%old = ...)`). Signature help shows names, types and defaults (`box(w, h = 2, depth: int = 3)`), every overload of a built-in,
    and the active parameter follows a `%name` or, after named arguments, the next parameter nobody gave. `%` in `a %b` is a modulo and offers nothing.
    The editor's argument check leaves calls with `%name` to the compiler.
  - Built-ins from the language's signature rows: `scripts/gen_methods.py` now also writes every global function (`eprint`, `eprintln`, `round`, `abs`,
    `sorted`, ...) with parameter names, types and defaults, and method rows keep their names (`mutate: bool? = true`; `modify_original` is now `mutate`).
    A library row with names (`@L.f(a: int, b: str = "x")`) keeps them; rows with types only still get `arg1`, `arg2`.
  - Codes: the hover table is regenerated (200 codes, W0050, W0051, S0073 included).
## Build and test

    cmake -S . -B build && nice cmake --build build -j2
    ctest --test-dir build --output-on-failure      # unit tests + tests/e2e.py
    python3 tests/e2e.py build/ymm-lsp              # needs YMM (or the repo's ymm) and the y-lib-raylib docs
    YMM_LSP=$PWD/build/ymm-lsp nvim --headless -u tests/nvim/init.lua file.ymm

Windows (Visual Studio 2022 or later, cl): `cmake -S . -B build && cmake --build build --config Release`, then
`ctest --test-dir build -C Release --output-on-failure` (YMM = path of ymm.exe; RAYLIB_DOCS = folder of raylib.json, else e2e is skipped).
The server runs `ymm.exe` with a time limit (job object). What lies next to the edited file is linked into the temporary folder: files by hard links
(on another drive: copies of files up to 1 MiB), folders by junctions. Neither needs Developer Mode.
Non-ASCII paths need Windows 10 1903 or later (the executable's manifest sets the UTF-8 code page).

`build/ymm-lsp --version` prints `ymm-lsp 0.3.0`.

## Data it reads

- Built-ins (keywords, types, built-in functions and modules, methods of built-in values, reflection members and hooks, macros,
  diagnostic codes): `data/builtins.json`, **compiled into the binary** (nothing to install). Generated from the language checkout,
  not copied by hand: `scripts/regen.sh [path/to/y---lang]` runs `gen_builtins.py` (modules from `Documentations/LibDoc`),
  `gen_methods.py` (`src/strict_sigs.cpp` and `ymm --dump-methods`) and `gen_lang.py` (keywords from `src/lexer.cpp`, types from
  `src/parser.cpp`, hooks and reflection names from `src/objects.cpp` and `src/reflection.cpp`, macros from the lexer, codes from
  `ymm explain`; only the one-line descriptions are written in the script, and a name without one is listed). Then rerun `cmake`.
- Library descriptions `<Module>.json` (what the library kit writes, format in `y---lang/docs/libraries.md`) and `ylib.json`
  manifests, matched to `import Module` case-insensitively, from (the first folder that has the module wins): the setting
  `ymm.libraryPaths`, directories in env `YMM_LIB_PATH` (colon separated), the folders of the open files and the workspace
  folders with their `build/`, `lib/`, `docs/` (the checker's `./` and `build/`), then `~/.yenv/lib`. The `ymm` subfolder of each
  of these holds libraries written in y-- (`~/.yenv/lib/ymm`).
- Compiler lookup: setting `ymm.path`, env `YMM`, `ymm` on PATH, `~/.yenv/bin/ymm`, `~/.yenv/bin/y_lang_new`.

## Settings (initializationOptions or workspace/didChangeConfiguration; flat `ymm.path` or nested `{"ymm":{"path":..}}`)

| key | meaning |
| --- | --- |
| `ymm.path` | compiler path |
| `ymm.libraryPaths` | extra library description directories |
| `ymm.diagnostics.onType` | bool, default true; false = diagnostics on open/save only |
| `ymm.defines` | array of `"NAME"` / `"NAME=value"`, passed as `-D` (`<<if>>`, `<<ifdef>>`) |
| `ymm.release` | bool, default false; true passes `--release` (warnings are errors) |

## Editors

The editor integrations live elsewhere; all they need is the binary and the settings above.
VS Code: spawn `ymm-lsp` as the server command for language id `ymm`. Neovim: `vim.lsp.start({cmd={'ymm-lsp'}, ...})`
for filetype `ymm` (see `tests/nvim/init.lua`). Emacs (eglot): `(add-to-list 'eglot-server-programs '(ymm-mode "ymm-lsp"))`.

## Limits

Analysis is token based, not a parser: type inference follows initialisers, annotations, loops, calls and returns, not flow;
narrowing is read from `if x is T` headers and `as` bindings (no `or`/`not`, no flow after the block); no rename. Full-document sync
(incremental changes are accepted too). Imports of `.ymm` files give names, signatures and definitions, not types of their results.
Closure capture lists `<<a, @b>>` and `skip` get no special help. `import "m.ymm"` (namespace form) gives no `m.` member completion, only the named imports do. Generic instances `m.Stack[int]`, `has` constraints and `select` arms are not analysed (the compiler reports them).

- New in the language of 2026-12-27 (type names, docs/generics.md "Version 7"; the version number is not bumped):
  - `define type Name[P] = ...` (top level, one line): document symbols (kind Interface), go to definition and hover (own file, and names
    that `import Size from "m.ymm"` brings in), completion in a type position (own names, imported names, `Types` names, `Types.` lists them),
    semantic token `type`, snippet `define type`. `[T: not int]` and the rest of the text are left to the compiler.
  - The module `Types` (Integral, Floating, Number, Signed, Unsigned, FixedWidth, Scalar, Hashable, Ordered, Iterable, Collection): `scripts/gen_modules2.py`
    reads `src/stdymm/types.ymm` into the module's `types` list; hover shows the definition.
  - The editor's argument check (dynamic files) takes a parameter typed with a type name as "any" (it used to report `must be Num, not float`).
  - W0052, W0053 and W0054 are in the hover table; the compiler's `= suggestion:` of W0054 (`#constraint` -> `define type`) is a quick fix.
  - Limits: names written below their use or inside `m.Name` (namespace import) get no hover; the right side of a type name is not expanded (no
    type-based completion on a variable typed `Num`).
