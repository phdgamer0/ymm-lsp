// Unit tests for the tokenizer, diagnostic parsing, library loading and symbol analysis.
#include "analysis.hpp"
#include "diagnostics.hpp"
#include "library.hpp"
#include "server.hpp"
#include <cstdio>
#include <algorithm>
#include <cstdlib>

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
	std::string dir = "/tmp/ymm-lsp-unit";
	std::system(("mkdir -p " + dir).c_str());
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

int main() {
	tokenizerTests();
	newSyntaxTests();
	diagTests();
	libraryTests();
	analysisTests();
	if (failures) std::printf("%d failure(s)\n", failures);
	else std::printf("all unit tests passed\n");
	return failures ? 1 : 0;
}
