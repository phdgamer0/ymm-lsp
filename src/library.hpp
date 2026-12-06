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
	bool optional = false, variadic = false;
};

struct Callable {
	std::string name, returns, doc, sig;
	std::vector<Param> params;
	// "Raylib.Vector2.add(x: float, y?: float) -> Vector2" built from the parts
	std::string label(const std::string &qualifier = "") const;
};

struct EnumDef {
	std::string name, doc;
	std::vector<std::pair<std::string, std::string>> members; // name, value text
};

struct ValueDef {
	std::string name, type, doc;
};

struct ClassDef {
	std::string name, doc, parent;
	bool hasCtor = false;
	Callable ctor;
	std::vector<Callable> methods, statics;
	std::vector<ValueDef> constants;
	std::vector<std::string> fields; // from the doc text "fields a, b"
	const Callable *method(const std::string &n) const;
	const Callable *staticFn(const std::string &n) const;
};

struct Module {
	std::string name, doc, source; // source: file path or "builtin"
	std::vector<Callable> functions;
	std::vector<ValueDef> values;
	std::vector<EnumDef> enums;
	std::vector<ClassDef> classes;
	const Callable *function(const std::string &n) const;
	const ClassDef *cls(const std::string &n) const;
	const EnumDef *enumDef(const std::string &n) const;
	const ValueDef *value(const std::string &n) const;
};

// a method of a built-in value: one overload; types use variables T K V U W bound from the receiver pattern
struct BuiltinMethod {
	std::string recv, name, returns; // recv: "list[T]", "seq[T]", "dict[K, V]", "str", ...
	std::vector<std::string> params; // type texts; "T?" optional, "*T" repeated
	bool typed = true, mutates = false;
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
	std::vector<BuiltinFn> fns_;
	std::map<std::string, std::vector<BuiltinMethod>> methods_;
};

std::string lower(std::string s);

} // namespace ymm
