#include "library.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <regex>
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

std::string Callable::label(const std::string &qualifier) const {
	std::string s = qualifier.empty() ? name : qualifier + "." + name;
	s += "(";
	for (size_t i = 0; i < params.size(); i++) {
		if (i) s += ", ";
		s += params[i].mods + (params[i].variadic ? "*" : "") + params[i].name + (params[i].optional && !params[i].variadic ? "?" : "");
		if (!params[i].type.empty()) s += ": " + params[i].type;
	}
	s += ")";
	if (!returns.empty()) s += " -> " + returns;
	return s;
}

static Callable parseCallable(const json &j) {
	Callable c;
	c.name = str(j, "name");
	c.returns = str(j, "returns");
	c.doc = str(j, "doc");
	c.sig = str(j, "sig");
	if (j.contains("params") && j["params"].is_array())
		for (auto &p : j["params"]) {
			Param q;
			q.name = str(p, "name");
			q.type = str(p, "type");
			q.optional = p.value("optional", false);
			q.variadic = p.value("variadic", false);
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

std::unique_ptr<Module> Library::parseModule(const std::string &text, const std::string &source) {
	json j = json::parse(text, nullptr, false);
	if (!j.is_object() || !j.contains("module") || !j["module"].is_string()) return nullptr;
	auto m = std::make_unique<Module>();
	m->name = j["module"].get<std::string>();
	m->doc = str(j, "doc");
	m->source = source;
	m->functions = parseCallables(j, "functions");
	if (j.contains("values") && j["values"].is_array())
		for (auto &v : j["values"]) m->values.push_back({str(v, "name"), str(v, "type"), str(v, "doc")});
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
				for (auto &v : c["constants"]) d.constants.push_back({str(v, "name"), str(v, "type"), str(v, "doc")});
			d.fields = fieldsFromDoc(d.doc);
			m->classes.push_back(std::move(d));
		}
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
	for (auto &m : j["modules"]) {
		auto mod = parseModule(m.dump(), "builtin");
		if (mod) builtinMods_[lower(mod->name)] = std::move(mod);
	}
}

void Library::scan(const std::vector<std::string> &dirs) {
	mods_.clear();
	std::error_code ec;
	for (auto &d : dirs) {
		if (d.empty() || !fs::is_directory(d, ec)) continue;
		for (auto it = fs::directory_iterator(d, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
			if (it->path().extension() != ".json" || !it->is_regular_file(ec)) continue;
			std::ifstream f(it->path());
			std::stringstream ss;
			ss << f.rdbuf();
			auto m = parseModule(ss.str(), it->path().string());
			if (m && !mods_.count(lower(m->name))) mods_[lower(m->name)] = std::move(m);
		}
	}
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
