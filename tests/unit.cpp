// Unit tests for the tokenizer, diagnostic parsing, library loading and symbol analysis.
#include <fstream>
#include <sstream>
#include "analysis.hpp"
#include "diagnostics.hpp"
#include "library.hpp"
#include "server.hpp"
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#ifdef _WIN32
#define setenv(k, v, o) _putenv_s(k, v)
#endif

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

using namespace ymm;

static void tokenizerTests() {
	auto t = tokenize("let a = 1 ~ note\nlet s = \"x ~ y\" ` block\ncomment ` f\"a{b[\"k\"]}c\" 1...3");
	int comments = 0, strings = 0, fstrings = 0, numbers = 0;
	for (auto &k : t) {
		comments += k.kind == Tok::Comment;
		strings += k.kind == Tok::String;
		fstrings += k.kind == Tok::FString;
		numbers += k.kind == Tok::Number;
	}
	CHECK(comments == 2);
	CHECK(strings == 1);
	CHECK(fstrings == 1);
	CHECK(numbers == 3); // 1, 1, 3 ("1...3" is a range)
	CHECK(t[0].text == "let" && t[0].line == 0 && t[0].col == 0);
	auto u = tokenize("a\n\"multi\nline\" b");
	CHECK(u.size() == 3 && u[2].line == 2 && u[2].text == "b");
}

static void diagTests() {
	const char *out =
		"warning[W0001 unused-variable]: 'x' is never read\n --> buf.ymm:4:8\n  |\n4 |    let x = 1\n  |        ^\n"
		"  = help: remove it\n  = suggestion: use _x\n4 ~    let _x = 1\n\n"
		"error[E0013 NameError]: Undefined variable 'yy'\n --> buf.ymm:5:12\n  |\n5 |    println(yy)\n  |            ^^\n  = help: declare it first\n\n"
		"error: could not compile buf.ymm (1 error, 1 warning)\n";
	auto d = parseDiagnostics(out);
	CHECK(d.size() == 2);
	CHECK(d[0].severity == 2 && d[0].code == "W0001" && d[0].name == "unused-variable");
	CHECK(d[0].line == 3 && d[0].col == 7 && d[0].length == 1);
	CHECK(d[0].notes.size() == 2);
	CHECK(d[1].severity == 1 && d[1].code == "E0013" && d[1].line == 4 && d[1].col == 11 && d[1].length == 2);
	CHECK(d[1].message == "Undefined variable 'yy'");
	CHECK(parseDiagnostics("Successfully compiled to a.ymc\n").empty());
	CHECK(d[0].fixLine == 3 && d[0].fixText == "   let _x = 1"); // the line a `suggestion:` rewrites
	CHECK(d[1].fixLine == -1);
	auto w = parseDiagnostics("warning[W0051 bare-named-argument]: 'a = ...' names a parameter of 'f'\n --> b.ymm:3:11\n  |\n3 |  f(a = 1)\n  |    ^ x\n"
		"  = suggestion: write the named argument with %\n3 ~  f(%a = 1)\n\n");
	CHECK(w.size() == 1 && w[0].code == "W0051" && w[0].fixLine == 2 && w[0].fixText == " f(%a = 1)");
}

static void windowsOutputTests() {
	// ymm on Windows: \r\n line ends, a drive letter and backslashes in the "-->" line
	auto d = parseDiagnostics("error[E0013 NameError]: Undefined variable 'yy'\r\n --> C:\\Users\\x y\\a.ymm:5:12\r\n  |\r\n5 |    println(yy)\r\n  |            ^^\r\n  = help: declare it first\r\n\r\n");
	CHECK(d.size() == 1 && d[0].file == "C:\\Users\\x y\\a.ymm" && d[0].line == 4 && d[0].col == 11 && d[0].length == 2);
	CHECK(d.size() == 1 && d[0].message == "Undefined variable 'yy'" && d[0].notes.size() == 1 && d[0].notes[0] == "help: declare it first");
	CHECK(uriToPath("file:///c%3A/Users/x/a.ymm", true) == "C:\\Users\\x\\a.ymm");
	CHECK(uriToPath("file:///C:/Users/x%20y/a.ymm", true) == "C:\\Users\\x y\\a.ymm");
	CHECK(uriToPath("file://server/share/a.ymm", true) == "\\\\server\\share\\a.ymm");
	CHECK(pathToUri("C:\\Users\\x y\\a.ymm", true) == "file:///c%3A/Users/x%20y/a.ymm");
	CHECK(pathToUri(uriToPath("file:///C:/Users/a.ymm", true), true) == "file:///c%3A/Users/a.ymm");
	CHECK(pathToUri("\\\\server\\share\\a.ymm", true) == "file://server/share/a.ymm");
	CHECK(uriToPath("file:///home/x%20y/a.ymm", false) == "/home/x y/a.ymm");
	CHECK(pathToUri("/home/x y/a.ymm", false) == "file:///home/x%20y/a.ymm");
	CHECK(quoteArg("a.ymm") == "a.ymm" && quoteArg("C:\\x\\") == "C:\\x\\" && quoteArg("") == "\"\"");
	CHECK(quoteArg("C:\\x y\\") == "\"C:\\x y\\\\\"" && quoteArg("a\"b") == "\"a\\\"b\"" && quoteArg("a\\\"b") == "\"a\\\\\\\"b\"");
}

static void paramTextTests() {
	Param p = parseParamText("fill: str? = \" ,\"");
	CHECK(p.name == "fill" && p.type == "str" && p.optional && p.defaultText == "\" ,\"");
	p = parseParamText("*values: any");
	CHECK(p.name == "values" && p.variadic && p.type == "any");
	p = parseParamText("@x: int");
	CHECK(p.name == "x" && p.mods == "@" && p.type == "int" && !p.optional);
	p = parseParamText("float?");
	CHECK(p.name.empty() && p.type == "float" && p.optional);
	p = parseParamText("digits: list[int] = [1, 2]");
	CHECK(p.name == "digits" && p.type == "list[int]" && p.defaultText == "[1, 2]");
	auto parts = splitParamList("a: int, b: str = \",\", c: dict[str, int]");
	CHECK(parts.size() == 3 && parts[1] == " b: str = \",\"");
	// rows with names: the library's own rows name the parameters
	auto m = Library::parseModule(R"({"name":"L","kind":"cpp","signatures":["@L.f(a: int, b: str = \"x\") -> int","@L.g(int, float?) -> int"]})", "t");
	CHECK(m && m->function("f") && m->function("f")->params[1].name == "b" && m->function("f")->params[1].defaultText == "\"x\"");
	CHECK(m && m->function("g") && m->function("g")->params[0].name == "arg1" && m->function("g")->params[1].optional);
}

static const char *kJson = R"({"module":"Demo","doc":"d","functions":[{"name":"f","params":[{"name":"a","type":"int","optional":false},{"name":"b","type":"str","optional":true}],"returns":"Thing","doc":"make"}],
 "values":[{"name":"K","type":"int","doc":"k"}],"enums":[{"name":"Mode","doc":"","members":[["A",1],["B",2]]}],
 "classes":[{"name":"Thing","doc":"A value: fields x, y; more.","constructor":{"name":"Thing","params":[],"returns":"Thing","doc":""},
  "methods":[{"name":"len","params":[],"returns":"float","doc":""}],"statics":[{"name":"make","params":[],"returns":"Thing","doc":""}],"constants":[{"name":"ZERO","type":"Thing","doc":""}]}]})";

static void libraryTests() {
	auto m = Library::parseModule(kJson, "t");
	CHECK(m && m->name == "Demo");
	CHECK(m->functions.size() == 1 && m->functions[0].label("Demo") == "Demo.f(a: int, b?: str) -> Thing");
	CHECK(m->enums[0].members.size() == 2 && m->enums[0].members[1].second == "2");
	CHECK(m->classes[0].fields.size() == 2 && m->classes[0].fields[1] == "y");
	CHECK(!Library::parseModule("{not json", "t"));
	Library lib;
	CHECK(lib.find("math") && lib.find("Math")->function("Abs"));
	CHECK(lib.builtinFn("println"));
}

static std::vector<std::string> labels(const json &items) {
	std::vector<std::string> v;
	for (auto &i : items) v.push_back(i["label"].get<std::string>());
	return v;
}
static bool has(const std::vector<std::string> &v, const std::string &s) { return std::find(v.begin(), v.end(), s) != v.end(); }

static void analysisTests() {
	Server s([](const json &) {});
	// load the demo module through a temp dir
	std::string dir = (std::filesystem::temp_directory_path() / "ymm-lsp-unit").string();
	std::filesystem::create_directories(dir);
	{ FILE *f = std::fopen((dir + "/demo.json").c_str(), "w"); std::fputs(kJson, f); std::fclose(f); }
	setenv("YMM_LIB_PATH", dir.c_str(), 1);
	s.scanLibraries();

	Doc d;
	d.uri = "file:///t.ymm";
	d.update("import Demo\ndefine class Box: inherits Base: {\n  #public:\n    define function __construct__(w): {\n      let self.w = w\n    }\n    define function area(): { return self.w }\n}\n"
			 "define function main(a, b = 2): {\n  let t = Demo.Thing()\n  let u = Demo.Thing.make()\n  let bx = Box(3)\n  t.\n}\n");
	CHECK(d.imports.size() == 1 && d.imports[0].module == "Demo");
	int classes = 0, methods = 0, fields = 0, params = 0;
	for (auto &y : d.syms) {
		classes += y.kind == SymKind::Class;
		methods += y.kind == SymKind::Method;
		fields += y.kind == SymKind::Field;
		params += y.kind == SymKind::Param;
	}
	CHECK(classes == 1 && methods == 2 && fields == 1 && params == 3);

	auto c1 = labels(s.completion(d, 12, 4));  // after "t."
	CHECK(has(c1, "len") && has(c1, "x") && has(c1, "y"));
	d.update(d.text.substr(0, d.text.find("  t.\n")) + "  Demo.\n}\n");
	auto c2 = labels(s.completion(d, 12, 7));
	CHECK(has(c2, "f") && has(c2, "K") && has(c2, "Mode") && has(c2, "Thing"));
	d.update(d.text.substr(0, d.text.find("  Demo.\n")) + "  Demo.Thing.\n}\n");
	auto c3 = labels(s.completion(d, 12, 13));
	CHECK(has(c3, "make") && has(c3, "ZERO") && !has(c3, "len"));
	d.update(d.text.substr(0, d.text.find("  Demo.Thing.\n")) + "  Demo.Mode.\n}\n");
	CHECK(has(labels(s.completion(d, 12, 12)), "A"));
	d.update(d.text.substr(0, d.text.find("  Demo.Mode.\n")) + "  u.\n  bx.\n}\n");
	CHECK(has(labels(s.completion(d, 12, 4)), "len"));  // factory returning the class
	CHECK(has(labels(s.completion(d, 13, 5)), "area")); // local class
	auto plain = labels(s.completion(d, 12, 0));
	CHECK(has(plain, "define function") && has(plain, "println") && has(plain, "bx") && has(plain, "a") && has(plain, "Box"));

	// named arguments, eprint, weak
	{
		Doc nd;
		nd.update("define function box(w, h = 2): {\n  return w\n}\ndefine function main(): {\n  let a = box(1, %h = 3)\n  let b = 7 %2\n  let c = box(1, )\n  eprint(1)\n  let d = \"a\".replace(%)\n}\n");
		json sh = s.signatureHelp(nd, 4, 21);
		CHECK(sh.is_object() && sh["signatures"][0]["label"] == "box(w, h = 2)" && sh["activeParameter"] == 1);
		auto nc = labels(s.completion(nd, 6, 17));
		CHECK(has(nc, "%h") && !has(nc, "%w"));
		auto m1 = labels(s.completion(nd, 8, 22));
		CHECK(has(m1, "%old") && has(m1, "%new"));
		json hv = s.hover(nd, 7, 3);
		CHECK(hv.is_object() && hv["contents"]["value"].get<std::string>().find("eprint(*values: any) -> None") != std::string::npos);
		// `%` after an operand is the modulo: no named arguments
		auto none = labels(s.completion(nd, 5, 15));
		CHECK(!has(none, "%h"));
		Doc wd;
		wd.update("#mode=strict\ndefine class N: {\n  #public:\n    define function __construct__() -> object: {\n      let weak self.p: N | None = None\n      let weak = 1\n    }\n}\n");
		json wh = s.hover(wd, 4, 12);
		CHECK(wh.is_object() && wh["contents"]["value"].get<std::string>().find("does not keep its object alive") != std::string::npos);
		json nh = s.hover(wd, 5, 10);
		CHECK(nh.is_null() || nh["contents"]["value"].get<std::string>().find("modifier") == std::string::npos);
	}

	// signature help and hover
	d.update("import Demo\ndefine function g(p, q): { return p }\ndefine function main(): {\n  let v = Demo.f(1, \n  g(1, 2)\n}\n");
	json sh = s.signatureHelp(d, 3, 19);
	CHECK(sh.is_object() && sh["activeParameter"] == 1 && sh["signatures"][0]["label"] == "Demo.f(a: int, b?: str) -> Thing");
	json sh2 = s.signatureHelp(d, 4, 5);
	CHECK(sh2.is_object() && sh2["signatures"][0]["label"] == "g(p, q)");
	json hv = s.hover(d, 3, 15);
	CHECK(hv.is_object() && hv["contents"]["value"].get<std::string>().find("make") != std::string::npos);
	json def = s.definition(d, 4, 3);
	CHECK(def.is_object() && def["range"]["start"]["line"] == 1);
	CHECK(s.documentSymbols(d).size() == 2);
}


static void newSyntaxTests() {
	// bytes literal is one string token; fixed-width suffixes stay in the number
	auto t = tokenize("let b = b\"ab\" let n = 255u8 let f = 1.5f32 let s = a << 2");
	int strings = 0, numbers = 0;
	for (auto &k : t) { strings += k.kind == Tok::String; numbers += k.kind == Tok::Number; }
	CHECK(strings == 1 && numbers == 3);
	CHECK(tokenize("x === y !== z && w ^^ !!v ... ..")[1].text == "===");

	// a manifest of rows (ylib.json), a rich description with properties and ref parameters
	auto m = Library::parseModule(R"({"name":"kittest","module":"KitTest","kind":"cpp","entry":"liby-kittest.so",
		"signatures":["@KitTest.Add(int, int) -> int","@KitTest.Scale(float, float?) -> float","@KitTest.Combine(int, *Opt | list | int) -> int",
		"@KitTest.Buffer(int) -> Buffer","KitTest.Buffer.size() -> int","@KitTest.Pt.at(int) -> Pt"],
		"classes":[{"name":"Buffer"},{"name":"Pt","properties":[{"name":"x","type":"float","readonly":true}]}]})", "t");
	CHECK(m && m->kind == "cpp" && m->entry == "liby-kittest.so");
	CHECK(m && m->function("Add") && m->function("Add")->params.size() == 2 && m->function("Add")->returns == "int");
	CHECK(m && m->function("Scale")->params[1].optional);
	CHECK(m && m->function("Combine")->params[1].variadic && m->function("Combine")->params[1].type == "Opt | list | int");
	CHECK(m && m->cls("Buffer") && m->cls("Buffer")->hasCtor && m->cls("Buffer")->method("size"));
	CHECK(m && m->cls("Pt")->staticFn("at") && m->cls("Pt")->staticFn("at")->isStatic);
	CHECK(m && m->cls("Pt")->properties.size() == 1 && m->cls("Pt")->properties[0].readonly && m->cls("Pt")->properties[0].type == "float");
	auto r = Library::parseModule(R"({"module":"M","functions":[{"name":"f","params":[{"name":"out","type":"int","optional":false,"ref":true}],"returns":"None","sig":"@M.f(int) -> None"}]})", "t");
	CHECK(r && r->function("f")->params[0].ref && r->function("f")->label() == "f(@out: int) -> None");
	CHECK(!Library::parseModule(R"({"name":"Json","description":"x"})", "t")); // no signatures, no kind: not a module description

	// the language tables from data/builtins.json
	Library lib;
	CHECK(lib.typeInfo("int8") && lib.typeInfo("uint64") && lib.typeInfo("byte") && lib.typeInfo("float32") && lib.typeInfo("bytes") && lib.typeInfo("object"));
	CHECK(lib.dunder("__ordered_var_pairs__") && lib.dunder("__ordered_var_pairs__")->kind == "reflection" && lib.dunder("__plus__")->kind == "hook");
	CHECK(lib.directive("engrave") && lib.directive("ifdef") && lib.directive("import"));
	CHECK(lib.code("S0041") && lib.code("W0046") && lib.code("E0013"));
	CHECK(std::find(lib.keywords().begin(), lib.keywords().end(), "skip") != lib.keywords().end());

	// the language of 2026-12: codes up to E0076 / W0049 / S0072, new types, keywords and library modules
	CHECK(lib.code("S0072") && lib.code("W0049") && lib.code("E0076") && lib.code("E0074"));
	CHECK(lib.typeInfo("stack_array") && lib.typeInfo("span") && lib.typeInfo("bitset") && lib.typeInfo("ordered_map") && lib.typeInfo("owned_str") && lib.typeInfo("c_size") && lib.typeInfo("Channel"));
	for (const char *k : {"spawn", "select", "extern"}) CHECK(std::find(lib.keywords().begin(), lib.keywords().end(), k) != lib.keywords().end());
	CHECK(lib.find("Process") && lib.find("Process")->function("run") && lib.find("Process")->cls("Child") && lib.find("Process")->function("start"));
	CHECK(lib.find("Collections") && lib.find("Collections")->cls("Deque") && lib.find("Collections")->cls("Deque")->method("push_back") && lib.find("Collections")->function("counter"));
	CHECK(lib.find("Time") && lib.find("Time")->cls("DateTime") && lib.find("Time")->cls("TimeDelta") && lib.find("Time")->function("datetime_now"));
	CHECK(lib.find("Random") && lib.find("Random")->cls("Generator") && lib.find("Random")->cls("Generator")->hasCtor);
	for (const char *name : {"Hash", "Encoding", "Csv", "Json", "Itertools", "Ffi"}) CHECK(lib.find(name) && !lib.find(name)->functions.empty());
	CHECK(lib.find("Os")->function("Walk") && lib.find("Os")->function("Glob") && lib.find("Os")->function("MTime") && lib.find("Os")->function("Run") && lib.find("Os")->function("Exists"));
	CHECK(lib.find("Regex")->function("span") && lib.find("Math")->function("Isqrt") && lib.find("System")->value("stdout"));

	{ // the Socket library (0.2.0) ships a plain module description
		std::ifstream f(std::string(YMM_LSP_SRC_DIR) + "/../y-lib-httplib/docs/socket.json"); // a sibling checkout; skipped when absent
		if (f) {
			std::stringstream ss;
			ss << f.rdbuf();
			auto sm = Library::parseModule(ss.str(), "socket.json");
			CHECK(sm && sm->name == "Socket" && sm->cls("Socket") && sm->cls("Address") && sm->cls("Datagram"));
		}
	}

	// `#module` files and their `#private:` names
	{
		Doc geo;
		geo.update("#mode=strict\n#module geo\n#public:\ndefine function a() -> int: { return 1 }\n#private:\ndefine function b() -> int: { return 2 }\n");
		CHECK(geo.isModule && geo.moduleName == "geo");
		bool aPub = false, bPriv = false;
		for (auto &y : geo.syms) { aPub |= y.name == "a" && !y.isPrivate; bPriv |= y.name == "b" && y.isPrivate; }
		CHECK(aPub && bPriv);
		Doc n;
		n.update("#module\ndefine function c() -> int: { return 1 }\n");
		CHECK(n.isModule && n.moduleName.empty());
		Doc o;
		o.update("define function c(): { }\n#module late\n");
		CHECK(!o.isModule);
	}

	// strict pragma, type text, narrowing, `as` bindings
	Doc d;
	d.update("~ note\n#mode=strict\ndefine function main() -> None: {\n}\n");
	CHECK(d.strict);
	d.update("define function main(): {\n   println(1)\n}\n");
	CHECK(!d.strict);
	d.update("define function f(a: dict[str, list[int]] | None, g: function[(int) -> int], h: list()[int]): {\n}\n");
	Resolver res(lib, d);
	int e = 0;
	int ta = -1, tg = -1, th = -1;
	for (int i = 0; i < (int)d.code.size(); i++) {
		if (d.code[i].is("a") && ta < 0) ta = i;
		if (d.code[i].is("g") && tg < 0) tg = i;
		if (d.code[i].is("h") && th < 0) th = i;
	}
	CHECK(res.typeTextAt(ta + 2, e) == "dict[str, list[int]] | None");
	CHECK(res.typeTextAt(tg + 2, e) == "function[(int) -> int]");
	CHECK(res.typeTextAt(th + 2, e) == "list[int]");
	CHECK(res.typeFromText("int | str", nullptr).name == "int | str");
	CHECK(res.typeFromText("uint8", nullptr).name == "uint8");
	d.update("define class A: {\n   #public:\n      define function go(): { }\n   #protected:\n   #private:\n}\n"
	         "define function f(v: int | A): {\n   if v is A as q: {\n      q.go()\n   }\n   if v is int: {\n      v\n   }\n}\n");
	bool binding = false;
	for (auto &y : d.syms) binding |= y.kind == SymKind::Variable && y.name == "q";
	CHECK(binding);
	Resolver r2(lib, d);
	int qi = -1;
	for (int i = 0; i < (int)d.code.size(); i++) if (d.code[i].is("q") && d.code[i].line == 8) qi = i;
	Target tq = r2.resolve({"q"}, qi);
	CHECK(tq.kind == Target::ObjectT && tq.name == "A");
}

static void typeNameTests() {
	Doc d;
	d.update("define type Num = int | float\ndefine type Table[V] = dict[str, list[V]]\nlet type = 1\ndefine function type(): { return 2 }\n");
	auto *n = d.findTop(SymKind::TypeName, "Num");
	CHECK(n && n->line == 0 && n->detail == "define type Num = int | float");
	CHECK(d.findTop(SymKind::TypeName, "Table") != nullptr);
	CHECK(d.findTop(SymKind::TypeName, "type") == nullptr); // `let type` and `define function type` are ordinary names
	Library lib;
	auto *m = lib.find("Types");
	CHECK(m && m->typeName("Number") && m->typeName("Ordered") && !m->typeName("Nope"));
}

int main() {
	typeNameTests();
	tokenizerTests();
	newSyntaxTests();
	diagTests();
	windowsOutputTests();
	libraryTests();
	paramTextTests();
	analysisTests();
	if (failures) std::printf("%d failure(s)\n", failures);
	else std::printf("all unit tests passed\n");
	return failures ? 1 : 0;
}
