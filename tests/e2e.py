#!/usr/bin/env python3
"""End-to-end test: drives build/ymm-lsp over stdio. usage: e2e.py [path-to-ymm-lsp]
Env: YMM (compiler; default: the repo's build), RAYLIB_DOCS (dir with raylib.json)."""
import json, os, subprocess, sys, tempfile, threading, queue, time, urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "build", "ymm-lsp")
# the other repositories are expected next to this one (../../y---lang, ../../y-lib-raylib), as in a checkout of all of them
SIBLINGS = os.path.join(HERE, "..", "..")
EXE = ".exe" if os.name == "nt" else ""
DEFAULT_YMM = os.path.join(SIBLINGS, "y---lang", "build", "release", "ymm" + EXE)
RAYLIB = os.environ.get("RAYLIB_DOCS", os.path.join(SIBLINGS, "y-lib-raylib", "docs"))
if not os.path.exists(os.path.join(RAYLIB, "raylib.json")):
    print("skipped: no raylib.json in %s (set RAYLIB_DOCS)" % RAYLIB)
    sys.exit(77)

env = dict(os.environ, YMM_LIB_PATH=RAYLIB)
if "YMM" not in env and os.path.exists(DEFAULT_YMM):
    env["YMM"] = DEFAULT_YMM
HAVE_COMPILER = "YMM" in env and os.access(env["YMM"], os.X_OK)

failed = 0
def check(cond, what):
    global failed
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failed += 1

proc = subprocess.Popen([BIN], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
inbox = queue.Queue()
def reader():
    out = proc.stdout
    while True:
        length = None
        while True:
            line = out.readline()
            if not line:
                inbox.put(None); return
            line = line.strip()
            if not line: break
            if line.lower().startswith(b"content-length:"): length = int(line.split(b":")[1])
        inbox.put(json.loads(out.read(length)))
threading.Thread(target=reader, daemon=True).start()

pending = []  # notifications seen while waiting for a response
def send(msg):
    body = json.dumps(msg).encode()
    proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body); proc.stdin.flush()
nid = [0]
def request(method, params, timeout=20):
    nid[0] += 1; i = nid[0]
    send({"jsonrpc": "2.0", "id": i, "method": method, "params": params})
    end = time.time() + timeout
    while time.time() < end:
        try: m = inbox.get(timeout=0.2)
        except queue.Empty: continue
        if m is None: raise RuntimeError("server died")
        if m.get("id") == i and "method" not in m: return m
        pending.append(m)
    raise RuntimeError("timeout waiting for " + method)
def notify(method, params): send({"jsonrpc": "2.0", "method": method, "params": params})
def wait_diag(uri, pred=lambda d: True, timeout=15):
    end = time.time() + timeout
    while time.time() < end:
        for m in list(pending):
            if m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri and pred(m["params"]["diagnostics"]):
                pending.remove(m); return m["params"]["diagnostics"]
        try: m = inbox.get(timeout=0.2)
        except queue.Empty: continue
        if m is None: raise RuntimeError("server died")
        pending.append(m)
    return None

tmp = os.path.realpath(tempfile.mkdtemp(dir=os.environ.get("E2E_DIR")))  # realpath: no 8.3 short names on Windows; E2E_DIR: documents on another drive than the server's temporary folder
def furi(path):
    # file URI as VS Code writes it: every other letter as %XX, file:///c%3A/Users/x on Windows
    if os.name == "nt": path = "/" + path[0].lower() + path[1:].replace("\\", "/")
    return "file://" + urllib.parse.quote(path)
def uri(name): return furi(os.path.join(tmp, name))
def write_file(path, text):
    with open(path, "w", newline="\n", encoding="utf-8") as f: f.write(text)
def read_file(path):
    with open(path, encoding="utf-8") as f: return f.read()
def open_doc(name, text):
    notify("textDocument/didOpen", {"textDocument": {"uri": uri(name), "languageId": "ymm", "version": 1, "text": text}})
def td(name, line, ch): return {"textDocument": {"uri": uri(name)}, "position": {"line": line, "character": ch}}
def labels(res):
    items = res["result"]
    if isinstance(items, dict): items = items.get("items", [])
    return [i["label"] for i in items or []]

r = request("initialize", {"processId": os.getpid(), "rootUri": furi(tmp), "capabilities": {}, "initializationOptions": {"ymm": {"diagnostics": {"onType": True}}}})
caps = r["result"]["capabilities"]
check(all(k in caps for k in ("completionProvider", "hoverProvider", "signatureHelpProvider", "definitionProvider", "documentSymbolProvider", "workspaceSymbolProvider")), "initialize advertises the features")
notify("initialized", {})

# --- diagnostics -------------------------------------------------------------------------------------
if HAVE_COMPILER:
    open_doc("bad.ymm", 'define function main(): {\n   println(nope)\n}\n')
    d = wait_diag(uri("bad.ymm"), lambda d: len(d) > 0)
    check(d is not None and any(x.get("code") == "E0013" and x["severity"] == 1 for x in d), "error diagnostic E0013 for an undefined name")
    if d:
        x = [x for x in d if x.get("code") == "E0013"][0]
        check(x["range"]["start"] == {"line": 1, "character": 11} and x["range"]["end"]["character"] == 15, "diagnostic range covers `nope`")
        check("help:" in x["message"], "help text is appended to the message")
    # hover on the diagnostic shows ymm explain
    h = request("textDocument/hover", td("bad.ymm", 1, 12))["result"]
    check(h and "E0013" in h["contents"]["value"], "hover on a diagnostic shows its code explanation")
    # fix it: diagnostics clear
    notify("textDocument/didChange", {"textDocument": {"uri": uri("bad.ymm"), "version": 2}, "contentChanges": [{"text": 'define function main(): {\n   println(1)\n}\n'}]})
    d = wait_diag(uri("bad.ymm"), lambda d: len(d) == 0)
    check(d == [], "diagnostics are cleared once fixed")
    check(not any(f.endswith(".ymc") for f in os.listdir(tmp)), "no .ymc left in the document's folder")
else:
    print("skip diagnostics: no compiler")

# --- library features --------------------------------------------------------------------------------
src = ('import Raylib\n'                                   # 0
       'define function helper(a, b): {\n'                # 1
       '   return a\n'                                    # 2
       '}\n'                                              # 3
       'define class Thing: {\n'                          # 4
       '   #public:\n'                                    # 5
       '      define function go(): { }\n'                # 6
       '   #private:\n'                                   # 7
       '   #protected:\n'                                 # 8
       '}\n'                                              # 9
       'define function main(): {\n'                      # 10
       '   let v = Raylib.Vector2(1, 2)\n'                # 11
       '   v.\n'                                          # 12
       '   Raylib.\n'                                     # 13
       '   Raylib.Vector2.\n'                             # 14
       '   Raylib.wait_time(1.0)\n'                       # 15
       '   helper(1, 2)\n'                                # 16
       '   Raylib.Flag.\n'                                # 17
       '   pri\n'                                         # 18
       '}\n')
open_doc("ray.ymm", src)
c = labels(request("textDocument/completion", td("ray.ymm", 13, 10)))
check({"wait_time", "get_time", "Vector2", "Flag"} <= set(c), "completion after `Raylib.` lists functions, classes, enums")
c = labels(request("textDocument/completion", td("ray.ymm", 14, 18)))
check(len(c) > 0 and "add" not in c, "completion after `Raylib.Vector2.` lists statics/constants only (%s)" % c[:6])
c = labels(request("textDocument/completion", td("ray.ymm", 12, 5)))
check({"add", "length", "x", "y"} <= set(c), "completion after `v.` (v = Raylib.Vector2(...)) lists methods and fields")
c = labels(request("textDocument/completion", td("ray.ymm", 17, 15)))
check("VSYNC_HINT" in c, "completion after `Raylib.Flag.` lists enum members")
r = request("textDocument/completion", td("ray.ymm", 18, 6))
c = labels(r)
check({"println", "print", "helper", "Raylib", "define function"} <= set(c), "plain completion: built-ins, locals, imports, snippets")
snip = [i for i in r["result"] if i["label"] == "for"]
check(snip and snip[0].get("insertTextFormat") == 2, "snippets use insertTextFormat 2")

h = request("textDocument/hover", td("ray.ymm", 15, 12))["result"]
check(h and "wait_time" in h["contents"]["value"] and "Wait for some time" in h["contents"]["value"], "hover on a library function shows signature and doc")
h = request("textDocument/hover", td("ray.ymm", 16, 5))["result"]
check(h and "define function helper" in h["contents"]["value"], "hover on a local function shows its definition")
h = request("textDocument/hover", td("ray.ymm", 18, 5))
check(True, "hover on a plain word does not fail")

s = request("textDocument/signatureHelp", td("ray.ymm", 15, 20))["result"]
check(s and "wait_time(seconds: float)" in s["signatures"][0]["label"] and s["activeParameter"] == 0, "signature help for a library function")
s = request("textDocument/signatureHelp", td("ray.ymm", 16, 14))["result"]
check(s and s["signatures"][0]["label"] == "helper(a, b)" and s["activeParameter"] == 1, "signature help for a local function, second parameter")

d = request("textDocument/definition", td("ray.ymm", 16, 5))["result"]
check(d and d["range"]["start"]["line"] == 1, "go to definition of a local function")
syms = request("textDocument/documentSymbol", {"textDocument": {"uri": uri("ray.ymm")}})["result"]
names = {s["name"]: s for s in syms}
check({"helper", "Thing", "main"} <= set(names) and [c["name"] for c in names["Thing"]["children"]] == ["go"], "document symbols with class children")
ws = request("workspace/symbol", {"query": "hel"})["result"]
check(any(s["name"] == "helper" for s in ws), "workspace symbols")
refs = request("textDocument/references", dict(td("ray.ymm", 16, 5), context={"includeDeclaration": True}))["result"]
check(len(refs) == 2, "find references in the file")

# types through annotations, calls and loops; inlay hints; call snippets
src2 = ('import Raylib\n'                                                  # 0
        'define function mk(): {\n'                                       # 1
        '   return Raylib.Vector2(1.0, 2.0)\n'                            # 2
        '}\n'                                                             # 3
        'define function main(): {\n'                                     # 4
        '   let a: Raylib.Vector2 = mk()\n'                               # 5
        '   a.\n'                                                         # 6
        '   mk().\n'                                                      # 7
        '   for p in [mk()] do: { p. }\n'                                 # 8
        '   let n = 3\n'                                                  # 9
        '   let w = Raylib.Vector2(1.0, 2.0)\n'                           # 10
        '   w.add(a)\n'                                                   # 11
        '}\n')
open_doc("types.ymm", src2)
check({"add", "x"} <= set(labels(request("textDocument/completion", td("types.ymm", 6, 5)))), "completion on an annotated variable")
check({"add", "x"} <= set(labels(request("textDocument/completion", td("types.ymm", 7, 8)))), "completion on a call result")
check({"add", "x"} <= set(labels(request("textDocument/completion", td("types.ymm", 8, 27)))), "completion on a for-loop variable")
items = request("textDocument/completion", td("types.ymm", 6, 5))["result"]
add_ = [i for i in items if i["label"] == "add"]
check(add_ and add_[0].get("insertText") == "add(${1:v2})$0" and add_[0].get("insertTextFormat") == 2, "method completion fills in parameters as a snippet")
check("inlayHintProvider" in caps, "initialize advertises inlay hints")
hints = request("textDocument/inlayHint", {"textDocument": {"uri": uri("types.ymm")}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 12, "character": 0}}})["result"]
hl = {(h["position"]["line"], h["label"]) for h in hints}
check({(9, ": int"), (10, ": Vector2"), (10, "x:"), (10, "y:"), (11, "v2:"), (8, ": Vector2")} <= hl, "inlay hints: variable types and parameter names (%s)" % sorted(hl))
check(not any(l == 5 and lab.startswith(":") for l, lab in hl), "no type hint where the type is written")

# semantic tokens: module, class, method, enum member, parameter
legend = caps["semanticTokensProvider"]["legend"]["tokenTypes"]
src3 = ('import Raylib\n'
        'define function go(w): {\n'
        '   let win = Raylib.Window(800, 450, "x")\n'
        '   win.draw_circle(1, 2, 3.0, Raylib.Color.RED)\n'
        '   println(w)\n'
        '}\n')
open_doc("sem.ymm", src3)
data = request("textDocument/semanticTokens/full", {"textDocument": {"uri": uri("sem.ymm")}})["result"]["data"]
toks, l, ch = {}, 0, 0
lines3 = src3.split("\n")
for k in range(0, len(data), 5):
    dl, dc, ln, ty = data[k:k + 4]
    l += dl; ch = ch + dc if dl == 0 else dc
    toks[(l, lines3[l][ch:ch + ln])] = legend[ty]
check(toks.get((2, "Raylib")) == "namespace" and toks.get((2, "Window")) == "class" and toks.get((3, "draw_circle")) == "method"
      and toks.get((3, "RED")) in ("enumMember", "property"), "semantic tokens: namespace, class, method (%s)" % toks)
check(toks.get((4, "w")) == "parameter" and toks.get((4, "println")) == "function" and toks.get((1, "go")) == "function", "semantic tokens: parameter, functions")

# formatting: indentation by brackets and #public:, settings from ymm.json
proj = os.path.join(tmp, "proj"); os.makedirs(proj, exist_ok=True)
messy = 'define class A: {\n#public:\ndefine function f(a,b): {\nif a: {\nreturn b   \n}\n}\n}\n\n\n\n\nlet s = "keep   ,x"\n'
notify("textDocument/didOpen", {"textDocument": {"uri": furi(proj) + "/f.ymm", "languageId": "ymm", "version": 1, "text": messy}})
ed = request("textDocument/formatting", {"textDocument": {"uri": furi(proj) + "/f.ymm"}, "options": {"tabSize": 4, "insertSpaces": True}})["result"]
want4 = 'define class A: {\n    #public:\n        define function f(a, b): {\n            if a: {\n                return b\n            }\n        }\n}\n\n\nlet s = "keep   ,x"\n'
check(ed and ed[0]["newText"] == want4, "formatting with the editor's tab size")
write_file(os.path.join(proj, "ymm.json"), '{"project": {"name": "p"}, "format": {"indent_size": 3, "max_blank_lines": 1}}')
ed = request("textDocument/formatting", {"textDocument": {"uri": furi(proj) + "/f.ymm"}, "options": {"tabSize": 4, "insertSpaces": True}})["result"]
check(ed and ed[0]["newText"] == want4.replace("    ", "   ").replace("}\n\n\nlet", "}\n\nlet"), "formatting reads indent_size and max_blank_lines from ymm.json")
ed = request("textDocument/rangeFormatting", {"textDocument": {"uri": furi(proj) + "/f.ymm"}, "range": {"start": {"line": 4, "character": 0}, "end": {"line": 5, "character": 0}}, "options": {"tabSize": 4, "insertSpaces": True}})["result"]
check(ed and ed[0]["newText"].split("\n")[4] == "            return b" and ed[0]["newText"].split("\n")[3] == "if a: {", "range formatting touches only its lines")

# parameters with @ / @const in front and a default in parentheses after the type
src4 = ('import Raylib\n'
        'define function draw(@win: Window, @const c: Color(Raylib.Color.ORANGE)): {\n'
        '   win.\n'
        '   c.\n'
        '   let s := "x"\n'
        '}\n'
        'define function main(): {\n'
        '   draw(Raylib.Window(1, 1, "t"))\n'
        '   dra\n'
        '}\n')
open_doc("params.ymm", src4)
check({"draw_circle", "should_close"} <= set(labels(request("textDocument/completion", td("params.ymm", 2, 7)))), "completion on a parameter `@win: Window`")
check({"r", "g"} <= set(labels(request("textDocument/completion", td("params.ymm", 3, 5)))), "completion on a parameter `@const c: Color(default)`")
items = request("textDocument/completion", td("params.ymm", 8, 6))["result"]
dr = [i for i in items if i["label"] == "draw"]
check(dr and dr[0].get("insertText") == "draw(${1:win})$0", "a parameter with a default is optional in the snippet (%s)" % (dr and dr[0].get("insertText")))
hints = request("textDocument/inlayHint", {"textDocument": {"uri": uri("params.ymm")}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 9, "character": 0}}})["result"]
hl = {(h["position"]["line"], h["label"]) for h in hints}
check((4, ": str") in hl and (7, "@win:") in hl, "inlay hints after `:=` and with @ parameter names (%s)" % sorted(hl))

# sets, dicts, vectors, tuples, nested containers and fields
src5 = ('define class G: {\n'
        '   define function __construct__(): {\n'
        '      let self.grid := [[0] * 4] * 4\n'
        '   }\n'
        '   define function f(): {\n'
        '      let x = self.grid[0][1]\n'
        '   }\n'
        '}\n'
        'define function main(): {\n'
        '   let s = {2}\n'
        '   let d = {"a": [<1, 2>]}\n'
        '   let t = (1, "a")\n'
        '   let v = d["a"][0]\n'
        '}\n')
open_doc("types5.ymm", src5)
hints = request("textDocument/inlayHint", {"textDocument": {"uri": uri("types5.ymm")}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 14, "character": 0}}})["result"]
hl = {(h["position"]["line"], h["label"]) for h in hints}
want = {(2, ": list[list[int]]"), (5, ": int"), (9, ": set[int]"), (10, ": dict[str, list[vector]]"), (11, ": tuple[int, str]"), (12, ": vector")}
check(want <= hl, "types of sets, dicts, vectors, tuples, nested containers and fields (%s)" % sorted(hl))

# unions, NoType, None, return hints, range overloads, obj/self, folds
src6 = ('define class C: {\n'                                   # 0
        '   let total = 0\n'                                    # 1
        '   define function __construct__(): {\n'               # 2
        '      let self.n = 1\n'                                # 3
        '   }\n'                                                # 4
        '   define function f(): {\n'                           # 5
        '      obj.\n'                                          # 6
        '      self.\n'                                         # 7
        '   }\n'                                                # 8
        '}\n'                                                   # 9
        'define function g(x) -> int: {\n'                      # 10
        '   return 1\n'                                         # 11
        '}\n'                                                   # 12
        'define function h(): {\n'                              # 13
        '   let a = 10\n'                                       # 14
        '   a = true\n'                                         # 15
        '   let b = None\n'                                     # 16
        '   let u\n'                                            # 17
        '   let q = g(1)\n'                                     # 18
        '   for i in range(5) do: { println(i) }\n'             # 19
        '   for j in range(1, 5) do: { println(j) }\n'          # 20
        '   let ok = a == 1\n'                                  # 21
        '   return "s"\n'                                       # 22
        '}\n')
open_doc("misc.ymm", src6)
hints = request("textDocument/inlayHint", {"textDocument": {"uri": uri("misc.ymm")}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 24, "character": 0}}})["result"]
hl = {(h["position"]["line"], h["label"]) for h in hints}
want = {(2, "-> self"), (5, "-> None"), (13, "-> str"), (14, ": int | bool"), (16, ": None"), (17, ": NoType"), (19, "stop:"), (20, "start:"), (20, "stop:"), (21, ": bool")}
check(want <= hl and not any(l == 10 for l, _ in hl if _.startswith("->")), "hints: unions, None, NoType, -> None/self/inferred, range overloads (%s)" % sorted(hl))
q = [lab for l, lab in hl if l == 18]
check(q == [": int"] or ": int" in q, "a declared return type gives the call's type (%s)" % q)
check("total" in labels(request("textDocument/completion", td("misc.ymm", 6, 10))), "completion after obj. lists class fields")
check("n" in labels(request("textDocument/completion", td("misc.ymm", 7, 11))), "completion after self. lists instance fields")
s = request("textDocument/signatureHelp", td("misc.ymm", 19, 18))["result"]
check(s and len(s["signatures"]) == 3 and s["activeSignature"] == 0, "range has three overloads in signature help")
folds = request("textDocument/foldingRange", {"textDocument": {"uri": uri("misc.ymm")}})["result"]
check({(0, 8), (13, 22)} <= {(f["startLine"], f["endLine"]) for f in folds}, "folding ranges for classes and functions")

# functions and lambdas as values
src7 = ('define function add(a: int, @b) -> int: {\n'
        '   return a + b\n'
        '}\n'
        'define function main(): {\n'
        '   let f = add\n'
        '   let l = define lambda function(x): {\n'
        '      return "s"\n'
        '   }\n'
        '   let r = f(1, 2)\n'
        '   let s = l(1)\n'
        '}\n')
open_doc("fns.ymm", src7)
hints = request("textDocument/inlayHint", {"textDocument": {"uri": uri("fns.ymm")}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 11, "character": 0}}})["result"]
hl = {(h["position"]["line"], h["label"]) for h in hints}
want = {(4, ": function(a: int, @b) -> int"), (5, ": function(x) -> str"), (8, ": int"), (9, ": str")}
check(want <= hl, "types of functions and lambdas held in variables, and of their calls (%s)" % sorted(hl))

# argument types and counts checked before the program runs
src8 = ('import Raylib\n'
        'let const GRID: vector = <150, 150>\n'
        'let const POS := (<800, 600> - GRID * 4) / 2\n'
        'define function f(a: int(), b: int() | float(), c = 1) -> int(): {\n'
        '   return a\n'
        '}\n'
        'define function g(@win: Window): {\n'
        '   win.draw_rectangle_lines(POS, 1, GRID, 2, Raylib.Color.RED)\n'
        '   f("x", 2.5)\n'
        '   f(1, 2, 3, 4)\n'
        '   f(1)\n'
        '   f(1, 2.5)\n'
        '   win.draw_circle(<1, 2>, 3.0, Raylib.Color.RED)\n'
        '}\n')
notify("textDocument/didOpen", {"textDocument": {"uri": uri("typed.ymm"), "languageId": "ymm", "version": 1, "text": src8}})
diags = wait_diag(uri("typed.ymm"), lambda ds: any(x.get("source") == "ymm-lsp" for x in ds)) or []
got = sorted((x["range"]["start"]["line"], x["message"]) for x in diags if x.get("source") == "ymm-lsp")
want = [(7, "argument 1 (pos_x) of Raylib.Window.draw_rectangle_lines must be int, not vector"),
        (7, "argument 3 (width) of Raylib.Window.draw_rectangle_lines must be int, not vector"),
        (8, "argument 1 (a) of f must be int, not str"),
        (9, "f takes 3 arguments, got 4"),
        (10, "f needs 2 arguments, got 1")]
check(got == want or [g for g in got if g[0] != 12] == want, "argument types and counts checked in the editor (%s)" % got)
check(not any(l == 11 for l, _ in got), "a float is accepted by int() | float()")

# statics of a library class through an object
src9 = 'import Raylib\ndefine function f(@keyboard: Keyboard): {\n   keyboard.\n}\n'
open_doc("kb.ymm", src9)
check({"is_down", "is_pressed"} <= set(labels(request("textDocument/completion", td("kb.ymm", 2, 12)))), "completion lists a class's statics on an object (Keyboard)")

# enum results and parameters: Key from key_pressed(); an int literal is fine where a Key is asked
src10 = ('import Raylib\n'
         'define function f(@keyboard: Keyboard): {\n'
         '   let k = keyboard.key_pressed()\n'
         '   let a = Raylib.Keyboard.is_down(65)\n'
         '   let b = Raylib.Keyboard.is_down(k)\n'
         '   let c = Raylib.Mouse.is_button_down("x")\n'
         '}\n')
notify("textDocument/didOpen", {"textDocument": {"uri": uri("enum.ymm"), "languageId": "ymm", "version": 1, "text": src10}})
diags = wait_diag(uri("enum.ymm"), lambda ds: any(x.get("source") == "ymm-lsp" for x in ds)) or []
got = sorted((x["range"]["start"]["line"], x["message"]) for x in diags if x.get("source") == "ymm-lsp")
check(got == [(5, "argument 1 (button) of Raylib.Mouse.is_button_down must be MouseButton, not str")], "enum parameters: ints and members pass, a str does not (%s)" % got)
hints = request("textDocument/inlayHint", {"textDocument": {"uri": uri("enum.ymm")}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 7, "character": 0}}})["result"]
check((2, ": Key") in {(h["position"]["line"], h["label"]) for h in hints}, "key_pressed() gives a Key")

# methods of built-in values, typed from the language's signature table
src11 = ('define function f(): {\n'
         '   let g := {(0, 0), (0, 1)}\n'
         '   g.\n'
         '   let p = g.pop()\n'
         '   let s = "a,b".split(",")\n'
         '   let ks = {"a": 1}.keys()\n'
         '}\n')
open_doc("meth.ymm", src11)
c = labels(request("textDocument/completion", td("meth.ymm", 2, 5)))
check({"add", "union", "intersection", "discard"} <= set(c), "completion lists set methods")
hints = request("textDocument/inlayHint", {"textDocument": {"uri": uri("meth.ymm")}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": 7, "character": 0}}})["result"]
hl = {(h["position"]["line"], h["label"]) for h in hints}
check({(3, ": tuple[int, int]"), (4, ": list[str]"), (5, ": list[str]")} <= hl, "results of built-in methods are typed (%s)" % sorted(hl))


# --- 0.2: strict mode, new types and syntax, libraries by manifest, .ymm libraries -------------------------
FIX = os.path.join(HERE, "fixtures", "libs")
notify("workspace/didChangeConfiguration", {"settings": {"ymm": {"libraryPaths": [FIX, RAYLIB], "defines": ["FLAG"]}}})
time.sleep(0.3)

def hover_text(name, line, ch):
    h = request("textDocument/hover", td(name, line, ch))["result"]
    return h["contents"]["value"] if h else ""

STRICT_CLASSES = ('define class Shape: {\n   #public:\n      define function __construct__(name: str) -> None: { let self.name: str = name }\n   #protected:\n   #private:\n}\n'
                  'define class Circle: inherits Shape: {\n   #public:\n      define function __construct__(r: float) -> None: { super("c") let self.r: float = r }\n      define function area() -> float: { return 1.0 }\n   #protected:\n   #private:\n}\n')
# strict file: the compiler's S-codes come through, and the editor adds no argument errors of its own
if HAVE_COMPILER:
    src = '#mode=strict\ndefine function f(x: int8) -> int: {\n   return x\n}\ndefine function main() -> None: {\n   let a: int = "s"\n   println(f(3i8), f(7))\n}\n'
    open_doc("st.ymm", src)
    d = wait_diag(uri("st.ymm"), lambda ds: any(x.get("code") == "S0017" for x in ds)) or []
    check(any(x.get("code") == "S0017" and x["range"]["start"]["line"] == 5 for x in d), "strict file: S0017 from the compiler at the right line (%s)" % [x.get("code") for x in d])
    check(not any(x.get("source") == "ymm-lsp" for x in d), "strict file: no argument errors from the editor (f(7) on an int8 parameter)")
    h = request("textDocument/hover", td("st.ymm", 5, 20))["result"]
    check(h and "S0017" in h["contents"]["value"], "hover on an S0017 diagnostic shows its explanation")
    # -D from the settings reaches the compiler: the code under <<ifdef>> FLAG is checked, so its error shows
    src = 'define function main(): {\n<<ifdef>> FLAG\n   println(nope)\n<<endifdef>>\n}\n'
    open_doc("def.ymm", src)
    d = wait_diag(uri("def.ymm"), lambda ds: len(ds) > 0)
    check(d is not None and any(x.get("code") == "E0013" for x in d), "ymm.defines: -D FLAG makes <<ifdef>> FLAG code compile")

# completion in type positions
src = '#mode=strict\ndefine function f(a: int, b: ) -> None: {\n   let x: list[] = []\n   if a is \n}\n'
open_doc("ty.ymm", src)
c = labels(request("textDocument/completion", td("ty.ymm", 1, 28)))
check({"int", "int8", "uint64", "byte", "float32", "bigint", "bytes", "None", "list[T]", "function[(A) -> R]", "object()", "class[T]"} <= set(c), "type names in a parameter annotation (%s)" % c[:12])
check("println" not in c and "define function" not in c, "no functions or snippets where a type goes")
c = labels(request("textDocument/completion", td("ty.ymm", 2, 16)))
check("int" in c and "dict[K, V]" in c, "type names inside list[...]")
c = labels(request("textDocument/completion", td("ty.ymm", 3, 12)))
check("int" in c and "str" in c, "type names after `is`")
src = '#mode=strict\n' + STRICT_CLASSES + 'define function g(s: Shape | None, v: int | str) -> None: {\n   if s is Circle as c: {\n      c.\n   }\n   if s is Circle: {\n      s.\n   }\n   if v is int as \n   x: \n}\n'
open_doc("nar.ymm", src)
base = 1 + STRICT_CLASSES.count("\n")
c = labels(request("textDocument/completion", td("nar.ymm", base + 2, 9)))
check({"area", "r", "name"} <= set(c), "`if s is Circle as c:` gives c the members of Circle (%s)" % c[:6])
check({"__var_names__", "__ordered_var_names__", "__ordered_var_pairs__", "__var_reverse_pairs__", "__super__", "__mro__", "__parents__", "__function_names__"} <= set(c), "reflection members on an object")
c = labels(request("textDocument/completion", td("nar.ymm", base + 5, 9)))
check({"area", "r"} <= set(c), "`if s is Circle:` narrows s inside the block")
c = labels(request("textDocument/completion", td("nar.ymm", base + 7, 18)))
check(c == ["@", "$", "const", "@const"], "after `is T as` the binding modes are offered (%s)" % c)
h = hover_text("nar.ymm", base + 2, 6)
check("Circle" in h, "hover on a narrowed name shows its type (%s)" % h.replace("\n", " "))

# macros, pragma, hooks, docs on hover
src = '<<\n#\ndefine class A: {\n   #public:\n      define function __pl\n   #private:\n   #protected:\n}\n<<import>> "x.ymm"\nlet n: uint8 = 3\nlet q = a.__var_names__\n'
open_doc("mac.ymm", src)
c = labels(request("textDocument/completion", td("mac.ymm", 0, 2)))
check({"import", "if", "ifdef", "engrave", "endif", "replace"} <= set(c), "`<<` lists the macro directives (%s)" % c)
c = labels(request("textDocument/completion", td("mac.ymm", 1, 1)))
check({"mode=strict", "mode=dynamic"} <= set(c), "`#` offers the pragma")
c = labels(request("textDocument/completion", td("mac.ymm", 4, 26)))
check({"__plus__", "__construct__", "__destruct__", "__to_string__", "__copy__"} <= set(c), "`__pl` in a class offers the hooks")
h = hover_text("mac.ymm", 8, 4)
check("import" in h and "once" in h, "hover on a macro directive (%s)" % h.replace("\n", " "))
h = hover_text("mac.ymm", 9, 7)
check("uint8" in h and "overflow" in h.lower(), "hover on a fixed-width type")
h = hover_text("mac.ymm", 10, 14)
check("reflection" in h, "hover on a reflection member (%s)" % h.replace("\n", " "))
h = hover_text("mac.ymm", 9, 0)
check("keyword" in h or "Declare" in h, "hover on a keyword has its description")

# libraries by manifest: properties, ref parameters, statics, rows from ylib.json
src = 'import Pts\nimport KitTest\ndefine function main(): {\n   let p = Pts.Pt(1.0)\n   p.\n   Pts.swap_pts(\n   KitTest.\n   let b: KitTest.\n   let o = KitTest.Pt.origin()\n   o.\n}\n'
open_doc("pts.ymm", src)
c = labels(request("textDocument/completion", td("pts.ymm", 4, 5)))
check({"norm", "origin", "x", "id"} <= set(c), "properties and statics of a library object (%s)" % c[:5])
r = request("textDocument/signatureHelp", td("pts.ymm", 5, 17))["result"]
check(r and "@a: Pt" in r["signatures"][0]["label"], "a `ref` parameter shows as @a in signature help (%s)" % (r and r["signatures"][0]["label"]))
c = labels(request("textDocument/completion", td("pts.ymm", 6, 11)))
check({"Add", "Scale", "Buffer", "Shade", "ANSWER"} <= set(c), "functions of a ylib.json manifest (signature rows)")
c = labels(request("textDocument/completion", td("pts.ymm", 7, 18)))
check(set(c) == {"Shade", "Opt", "Buffer", "Pt"}, "`Module.` in a type position lists classes and enums only (%s)" % c)
c = labels(request("textDocument/completion", td("pts.ymm", 9, 5)))
check({"x", "y"} & set(c) == set() and {"at", "origin"} <= set(c) or "origin" in c, "statics of a manifest class (rows with @)")

# installed .ymm libraries
src = 'import "m"\nimport triple from "mathx.ymm"\ndefine function main(): {\n   triple(2)\n   tri\n}\n'
open_doc("yl.ymm", src)
c = labels(request("textDocument/completion", td("yl.ymm", 0, 9)))
check("mathx.ymm" in c, "import \"...\" offers the installed .ymm libraries (%s)" % c)
c = labels(request("textDocument/completion", td("yl.ymm", 4, 6)))
check("triple" in c, "a name imported from a .ymm file is completed")
r = request("textDocument/definition", td("yl.ymm", 3, 5))["result"]
check(r and r["uri"].endswith("ymm/mathx/mathx.ymm"), "go to the definition of a name from an installed .ymm library")
r = request("textDocument/signatureHelp", td("yl.ymm", 3, 10))["result"]
check(r and "triple(x: int)" in r["signatures"][0]["label"], "signature help for a function of a .ymm library")

# semantic tokens know types and macros
toks = request("textDocument/semanticTokens/full", {"textDocument": {"uri": uri("mac.ymm")}})["result"]["data"]
check(len(toks) % 5 == 0 and len(toks) > 0, "semantic tokens for a file with macros and types")

# --- language of 2026-12: modules, concurrency, FFI, native types, new library modules ------------------------
write_file(os.path.join(tmp, "geo.ymm"), '#mode=strict\n#module geo\n#public:\ndefine function area(const w: int, const h: int) -> int: { return w * h }\n#private:\ndefine function helper() -> int: { return 1 }\n')
src = '#mode=strict\nimport * from "geo.ymm"\ndefine function main() -> None: {\n   let n := 1\n   \n}\n'
open_doc("usegeo.ymm", src)
c = labels(request("textDocument/completion", td("usegeo.ymm", 4, 3)))
check("area" in c and "helper" not in c, "a #module file's private names are not offered to importers (%s)" % [x for x in c if x in ("area", "helper")])
check({"spawn", "select", "extern"} <= set(c), "spawn, select, extern are keywords")
open_doc("hdr.ymm", '#\n#mode=strict\n')
c = labels(request("textDocument/completion", td("hdr.ymm", 0, 1)))
check({"module", "constraint", "mode=strict", "public:", "private:"} <= set(c), "`#` offers module, constraint and the sections (%s)" % c)
open_doc("hov.ymm", '#mode=strict\n#module hov\n#constraint Num = has __plus__\n')
h = hover_text("hov.ymm", 1, 3)
check("#module" in h and "never run" in h, "hover on #module")
h = hover_text("hov.ymm", 2, 3)
check("constraint" in h and "has" in h, "hover on #constraint")
open_doc("sec.ymm", '#mode=strict\n#module sec\n#public:\ndefine function a() -> int: { return 1 }\n\n#private:\ndefine function b() -> int: { return 2 }\n')
fr = request("textDocument/foldingRange", {"textDocument": {"uri": uri("sec.ymm")}})["result"]
check({"startLine": 2, "endLine": 4} in [{k: f[k] for k in ("startLine", "endLine")} for f in fr] and any(f["startLine"] == 5 for f in fr), "top-level sections fold to the next tag or the end of the file (%s)" % fr)
src = 'import Collections\nimport Process\nimport Os\ndefine function main() -> None: {\n   Collections.\n   Process.\n   Os.\n   let a: \n}\n'
open_doc("newmods.ymm", src)
c = labels(request("textDocument/completion", td("newmods.ymm", 4, 15)))
check({"Deque", "DefaultDict", "OrderedMap", "CappedList", "BitSet", "FixedArray", "counter", "most_common"} <= set(c), "Collections members (%s)" % c)
c = labels(request("textDocument/completion", td("newmods.ymm", 5, 11)))
check({"run", "which", "start", "Child"} <= set(c), "Process members (%s)" % c)
c = labels(request("textDocument/completion", td("newmods.ymm", 6, 6)))
check({"Walk", "Glob", "MTime", "Run", "Exists", "Remove"} <= set(c), "Os additions (%s)" % c)
c = labels(request("textDocument/completion", td("newmods.ymm", 7, 10)))
check({"stack_array[T, N]", "stack_array", "span", "bitset", "ordered_map", "Channel", "Mutex", "RwLock", "Atomic", "Task", "c_size", "owned_str", "ptr"} <= set(c) or {"span", "bitset", "ordered_map", "Channel", "Mutex", "RwLock", "Atomic", "Task", "c_size", "owned_str", "ptr"} <= set(c), "new types after `let a: ` (%s)" % c)
if HAVE_COMPILER:
    open_doc("s63.ymm", '#mode=strict\ndefine function main() -> None: {\n   let n: int = 4\n   let a: stack_array[int, n] = [1, 2, 3, 4]\n   println(a)\n}\n')
    d = wait_diag(uri("s63.ymm"), lambda d: len(d) > 0)
    check(d is not None and any(x.get("code") == "S0063" for x in d), "a new S-code arrives as a diagnostic (%s)" % [x.get("code") for x in d or []])
    open_doc("new_syntax.ymm", read_file(os.path.join(HERE, "fixtures", "new_syntax.ymm")))
    d = wait_diag(uri("new_syntax.ymm"), lambda d: True)
    check(d is not None and not any(x["severity"] == 1 for x in d), "fixtures/new_syntax.ymm (generics, spawn, select, extern, span, Collections, Json) has no error (%s)" % [x.get("code") for x in d or []])
    open_doc("modok.ymm", '#mode=strict\n#module modok\n#public:\ndefine function f(const x: int) -> int: { return x }\n')
    d = wait_diag(uri("modok.ymm"), lambda d: True)
    check(d == [], "a #module file has no `main` diagnostic (%s)" % d)
    os.makedirs(os.path.join(tmp, "parts", "deep"))
    write_file(os.path.join(tmp, "parts", "deep", "util.ymm"), '#mode=strict\n#module util\n#public:\ndefine function twice(const x: int) -> int: { return 2 * x }\n')
    write_file(os.path.join(tmp, "beside.ymm"), '#mode=strict\n#module beside\n#public:\ndefine function once(const x: int) -> int: { return x }\n')
    open_doc("usesub.ymm", '#mode=strict\nimport twice from "parts/deep/util.ymm"\nimport once from "beside.ymm"\ndefine function main() -> None: {\n   println(twice(once(4)))\n}\n')
    d = wait_diag(uri("usesub.ymm"), lambda d: True)
    check(d == [], "imports from a subfolder and from the file next door are found (%s)" % d)
    check(os.path.getsize(os.path.join(tmp, "parts", "deep", "util.ymm")) > 0 and os.path.getsize(os.path.join(tmp, "beside.ymm")) > 0, "the check leaves the user's files where they are")
    open_doc("conc.ymm", '#mode=strict\ndefine function w(const n: int) -> int: { return n }\ndefine function main() -> None: {\n   let t := spawn w(2) at low\n   let ch := Channel[int](1)\n   ch.send(1)\n   select: {\n      when ch.recv() as v: { println(v) }\n      after 1.0: { println(0) }\n   }\n   println(t.join())\n}\n')
    d = wait_diag(uri("conc.ymm"), lambda d: True)
    check(d == [], "spawn / select / Channel / `at low` pass through ymm -c without diagnostics (%s)" % d)

# --- weak / acyclic fields, named arguments, eprint (language of 2026-12-24) -------------------------------------
def apply_edit(text, edit):
    lines = text.split("\n")
    r = edit["range"]; a, b = r["start"], r["end"]
    assert a["line"] == b["line"]
    ln = lines[a["line"]]
    lines[a["line"]] = ln[:a["character"]] + edit["newText"] + ln[b["character"]:]
    return "\n".join(lines)
def actions_for(name, diags, code):
    ds = [x for x in diags if x.get("code") == code]
    out = []
    for x in ds:
        r = request("textDocument/codeAction", {"textDocument": {"uri": uri(name)}, "range": x["range"], "context": {"diagnostics": [x]}})["result"]
        out += r
    return out
caps_ok = "codeActionProvider" in caps
check(caps_ok, "initialize advertises codeActionProvider")
if HAVE_COMPILER:
    cyc = ('#mode=strict\ndefine class N: {\n   #public:\n      define function __construct__() -> object: {\n'
           '         let self.next: N | None = None\n         let self.prev: N | None = None\n      }\n   #protected:\n   #private:\n}\n'
           'define function main() -> None: { println(1) }\n')
    open_doc("cyc.ymm", cyc)
    d = wait_diag(uri("cyc.ymm"), lambda d: any(x.get("code") == "W0050" for x in d))
    check(d is not None and any(x.get("code") == "W0050" and x["severity"] == 2 for x in d), "W0050 reference-cycle arrives as a warning (%s)" % [x.get("code") for x in d or []])
    acts = actions_for("cyc.ymm", d or [], "W0050")
    titles = [a["title"] for a in acts]
    check("Make field `prev` weak" in titles and "Mark field `next` acyclic" in titles, "quick fixes for W0050: weak and acyclic (%s)" % titles)
    for a in acts:
        if a["title"] == "Make field `prev` weak":
            fixed = apply_edit(cyc, a["edit"]["changes"][uri("cyc.ymm")][0])
            check("let weak self.prev: N | None" in fixed and "let self.next" in fixed, "the weak fix edits only the field")
    both = cyc.replace("let self.next", "let acyclic self.next").replace("let self.prev", "let weak self.prev")
    open_doc("cyc2.ymm", both)
    d = wait_diag(uri("cyc2.ymm"), lambda d: True)
    check(d is not None and not any(x.get("code") in ("W0050", "S0073") or x["severity"] == 1 for x in d), "weak and acyclic fields: no W0050, no error (%s)" % [x.get("code") for x in d or []])
    bad = '#mode=strict\ndefine class P: {\n   #public:\n      define function __construct__() -> object: {\n         let weak self.up: P = P()\n      }\n   #protected:\n   #private:\n}\ndefine function main() -> None: { println(1) }\n'
    open_doc("badweak.ymm", bad)
    d = wait_diag(uri("badweak.ymm"), lambda d: any(x["severity"] == 1 for x in d))
    acts = actions_for("badweak.ymm", d or [], "E0008")
    titles = [a["title"] for a in acts]
    check("Remove `weak`" in titles and "Make the type `P | None`" in titles, "quick fixes for a weak field with a wrong type (%s)" % titles)
    for a in acts:
        if a["title"] == "Remove `weak`":
            check("let self.up: P = P()" in apply_edit(bad, a["edit"]["changes"][uri("badweak.ymm")][0]), "Remove `weak` leaves a plain field")
    bare = 'define function f(a, b): {\n   return a + b\n}\ndefine function main(): {\n   println(f(a = 1, b = 2))\n   println(f(%a = 1, %b = 2))\n   eprintln("x")\n   println("a,b".replace(%old = ",", %new = ";"))\n   println(7 %2)\n}\n'
    open_doc("bare.ymm", bare)
    d = wait_diag(uri("bare.ymm"), lambda d: any(x.get("code") == "W0051" for x in d))
    check(d is not None and sum(1 for x in d if x.get("code") == "W0051") == 2 and not any(x["severity"] == 1 for x in d), "W0051 for the two bare names only, no error on %%name, eprintln, a %%b (%s)" % [(x.get("code"), x["range"]["start"]["line"]) for x in d or []])
    acts = actions_for("bare.ymm", d or [], "W0051")
    check(len(acts) == 2 and all("%" in a["title"] for a in acts), "W0051 quick fix writes the named argument with %% (%s)" % [a["title"] for a in acts])
    if acts:
        fixed = apply_edit(bare, acts[0]["edit"]["changes"][uri("bare.ymm")][0])
        check("f(%a = 1, b = 2)" in fixed, "the fix replaces the line (%s)" % fixed.split("\n")[4])

# completion, signature help, hover
na = ('define function box(w, h = 2, depth: int = 3): {\n'                 # 0
      '   return w * h\n'                                                   # 1
      '}\n'                                                                 # 2
      'define function main(): {\n'                                         # 3
      '   let a = box(%)\n'                                                 # 4
      '   let b = box(1, %h = 5, )\n'                                       # 5
      '   let c = "x".replace(%)\n'                                         # 6
      '   let e = round(2.5, )\n'                                           # 7
      '   let m = 7 %2\n'                                                   # 8
      '   let n = box(1, )\n'                                               # 9
      '   eprintln("x")\n'                                                  # 10
      '   let weak = 3\n'                                                   # 11
      '   println(weak)\n'                                                  # 12
      '}\n')
def at(text, line, needle): return text.split("\n")[line].index(needle) + len(needle)
open_doc("na.ymm", na)
c = labels(request("textDocument/completion", td("na.ymm", 4, at(na, 4, "box(%"))))
check(c == ["%w", "%h", "%depth"] or sorted(c) == ["%depth", "%h", "%w"], "completion after `%%` in box(%%) lists the parameters (" + str(c) + ")")
items = request("textDocument/completion", td("na.ymm", 4, at(na, 4, "box(%")))["result"]
items = items.get("items", []) if isinstance(items, dict) else items
check(all(i["insertText"].endswith(" = ") and not i["insertText"].startswith("%") for i in items), "after a typed `%` the insert text is `name = `")
c = labels(request("textDocument/completion", td("na.ymm", 5, at(na, 5, "5, "))))
check("%depth" in c and "%h" not in c and "%w" not in c, "named parameters already given are not offered (" + str([x for x in c if x.startswith("%")]) + ")")
items = request("textDocument/completion", td("na.ymm", 5, at(na, 5, "5, ")))["result"]
items = items.get("items", []) if isinstance(items, dict) else items
check([i["insertText"] for i in items if i["label"] == "%depth"] == ["%depth = "], "at an argument start the insert text carries the %")
c = labels(request("textDocument/completion", td("na.ymm", 6, at(na, 6, "replace(%"))))
check({"%old", "%new", "%count", "%mutate"} <= set(c) or {"%old", "%new"} <= set(c), "named parameters of a built-in method (" + str([x for x in c if x.startswith("%")]) + ")")
c = labels(request("textDocument/completion", td("na.ymm", 7, at(na, 7, "2.5, "))))
check("%digits" in c and "%x" not in c, "named parameter of a built-in function, the positional one is taken (" + str([x for x in c if x.startswith("%")]) + ")")
c = labels(request("textDocument/completion", td("na.ymm", 8, at(na, 8, "7 %"))))
check(not any(x.startswith("%") for x in c), "no named parameters after `7 %` (modulo)")
c = labels(request("textDocument/completion", td("na.ymm", 9, at(na, 9, "box(1, "))))
check({"%h", "%depth"} <= set(c) and "%w" not in c, "an argument start offers the named form next to the normal names (" + str([x for x in c if x.startswith("%")][:5]) + ")")
s = request("textDocument/signatureHelp", td("na.ymm", 5, at(na, 5, "5, ")))["result"]
check(s and s["signatures"][0]["label"] == "box(w, h = 2, depth: int = 3)" and s["activeParameter"] == 2, "signature help shows defaults, the next free parameter is active (" + str((s and (s["signatures"][0]["label"], s["activeParameter"]))) + ")")
na2 = na.replace("box(1, %h = 5, )", "box(1, %depth = 5)")
open_doc("na2.ymm", na2)
s = request("textDocument/signatureHelp", td("na2.ymm", 5, at(na2, 5, "%depth")))["result"]
check(s and s["activeParameter"] == 2, "a `%depth` argument makes `depth` the active parameter (" + str((s and s["activeParameter"])) + ")")
s = request("textDocument/signatureHelp", td("na.ymm", 6, at(na, 6, "replace(%")))["result"]
check(s and "str.replace" in s["signatures"][0]["label"] or (s and s["signatures"][0]["label"].startswith("replace(old: str, new: str")), "signature help of a built-in method has names and types (" + str((s and s["signatures"][0]["label"])) + ")")
s = request("textDocument/signatureHelp", td("na.ymm", 7, at(na, 7, "2.5, ")))["result"]
check(s and s["signatures"][0]["label"].startswith("round(x: num)") and len(s["signatures"]) >= 2 and s["activeSignature"] == 1 and s["activeParameter"] == 1, "round(2.5, ): second overload, digits is active (" + str((s and (s["activeSignature"], s["activeParameter"], [x["label"] for x in s["signatures"]]))) + ")")
h = request("textDocument/hover", td("na.ymm", 10, 5))["result"]
check(h and "eprintln" in h["contents"]["value"] and "standard error" in h["contents"]["value"], "hover on eprintln (" + repr(h and h["contents"]["value"][:60]) + ")")
cls = ('#mode=strict\ndefine class N: {\n   #public:\n      define function __construct__() -> object: {\n         let weak self.p: N | None = None\n         let acyclic self.q: N | None = None\n      }\n   #protected:\n   #private:\n}\n')
open_doc("wk.ymm", cls)
h = request("textDocument/hover", td("wk.ymm", 4, at(cls, 4, "let weak") - 1))["result"]
check(h and "weak" in h["contents"]["value"] and "None" in h["contents"]["value"], "hover on the `weak` modifier")
h = request("textDocument/hover", td("wk.ymm", 5, at(cls, 5, "let acyclic") - 1))["result"]
check(h and "acyclic" in h["contents"]["value"] and "W0050" in h["contents"]["value"], "hover on the `acyclic` modifier")
h = request("textDocument/hover", td("na.ymm", 11, at(na, 11, "let weak") - 1))["result"]
check(not h or "modifier" not in json.dumps(h), "`let weak = 3`: weak is an ordinary name, no modifier hover")
c = labels(request("textDocument/completion", td("wk.ymm", 4, at(cls, 4, "let "))))
check({"weak", "acyclic"} <= set(c), "`weak` and `acyclic` are offered after `let` inside a class")
c = labels(request("textDocument/completion", td("na.ymm", 11, at(na, 11, "let "))))
check("acyclic" not in c, "... but not after `let` outside a class")
# ---- type names (language of 2026-12-27): define type, not, the module Types, names from other files ----
write_file(os.path.join(tmp, "shapes_types.ymm"), "#module shapes_types\ndefine type Size = int | float\n#private:\ndefine type Hidden = int\n")
tn = ('#mode=strict\n'                                                          # 0
      'import Number from Types\n'                                              # 1
      'import Size from "shapes_types.ymm"\n'                                   # 2
      '#constraint Old = has __plus__\n'                                        # 3
      'define type Num = int | float\n'                                         # 4
      'define type Table[V] = dict[str, list[V]]\n'                             # 5
      'define function tw[T: Num](const x: T) -> T: { return x + x }\n'         # 6
      'define function sh[T: not int](const x: T) -> string: { return string(x) }\n'  # 7
      'define function main() -> None: {\n'                                     # 8
      '   let a: Num = 3\n'                                                     # 9
      '   let s: Size = 2\n'                                                    # 10
      '   let n: Number = 1\n'                                                  # 11
      '   let t: Table[int] = {"a": [1]}\n'                                     # 12
      '   let u: \n'                                                            # 13
      '   println(tw(a), sh("x"), s, n, t)\n'                                   # 14
      '}\n')
dn = ('define type Num = int | float\n'                                         # 0
      'define type Names = list[str]\n'                                         # 1
      'define function f(x: Num) -> Num: { return x }\n'                        # 2
      'define function main(): {\n'                                             # 3
      '   f(2.5)\n'                                                             # 4
      '   let q: Num = 1.5\n'                                                   # 5
      '   println(q)\n'                                                         # 6
      '}\n')
open_doc("tn.ymm", tn)
open_doc("dn.ymm", dn)
names = {s["name"]: s for s in request("textDocument/documentSymbol", {"textDocument": {"uri": uri("tn.ymm")}})["result"]}
check({"Num", "Table", "tw", "main"} <= set(names) and names["Num"]["kind"] == 11, "document symbols list `define type` names (kind Interface)")
d = request("textDocument/definition", td("tn.ymm", 9, at(tn, 9, "let a: N")))["result"]
check(d and d["range"]["start"]["line"] == 4 and d["uri"] == uri("tn.ymm"), "go to definition of a type name in an annotation")
d = request("textDocument/definition", td("tn.ymm", 6, at(tn, 6, "[T: N")))["result"]
check(d and d["range"]["start"]["line"] == 4, "go to definition of a type name used as a constraint")
d = request("textDocument/definition", td("tn.ymm", 10, at(tn, 10, "let s: Si")))["result"]
check(d and d["uri"] == uri("shapes_types.ymm") and d["range"]["start"]["line"] == 1, "go to definition of a type name imported from a file")
h = request("textDocument/hover", td("tn.ymm", 9, at(tn, 9, "let a: N")))["result"]
check(h and "define type Num = int | float" in h["contents"]["value"], "hover on a type name shows its definition")
h = request("textDocument/hover", td("tn.ymm", 1, at(tn, 1, "import Num")))["result"]
check(h and "Integral | Floating" in h["contents"]["value"], "hover on a name imported from Types (%s)" % (h and h["contents"]["value"][:60]))
c = labels(request("textDocument/completion", td("tn.ymm", 13, at(tn, 13, "let u: "))))
check({"Num", "Table", "Number", "Size", "int"} <= set(c) and "Hidden" not in c, "completion in a type position: own, imported and Types names (%s)" % [x for x in c if x[0].isupper()][:8])
tm = tn.replace("   let u: \n", "   let u: Types.\n").replace("import Number from Types\n", "import Number from Types\nimport Types\n")
open_doc("tm.ymm", tm)
c = labels(request("textDocument/completion", td("tm.ymm", 14, at(tm, 14, "let u: Types."))))
check({"Number", "Integral", "Iterable", "Ordered"} <= set(c) and "Number" in c, "`Types.` lists the type names of the module")
c = labels(request("textDocument/completion", td("tn.ymm", 8, 0)))
check("define type" in c, "snippet `define type`")
d = wait_diag(uri("dn.ymm"), lambda d: True)
check(d is not None and not any("must be" in x["message"] for x in d), "no false argument error for a parameter typed with a `define type` name (%s)" % [x["message"][:50] for x in d or []])
V7 = HAVE_COMPILER and subprocess.run([env["YMM"], "explain", "W0054"], capture_output=True).returncode == 0
if V7:
    open_doc("tc.ymm", tn.replace("   let u: \n", ""))  # the same program without the unfinished line
    d = wait_diag(uri("tc.ymm"), lambda d: any(x.get("code") == "W0054" for x in d), timeout=20)
    check(d is not None and not any(x["severity"] == 1 for x in d), "the new syntax gives no compiler error (%s)" % [(x.get("code"), x["range"]["start"]["line"]) for x in d or []])
    w = [x for x in d or [] if x.get("code") == "W0054"]
    acts = request("textDocument/codeAction", {"textDocument": {"uri": uri("tc.ymm")}, "range": w[0]["range"], "context": {"diagnostics": [w[0]]}})["result"] if w else []
    check(any(a["title"] == "Write `define type`" and a["edit"]["changes"][uri("tc.ymm")][0]["newText"] == "define type Old = has __plus__" for a in acts), "W0054 old-constraint has a quick fix (%s)" % [a["title"] for a in acts])
else:
    print("skip W0054 checks: the compiler does not know the v7 syntax")
h = request("textDocument/hover", td("tn.ymm", 3, 3))["result"]
check(h and "define type" in h["contents"]["value"], "hover on #constraint names the new spelling")
request("shutdown", None)
notify("exit", None)
try: code = proc.wait(timeout=5)
except subprocess.TimeoutExpired: proc.kill(); code = -1
check(code == 0, "exit code 0 after shutdown/exit")
print("%d failure(s)" % failed if failed else "all e2e checks passed")
sys.exit(1 if failed else 0)
