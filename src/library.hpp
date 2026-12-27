// Library descriptions: <Module>.json files from libraries, plus the built-in data.
#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ymm {

struct Param {
	std::string name, type;
	std::string mods; // "@", "@const ", "$", "const " written before the name
	std::string defaultText; // `= " "` of a row: the default of an optional parameter (empty: none written)
	bool optional = false, variadic = false, ref = false; // ref: a `@x` reference out-parameter (the library assigns through it)
};

// One parameter as a row writes it: `fill: str? = " "`, `*values: any`, `@x: int`. `name` stays empty for a bare type
// (the older rows of libraries: `float?`), the type is then in `type`.
Param parseParamText(const std::string &text);
// The parameters of "a: int, b: str = \",\"" split at the top-level commas (quotes and brackets respected).
std::vector<std::string> splitParamList(const std::string &list);

struct Callable {
	std::string name, returns, doc, sig;
	std::vector<Param> params;
	bool isStatic = false;
	// "Raylib.Vector2.add(x: float, y?: float) -> Vector2" built from the parts
	std::string label(const std::string &qualifier = "") const;
};

struct EnumDef {
	std::string name, doc;
	std::vector<std::pair<std::string, std::string>> members; // name, value text
};

struct ValueDef {
	std::string name, type, doc;
	bool readonly = false; // properties: the program must not assign it
};

struct ClassDef {
	std::string name, doc, parent;
	bool hasCtor = false;
	Callable ctor;
	std::vector<Callable> methods, statics;
	std::vector<ValueDef> constants;
	std::vector<ValueDef> properties; // fields of the object, with their types (the kit's `properties`)
	std::vector<std::string> fields; // from the doc text "fields a, b"
	const Callable *method(const std::string &n) const;
	const Callable *staticFn(const std::string &n) const;
};

struct Module {
	std::string name, doc, source; // source: file path or "builtin"
	std::string kind, version, entry; // from a ylib.json manifest: cpp or ymm, x.y.z, the library file
	std::vector<Callable> functions;
	std::vector<ValueDef> values;
	std::vector<EnumDef> enums;
	std::vector<ClassDef> classes;
	std::vector<ValueDef> typeNames; // `define type` names of a module (Types): type = the right side
	const Callable *function(const std::string &n) const;
	const ClassDef *cls(const std::string &n) const;
	const EnumDef *enumDef(const std::string &n) const;
	const ValueDef *value(const std::string &n) const;
	const ValueDef *typeName(const std::string &n) const;
};

// a method of a built-in value: one overload; types use variables T K V U W bound from the receiver pattern
struct BuiltinMethod {
	std::string recv, name, returns; // recv: "list[T]", "seq[T]", "dict[K, V]", "str", ...
	std::vector<std::string> params; // type texts; "T?" optional, "*T" repeated
	bool typed = true, mutates = false;
};

// a type name of the language (strict-mode annotations): int, int8, list, function, ...
struct TypeInfo {
	std::string name, doc;
	bool generic = false;
};
// a double underscore name: a reflection member (`__var_names__`) or a hook a class may define (`__plus__`)
struct DunderInfo {
	std::string name, kind, doc; // kind: reflection | hook
};
struct NamedDoc {
	std::string name, doc, extra;
};
// an installed library written in y--: ~/.yenv/lib/ymm/<name>.ymm or <name>/<name>.ymm
struct YmmLibrary {
	std::string name, path;
};

struct BuiltinFn {
	std::string name, sig, doc;
	std::vector<std::string> sigs; // overloads (range(end), range(start, end), ...); at least sig
};

class Library {
public:
	// Load the embedded builtins data (once).
	Library();
	// Rescan the library directories. Later directories do not override earlier modules of the same name.
	void scan(const std::vector<std::string> &dirs);
	const Module *find(const std::string &name) const; // case-insensitive
	std::vector<const Module *> modules() const;
	const std::vector<std::string> &keywords() const { return keywords_; }
	const std::vector<TypeInfo> &types() const { return types_; }
	const std::vector<DunderInfo> &dunders() const { return dunders_; }
	const std::vector<NamedDoc> &directives() const { return directives_; }
	const std::vector<NamedDoc> &codes() const { return codes_; } // name = code, extra = lint / error name
	const TypeInfo *typeInfo(const std::string &n) const;
	const DunderInfo *dunder(const std::string &n) const;
	const NamedDoc *directive(const std::string &n) const;
	const NamedDoc *code(const std::string &c) const;
	std::string keywordDoc(const std::string &k) const { auto it = keywordDocs_.find(k); return it == keywordDocs_.end() ? "" : it->second; }
	// installed y-- libraries found by scan() in the `ymm` subfolders
	const std::vector<YmmLibrary> &ymmLibraries() const { return ymmLibs_; }
	const std::vector<BuiltinFn> &builtinFns() const { return fns_; }
	// methods of a built-in kind ("str", "list", "tuple", "set", "dict", "int", "float", "range", "vector", "file")
	const std::vector<BuiltinMethod> *builtinMethods(const std::string &kind) const {
		auto it = methods_.find(kind);
		return it == methods_.end() ? nullptr : &it->second;
	}
	const BuiltinFn *builtinFn(const std::string &n) const;
	// Parse one library json text; returns null on bad input.
	static std::unique_ptr<Module> parseModule(const std::string &jsonText, const std::string &source);

private:
	std::map<std::string, std::unique_ptr<Module>> mods_; // key: lower-case module name
	std::map<std::string, std::unique_ptr<Module>> builtinMods_;
	std::vector<std::string> keywords_;
	std::vector<TypeInfo> types_;
	std::vector<DunderInfo> dunders_;
	std::vector<NamedDoc> directives_, codes_;
	std::map<std::string, std::string> keywordDocs_;
	std::vector<YmmLibrary> ymmLibs_;
	std::vector<BuiltinFn> fns_;
	std::map<std::string, std::vector<BuiltinMethod>> methods_;
};

std::string lower(std::string s);

} // namespace ymm
