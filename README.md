# ymm-lsp

Language server for y-- (`.ymm`) over stdio (LSP 3.17, Content-Length framing). C++17, no dependencies at build time
(`third_party/nlohmann/json.hpp` is vendored, MIT, license in `third_party/LICENSE.MIT`).

## What it does

- Diagnostics: runs `ymm -c` on a copy of the buffer in a temp directory (entries of the document's folder are
  symlinked there, so nothing is written to your tree) and maps `error[E0013 NameError]` / `warning[W0001 ...]`
  blocks to LSP diagnostics with code, message and help lines. On type (400 ms debounce) or on save.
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

## Build and test

    cmake -S . -B build && nice cmake --build build -j2
    ctest --test-dir build --output-on-failure      # unit tests + tests/e2e.py
    python3 tests/e2e.py build/ymm-lsp              # needs YMM (or the repo's ymm) and the y-lib-raylib docs
    YMM_LSP=$PWD/build/ymm-lsp nvim --headless -u tests/nvim/init.lua file.ymm

`build/ymm-lsp --version` prints `ymm-lsp 0.1.0`.

## Data it reads

- Built-ins (keywords, built-in functions, built-in modules Math, Os, Time, ...): `data/builtins.json`, generated by
  `scripts/gen_builtins.py <y---lang checkout> > data/builtins.json` and **compiled into the binary** (nothing to install).
- Library descriptions `<Module>.json` (format of `y-lib-raylib/docs/raylib.json`), matched to `import Module`
  case-insensitively, from (the first one found wins): the setting `ymm.libraryPaths`, directories in env
  `YMM_LIB_PATH` (colon separated), the workspace folders and their `build/`, `lib/`, `docs/`, then `~/.yenv/lib`.
- Compiler lookup: setting `ymm.path`, env `YMM`, `ymm` on PATH, `~/.yenv/bin/ymm`, `~/.yenv/bin/y_lang_new`.

## Settings (initializationOptions or workspace/didChangeConfiguration; flat `ymm.path` or nested `{"ymm":{"path":..}}`)

| key | meaning |
| --- | --- |
| `ymm.path` | compiler path |
| `ymm.libraryPaths` | extra library description directories |
| `ymm.diagnostics.onType` | bool, default true; false = diagnostics on open/save only |

## Editors

The editor integrations live elsewhere; all they need is the binary and the settings above.
VS Code: spawn `ymm-lsp` as the server command for language id `ymm`. Neovim: `vim.lsp.start({cmd={'ymm-lsp'}, ...})`
for filetype `ymm` (see `tests/nvim/init.lua`). Emacs (eglot): `(add-to-list 'eglot-server-programs '(ymm-mode "ymm-lsp"))`.

## Limits

Analysis is token based, not a parser: type inference follows initialisers, annotations, loops, calls and returns, not flow; no rename. Full-document sync (incremental changes are accepted too). Imports of `.ymm` files are
not followed for completion.
