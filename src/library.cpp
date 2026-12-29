#include "library.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <regex>
#include <set>
#include <sstream>

namespace ymm {
using json = nlohmann::json;
namespace fs = std::filesystem;

extern const char *kBuiltinsJson; // generated from data/builtins.json by CMake

std::string lower(std::string s) {
	for (auto &c : s) c = (char)std::tolower((unsigned char)c);
	return s;
}

static std::string str(const json &j, const char *k) {
	auto it = j.find(k);
	if (it == j.end()) return "";
	if (it->is_string()) return it->get<std::string>();
	if (it->is_null()) return "";
	return it->dump();
}

static std::string trimWs(const std::string &s) {
	size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
	return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

Param parseParamText(const std::string &text) {
	Param p;
	std::string t = trimWs(text);
	for (const char *m : {"@const ", "@", "$", "const "}) {
		size_t n = std::char_traits<char>::length(m);
		if (t.compare(0, n, m) == 0 && t.size() > n) { p.mods = m; t = trimWs(t.substr(n)); break; }
	}
	if (!t.empty() && t[0] == '*') { p.variadic = p.optional = true; t = trimWs(t.substr(1)); }
	size_t i = 0;
	while (i < t.size() && (std::isalnum((unsigned char)t[i]) || t[i] == '_')) i++;
	size_t j = i;
	while (j < t.size() && t[j] == ' ') j++;
	std::string rest = t;
	if (i > 0 && j < t.size() && t[j] == ':') { p.name = t.substr(0, i); rest = trimWs(t.substr(j + 1)); }
	else if (i > 0 && i == t.size() && p.variadic) { p.name = t; rest = ""; } // `*values`
	// a default: the first " = " outside quotes and brackets
	int depth = 0;
	char q = 0;
	for (size_t k = 0; k < rest.size(); k++) {
		char c = rest[k];
		if (q) { if (c == '\\') k++; else if (c == q) q = 0; continue; }
		if (c == '"' || c == '\'') q = c;
		else if (c == '[' || c == '(') depth++;
		else if (c == ']' || c == ')') depth--;
		else if (c == '=' && depth == 0 && k > 0 && rest[k - 1] == ' ') {
			p.defaultText = trimWs(rest.substr(k + 1));
			rest = trimWs(rest.substr(0, k));
			p.optional = true;
			break;
		}
	}
	if (!rest.empty() && rest.back() == '?') { p.optional = true; rest.pop_back(); }
	p.type = rest;
	return p;
}

std::string Callable::label(const std::string &qualifier) const {
	std::string s = qualifier.empty() ? name : qualifier + "." + name;
	s += '(';
	for (size_t i = 0; i < params.size(); i++) {
		if (i) s += ", ";
		s += params[i].mods + (params[i].variadic ? "*" : "") + params[i].name + (params[i].optional && !params[i].variadic && params[i].defaultText.empty() ? "?" : "");
		if (!params[i].type.empty()) s += ": " + params[i].type;
		if (!params[i].defaultText.empty()) s += " = " + params[i].defaultText;
	}
	s += ')';
	if (!returns.empty()) s += " -> " + returns;
	return s;
}

static Callable parseCallable(const json &j) {
	Callable c;
	c.name = str(j, "name");
	c.returns = str(j, "returns");
	c.doc = str(j, "doc");
	c.sig = str(j, "sig");
	c.isStatic = j.value("static", false);
	if (j.contains("params") && j["params"].is_array())
		for (auto &p : j["params"]) {
			Param q;
			q.name = str(p, "name");
			q.type = str(p, "type");
			q.optional = p.value("optional", false);
			q.variadic = p.value("variadic", false);
			q.ref = p.value("ref", false);
			if (q.ref) q.mods = "@";
			c.params.push_back(q);
		}
	return c;
}

static std::vector<Callable> parseCallables(const json &j, const char *key) {
	std::vector<Callable> v;
	if (j.contains(key) && j[key].is_array())
		for (auto &x : j[key]) v.push_back(parseCallable(x));
	return v;
}

// "fields x, y;" or "fields r, g, b, a." in a class doc
static std::vector<std::string> fieldsFromDoc(const std::string &doc) {
	std::vector<std::string> out;
	static const std::regex re(R"(\bfields:?\s+([A-Za-z_][A-Za-z_0-9]*(?:\s*(?:,|and)\s*[A-Za-z_][A-Za-z_0-9]*)*)\s*(?:[;.(]|$))");
	std::smatch m;
	if (std::regex_search(doc, m, re)) {
		std::string list = m[1];
		static const std::regex id(R"([A-Za-z_][A-Za-z_0-9]*)");
		for (auto it = std::sregex_iterator(list.begin(), list.end(), id); it != std::sregex_iterator(); ++it)
			if (it->str() != "and") out.push_back(it->str());
	}
	return out;
}


// ---- signature rows: "@Mod.f(int, float?) -> int", "Mod.Class.m(*T) -> R" (see y---lang/docs/libraries.md) ----------

static std::vector<std::string> splitTop(const std::string &s, char sep) {
	std::vector<std::string> out;
	int depth = 0;
	std::string cur;
	char quote = 0;
	for (size_t k = 0; k < s.size(); k++) {
		char ch = s[k];
		if (quote) { cur += ch; if (ch == '\\' && k + 1 < s.size()) cur += s[++k]; else if (ch == quote) quote = 0; continue; }
		if (ch == '"' || ch == '\'') { quote = ch; cur += ch; continue; }
		if (ch == '[' || ch == '(') depth++;
		if (ch == ']' || ch == ')') depth--;
		if (ch == sep && depth == 0) { out.push_back(cur); cur.clear(); continue; }
		cur += ch;
	}
	if (!cur.empty() || !out.empty()) out.push_back(cur);
	return out;
}
static std::string trimSp(std::string x) {
	size_t a = x.find_first_not_of(" \t"), b = x.find_last_not_of(" \t");
	return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
}
std::vector<std::string> splitParamList(const std::string &s) { return splitTop(s, ','); }

struct Row {
	bool at = false; // a leading '@': a module function, a static function or a constructor
	std::vector<std::string> path; // Mod, [Class], name
	Callable fn;
};

static bool parseRow(const std::string &row0, Row &out) {
	std::string row = trimSp(row0);
	if (row.empty()) return false;
	if (row[0] == '@') { out.at = true; row.erase(0, 1); }
	size_t open = row.find('(');
	if (open == std::string::npos) return false;
	int depth = 0;
	size_t close = std::string::npos;
	for (size_t i = open; i < row.size(); i++) {
		if (row[i] == '(' || row[i] == '[') depth++;
		else if (row[i] == ')' || row[i] == ']') { if (--depth == 0) { close = i; break; } }
	}
	if (close == std::string::npos) return false;
	std::string head = row.substr(0, open), rest = trimSp(row.substr(close + 1));
	for (auto &seg : splitTop(head, '.')) out.path.push_back(trimSp(seg));
	if (out.path.size() < 2 || out.path.size() > 3) return false;
	out.fn.name = out.path.back();
	if (rest.compare(0, 2, "->") == 0) out.fn.returns = trimSp(rest.substr(2));
	int n = 0;
	for (auto &a : splitTop(row.substr(open + 1, close - open - 1), ',')) {
		std::string t = trimSp(a);
		if (t.empty()) continue;
		Param p = parseParamText(t);
		++n;
		if (p.name.empty()) { // an older row: only types
			p.name = "arg" + std::to_string(n);
			if (t[0] == '*') { p.variadic = p.optional = true; t = trimSp(t.substr(1)); }
			else if (!t.empty() && t.back() == '?') { p.optional = true; t.pop_back(); }
			p.type = t;
		}
		out.fn.params.push_back(p);
	}
	out.fn.sig = row0;
	return true;
}

// rows add what the structured lists do not have (the kit writes both; a hand-written ylib.json only rows)
static void addRows(Module &m, const json &rows) {
	if (!rows.is_array()) return;
	for (auto &r : rows) {
		Row w;
		if (!r.is_string() || !parseRow(r.get<std::string>(), w)) continue;
		if (lower(w.path[0]) != lower(m.name)) continue;
		if (w.path.size() == 2) {
			if (m.cls(w.path[1])) { // a constructor: the module name, the class name
				ClassDef *c = nullptr;
				for (auto &k : m.classes) if (k.name == w.path[1]) c = &k;
				if (c && !c->hasCtor) { c->hasCtor = true; c->ctor = w.fn; c->ctor.name = c->name; }
			} else if (!m.function(w.path[1])) m.functions.push_back(w.fn);
			continue;
		}
		ClassDef *c = nullptr;
		for (auto &k : m.classes) if (k.name == w.path[1]) c = &k;
		if (!c) { m.classes.push_back(ClassDef{}); c = &m.classes.back(); c->name = w.path[1]; }
		w.fn.isStatic = w.at;
		if (w.at) { if (!c->staticFn(w.fn.name)) c->statics.push_back(w.fn); }
		else if (!c->method(w.fn.name)) c->methods.push_back(w.fn);
	}
}

std::unique_ptr<Module> Library::parseModule(const std::string &text, const std::string &source) {
	json j = json::parse(text, nullptr, false);
	if (!j.is_object()) return nullptr;
	// a ylib.json manifest names its module `module` (kit) or only `name` (the index name)
	std::string modName = j.contains("module") && j["module"].is_string() ? j["module"].get<std::string>() : "";
	if (modName.empty() && j.contains("name") && j["name"].is_string() && (j.contains("signatures") || j.contains("kind"))) modName = j["name"].get<std::string>();
	if (modName.empty()) return nullptr;
	auto m = std::make_unique<Module>();
	m->name = modName;
	m->kind = str(j, "kind");
	m->version = str(j, "version");
	m->entry = str(j, "entry");
	m->doc = str(j, "doc");
	if (m->doc.empty()) m->doc = str(j, "description");
	m->source = source;
	m->functions = parseCallables(j, "functions");
	if (j.contains("types") && j["types"].is_array())
		for (auto &v : j["types"]) m->typeNames.push_back({str(v, "name"), str(v, "type"), str(v, "doc"), false});
	if (j.contains("values") && j["values"].is_array())
		for (auto &v : j["values"]) m->values.push_back({str(v, "name"), str(v, "type"), str(v, "doc"), false});
	if (j.contains("enums") && j["enums"].is_array())
		for (auto &e : j["enums"]) {
			EnumDef d;
			d.name = str(e, "name");
			d.doc = str(e, "doc");
			if (e.contains("members") && e["members"].is_array())
				for (auto &mm : e["members"]) {
					if (mm.is_array() && !mm.empty())
						d.members.push_back({mm[0].is_string() ? mm[0].get<std::string>() : mm[0].dump(), mm.size() > 1 ? (mm[1].is_string() ? mm[1].get<std::string>() : mm[1].dump()) : ""});
					else if (mm.is_string()) d.members.push_back({mm.get<std::string>(), ""});
				}
			m->enums.push_back(d);
		}
	if (j.contains("classes") && j["classes"].is_array())
		for (auto &c : j["classes"]) {
			ClassDef d;
			d.name = str(c, "name");
			d.doc = str(c, "doc");
			d.parent = str(c, "parent");
			if (c.contains("constructor") && c["constructor"].is_object()) {
				d.hasCtor = true;
				d.ctor = parseCallable(c["constructor"]);
				if (d.ctor.name.empty()) d.ctor.name = d.name;
			}
			d.methods = parseCallables(c, "methods");
			d.statics = parseCallables(c, "statics");
			if (c.contains("constants") && c["constants"].is_array())
				for (auto &v : c["constants"]) d.constants.push_back({str(v, "name"), str(v, "type"), str(v, "doc"), false});
			if (c.contains("properties") && c["properties"].is_array())
				for (auto &v : c["properties"]) d.properties.push_back({str(v, "name"), str(v, "type"), str(v, "doc"), v.value("readonly", false)});
			for (auto &st : d.statics) st.isStatic = true;
			d.fields = fieldsFromDoc(d.doc);
			m->classes.push_back(std::move(d));
		}
	if (j.contains("signatures")) addRows(*m, j["signatures"]);
	return m;
}

const Callable *ClassDef::method(const std::string &n) const {
	for (auto &m : methods) if (m.name == n) return &m;
	return nullptr;
}
const Callable *ClassDef::staticFn(const std::string &n) const {
	for (auto &m : statics) if (m.name == n) return &m;
	return nullptr;
}
const Callable *Module::function(const std::string &n) const {
	for (auto &m : functions) if (m.name == n) return &m;
	return nullptr;
}
const ClassDef *Module::cls(const std::string &n) const {
	for (auto &m : classes) if (m.name == n) return &m;
	return nullptr;
}
const EnumDef *Module::enumDef(const std::string &n) const {
	for (auto &m : enums) if (m.name == n) return &m;
	return nullptr;
}
const ValueDef *Module::typeName(const std::string &n) const {
	for (auto &m : typeNames) if (m.name == n) return &m;
	return nullptr;
}
const ValueDef *Module::value(const std::string &n) const {
	for (auto &m : values) if (m.name == n) return &m;
	return nullptr;
}

Library::Library() {
	json j = json::parse(kBuiltinsJson, nullptr, false);
	if (!j.is_object()) return;
	for (auto &k : j["keywords"]) keywords_.push_back(k.get<std::string>());
	for (auto &f : j["functions"]) {
		BuiltinFn b{str(f, "name"), str(f, "sig"), str(f, "doc"), {}};
		if (f.contains("sigs") && f["sigs"].is_array())
			for (auto &x : f["sigs"]) b.sigs.push_back(x.get<std::string>());
		if (b.sigs.empty()) b.sigs.push_back(b.sig);
		fns_.push_back(b);
	}
	if (j.contains("methods") && j["methods"].is_object())
		for (auto &kv : j["methods"].items())
			for (auto &m : kv.value()) {
				BuiltinMethod bm;
				bm.recv = str(m, "recv");
				bm.name = str(m, "name");
				bm.returns = str(m, "returns");
				bm.mutates = m.value("mutates", false);
				if (m.contains("params") && m["params"].is_array())
					for (auto &p : m["params"]) bm.params.push_back(p.get<std::string>());
				else bm.typed = false;
				methods_[kv.key()].push_back(bm);
			}
	if (j.contains("types"))
		for (auto &t : j["types"]) types_.push_back({str(t, "name"), str(t, "doc"), t.value("generic", false)});
	if (j.contains("dunders"))
		for (auto &t : j["dunders"]) dunders_.push_back({str(t, "name"), str(t, "kind"), str(t, "doc")});
	if (j.contains("directives"))
		for (auto &t : j["directives"]) directives_.push_back({str(t, "name"), str(t, "doc"), ""});
	if (j.contains("codes"))
		for (auto &t : j["codes"]) codes_.push_back({str(t, "code"), str(t, "doc"), str(t, "name")});
	if (j.contains("keyword_docs") && j["keyword_docs"].is_object())
		for (auto &kv : j["keyword_docs"].items()) keywordDocs_[kv.key()] = kv.value().get<std::string>();
	for (auto &m : j["modules"]) {
		auto mod = parseModule(m.dump(), "builtin");
		if (mod) builtinMods_[lower(mod->name)] = std::move(mod);
	}
}

// how much a description says: a directory's rich <Module>.json beats its thin ylib.json manifest
static size_t richness(const Module &m) {
	size_t n = m.functions.size() + m.values.size() + m.enums.size();
	for (auto &c : m.classes) n += 1 + c.methods.size() + c.statics.size() + c.properties.size();
	return n;
}

void Library::scan(const std::vector<std::string> &dirs) {
	mods_.clear();
	ymmLibs_.clear();
	std::error_code ec;
	std::set<std::string> seenDirs;
	std::map<std::string, int> owner; // module -> index of the directory that supplied it
	int di = 0;
	for (auto &d : dirs) {
		di++;
		if (d.empty() || !fs::is_directory(d, ec)) continue;
		std::string canon = fs::weakly_canonical(d, ec).string();
		if (!seenDirs.insert(canon).second) continue;
		// installed libraries written in y--: <name>.ymm and <name>/<name>.ymm, in the `ymm` folder of a library directory
		fs::path ymmDir = fs::path(d) / "ymm";
		if (fs::is_directory(ymmDir, ec)) {
			for (auto it = fs::directory_iterator(ymmDir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
				std::string name = it->path().stem().string();
				if (it->is_regular_file(ec) && it->path().extension() == ".ymm") ymmLibs_.push_back({name, it->path().string()});
				else if (it->is_directory(ec)) {
					fs::path inner = it->path() / (it->path().filename().string() + ".ymm");
					if (fs::exists(inner, ec)) ymmLibs_.push_back({it->path().filename().string(), inner.string()});
				}
			}
		}
		for (auto it = fs::directory_iterator(d, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
			if (it->path().extension() != ".json" || !it->is_regular_file(ec)) continue;
			std::ifstream f(it->path());
			std::stringstream ss;
			ss << f.rdbuf();
			auto m = parseModule(ss.str(), it->path().string());
			if (!m) continue;
			std::string key = lower(m->name);
			auto have = mods_.find(key);
			if (have == mods_.end()) { owner[key] = di; mods_[key] = std::move(m); }
			else if (owner[key] == di && richness(*m) > richness(*have->second)) have->second = std::move(m);
		}
	}
	std::sort(ymmLibs_.begin(), ymmLibs_.end(), [](const YmmLibrary &a, const YmmLibrary &b) { return a.name < b.name; });
	ymmLibs_.erase(std::unique(ymmLibs_.begin(), ymmLibs_.end(), [](const YmmLibrary &a, const YmmLibrary &b) { return a.name == b.name; }), ymmLibs_.end());
}

const TypeInfo *Library::typeInfo(const std::string &n) const {
	for (auto &t : types_) if (t.name == n) return &t;
	return nullptr;
}
const DunderInfo *Library::dunder(const std::string &n) const {
	for (auto &t : dunders_) if (t.name == n) return &t;
	return nullptr;
}
const NamedDoc *Library::directive(const std::string &n) const {
	for (auto &t : directives_) if (t.name == n) return &t;
	return nullptr;
}
const NamedDoc *Library::code(const std::string &c) const {
	for (auto &t : codes_) if (t.name == c) return &t;
	return nullptr;
}

const Module *Library::find(const std::string &name) const {
	auto k = lower(name);
	auto it = mods_.find(k);
	if (it != mods_.end()) return it->second.get();
	auto b = builtinMods_.find(k);
	return b == builtinMods_.end() ? nullptr : b->second.get();
}

std::vector<const Module *> Library::modules() const {
	std::vector<const Module *> v;
	for (auto &p : mods_) v.push_back(p.second.get());
	for (auto &p : builtinMods_) if (!mods_.count(p.first)) v.push_back(p.second.get());
	return v;
}

const BuiltinFn *Library::builtinFn(const std::string &n) const {
	for (auto &f : fns_) if (f.name == n) return &f;
	return nullptr;
}

} // namespace ymm
