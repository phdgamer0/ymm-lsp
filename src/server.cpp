#include "server.hpp"
#include "format.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifndef YMM_LSP_VERSION
#define YMM_LSP_VERSION "0.3.0"
#endif

namespace ymm {
namespace fs = std::filesystem;

// ---- small helpers ---------------------------------------------------------------------------------

std::string uriToPath(const std::string &uri, bool windows) {
	if (uri.rfind("file://", 0) != 0) return "";
	std::string p = uri.substr(7), out;
	for (size_t i = 0; i < p.size(); i++) {
		if (p[i] == '%' && i + 2 < p.size() + 0 && std::isxdigit((unsigned char)p[i + 1]) && std::isxdigit((unsigned char)p[i + 2])) {
			out += (char)std::stoi(p.substr(i + 1, 2), nullptr, 16);
			i += 2;
		} else out += p[i];
	}
	if (!windows) return out;
	// file:///c%3A/Users/x is C:\Users\x (VS Code writes a lower-case drive and %3A); file://host/share/x is \\host\share\x
	if (out.rfind("localhost/", 0) == 0) out.erase(0, 9);
	if (out.size() >= 3 && out[0] == '/' && std::isalpha((unsigned char)out[1]) && out[2] == ':') {
		out.erase(0, 1);
		out[0] = (char)std::toupper((unsigned char)out[0]);
	} else if (!out.empty() && out[0] != '/') out = "//" + out;
	std::replace(out.begin(), out.end(), '/', '\\');
	return out;
}

std::string pathToUri(const std::string &path, bool windows) {
	static const char *hex = "0123456789ABCDEF";
	std::string out = "file://", q = path;
	if (windows) { // the spelling VS Code uses, so that an open document and a location we report are the same string
		std::replace(q.begin(), q.end(), '\\', '/');
		if (q.size() >= 2 && std::isalpha((unsigned char)q[0]) && q[1] == ':') q = "/" + std::string(1, (char)std::tolower((unsigned char)q[0])) + q.substr(1);
		else if (q.rfind("//", 0) == 0) q.erase(0, 2); // \\host\share: the host is the URI's authority
	}
	for (unsigned char c : q) {
		if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
		else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
	}
	return out;
}

// how paths and URIs are compared: Windows paths ignore case and take both slashes; elsewhere the text itself
// shortcut: only ASCII letters are folded, use CharLowerBuffW when somebody opens one file under two spellings of an accented name
static std::string pathKey(std::string p) {
#ifdef _WIN32
	for (auto &c : p) c = c == '/' ? '\\' : (char)std::tolower((unsigned char)c);
#endif
	return p;
}
static std::string docKey(const std::string &uri) {
#ifdef _WIN32
	std::string p = uriToPath(uri);
	if (!p.empty()) return pathKey(p);
#endif
	return uri;
}

#ifdef _WIN32
static const char kListSep = ';';
static const std::string kSlashes = "/\\";
#else
static const char kListSep = ':';
static const std::string kSlashes = "/";
#endif

// `p` itself if it is a program we can run; on Windows also `p` + ".exe"; "" otherwise
static std::string asExecutable(const std::string &p) {
	if (p.empty()) return "";
#ifdef _WIN32
	std::error_code ec;
	for (const std::string &c : {p, p + ".exe"}) {
		fs::path f(c);
		std::string e = f.extension().string();
		for (auto &ch : e) ch = (char)std::tolower((unsigned char)ch);
		if ((e == ".exe" || e == ".com") && fs::is_regular_file(f, ec)) return c;
	}
	return "";
#else
	struct stat st;
	return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(p.c_str(), X_OK) == 0 ? p : "";
#endif
}

// yenv's folder: $YENV_HOME, or ~/.yenv (as in yenv and ymm); "" when neither is known
static std::string yenvDir() {
	if (const char *y = std::getenv("YENV_HOME")) if (*y) return y;
	const char *h = std::getenv("HOME");
#ifdef _WIN32
	if (const char *u = std::getenv("USERPROFILE")) if (*u) h = u; // as in yenv: USERPROFILE first on Windows
#endif
	return h && *h ? std::string(h) + "/.yenv" : "";
}

static std::string inPath(const std::string &name) {
	if (name.find_first_of(kSlashes) != std::string::npos || (kListSep == ';' && name.find(':') != std::string::npos)) return asExecutable(name);
	const char *e = std::getenv("PATH");
	std::stringstream ss(e ? e : "");
	std::string dir;
	while (std::getline(ss, dir, kListSep)) {
		if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') dir = dir.substr(1, dir.size() - 2); // Windows allows quotes in PATH
		if (dir.empty()) continue;
		std::string c = asExecutable(dir + "/" + name);
		if (!c.empty()) return c;
	}
	return "";
}

std::string findCompiler(const std::string &configured) {
	if (!configured.empty()) {
		std::string p = inPath(configured);
		if (!p.empty()) return p;
	}
	if (const char *e = std::getenv("YMM")) {
		std::string p = inPath(e);
		if (!p.empty()) return p;
	}
	std::string p = inPath("ymm");
	if (!p.empty()) return p;
	const std::string yenv = yenvDir();
	if (!yenv.empty()) {
		for (const char *n : {"ymm", "y_lang_new"}) {
			std::string c = asExecutable(yenv + "/bin/" + n);
			if (!c.empty()) return c;
		}
	}
	return "";
}

// settings may arrive flat ("ymm.path") or nested ({"ymm": {"path": ...}})
static const json *setting(const json &s, const std::string &dotted) {
	auto it = s.find(dotted);
	if (it != s.end()) return &*it;
	const json *cur = &s;
	std::stringstream ss(dotted);
	std::string part;
	while (std::getline(ss, part, '.')) {
		if (!cur->is_object() || !cur->contains(part)) return nullptr;
		cur = &(*cur)[part];
	}
	return cur;
}

static bool isIdChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// ---- transport helpers ------------------------------------------------------------------------------

void Server::reply(const json &id, const json &result) { send_({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}); }
void Server::replyError(const json &id, int code, const std::string &msg) {
	send_({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", msg}}}});
}
void Server::notify(const std::string &method, const json &params) {
	send_({{"jsonrpc", "2.0"}, {"method", method}, {"params", params}});
}

Doc *Server::doc(const std::string &uri) {
	auto it = docs_.find(docKey(uri));
	return it == docs_.end() ? nullptr : it->second.get();
}

json Server::range(const Doc &d, int line, int byteCol, int endLine, int endByteCol) const {
	return {{"start", {{"line", line}, {"character", d.utf16Col(line, byteCol)}}},
		{"end", {{"line", endLine}, {"character", d.utf16Col(endLine, endByteCol)}}}};
}
json Server::loc(const Doc &d, int line, int byteCol, int endCol, const std::string &uri) const {
	return {{"uri", uri}, {"range", range(d, line, byteCol, line, endCol)}};
}

// ---- settings and libraries --------------------------------------------------------------------------

void Server::applySettings(const json &s) {
	if (!s.is_object()) return;
	if (auto *p = setting(s, "ymm.path"); p && p->is_string()) settings_.path = p->get<std::string>();
	if (auto *p = setting(s, "ymm.libraryPaths"); p && p->is_array()) {
		settings_.libraryPaths.clear();
		for (auto &x : *p) if (x.is_string()) settings_.libraryPaths.push_back(x.get<std::string>());
	}
	if (auto *p = setting(s, "ymm.defines"); p && p->is_array()) {
		settings_.defines.clear();
		for (auto &x : *p) if (x.is_string()) settings_.defines.push_back(x.get<std::string>());
	}
	if (auto *p = setting(s, "ymm.release"); p && p->is_boolean()) settings_.release = p->get<bool>();
	if (auto *p = setting(s, "ymm.diagnostics.onType"); p && p->is_boolean()) settings_.onType = p->get<bool>();
	compiler_ = findCompiler(settings_.path);
	scanLibraries();
}

void Server::scanLibraries() {
	// the first directory that has a module wins: settings, YMM_LIB_PATH and the workspace before the installed ones
	std::vector<std::string> dirs;
	for (auto &p : settings_.libraryPaths) dirs.push_back(p);
	if (const char *e = std::getenv("YMM_LIB_PATH")) {
		std::stringstream ss(e);
		std::string d;
		while (std::getline(ss, d, kListSep)) dirs.push_back(d);
	}
	// the places `import` and the strict checker look: ./, build/ (relative to the program), then the workspace's own lib and docs
	std::set<std::string> roots(folders_.begin(), folders_.end());
	for (auto &p : docs_) {
		std::string path = p.second->path;
		if (!path.empty()) roots.insert(fs::path(path).parent_path().string());
	}
	for (auto &f : roots)
		for (const char *sub : {"", "build", "lib", "docs"}) dirs.push_back(sub[0] ? f + "/" + sub : f);
	if (const std::string yenv = yenvDir(); !yenv.empty()) dirs.push_back(yenv + "/lib");
	lib_.scan(dirs);
	lastScan_ = std::chrono::steady_clock::now();
}

// ---- diagnostics -------------------------------------------------------------------------------------

void Server::scheduleDiagnostics(const std::string &uri, bool immediately) {
	auto now = std::chrono::steady_clock::now();
	due_[docKey(uri)] = immediately ? now : now + std::chrono::milliseconds(400);
}

json Server::toLspDiag(const Doc &d, const Diag &g) const {
	int line = std::min(g.line, std::max(0, (int)d.lineStarts.size() - 1));
	int col = std::min(g.col, d.lineLength(line));
	int end = std::min(col + g.length, d.lineLength(line));
	if (end <= col) end = std::min(col + 1, d.lineLength(line));
	std::string msg = g.message;
	for (auto &n : g.notes) msg += "\n" + n;
	json j = {{"range", range(d, line, col, line, end)}, {"severity", g.severity}, {"code", g.code}, {"source", "ymm"}, {"message", msg}};
	if (g.name == "unused-variable") j["tags"] = {1}; // Unnecessary
	return j;
}

// ---- argument types the compiler does not check yet ------------------------------------------------

// base of a type text: "list[int]" -> "list", "function(x) -> int" -> "function", "Raylib.Window" -> "Window"
static std::string typeBase(std::string t) {
	while (!t.empty() && (t.back() == '?' || t.back() == ' ')) t.pop_back();
	size_t a = t.find_first_not_of(" @$");
	t = a == std::string::npos ? "" : t.substr(a);
	if (t.compare(0, 6, "const ") == 0) t = t.substr(6);
	size_t cut = t.find_first_of("[(");
	if (cut != std::string::npos) t = t.substr(0, cut);
	size_t dot = t.rfind('.');
	if (dot != std::string::npos) t = t.substr(dot + 1);
	if (t == "string") t = "str";
	if (t == "dictionary") t = "dict";
	if (t == "lambda") t = "function";
	return t;
}

static std::vector<std::string> typeAlternatives(const std::string &t) {
	std::vector<std::string> out;
	int depth = 0;
	std::string cur;
	for (char ch : t) {
		if (ch == '[' || ch == '(') depth++;
		if (ch == ']' || ch == ')') depth--;
		if (ch == '|' && depth == 0) { out.push_back(cur); cur.clear(); continue; }
		cur += ch;
	}
	out.push_back(cur);
	return out;
}

// a `define type` name (written here, imported by name, from `Types`, qualified by a file import): the editor does not expand it, so it takes anything
static bool isTypeNameText(const Doc &d, const std::string &alt) {
	std::string a = alt;
	size_t b = a.find_first_not_of(" @$"), cut = a.find_first_of("[(");
	a = b == std::string::npos ? "" : a.substr(b, cut == std::string::npos ? std::string::npos : cut - b);
	while (!a.empty() && a.back() == ' ') a.pop_back();
	if (a.compare(0, 6, "const ") == 0) a = a.substr(6);
	size_t dot = a.find('.');
	if (dot != std::string::npos) { // `m.Size` after `import "m.ymm"`, `Types.Number`
		std::string q = a.substr(0, dot);
		for (auto &im : d.imports)
			if (im.names.empty() && !im.star && (im.module == q || fs::path(im.module).stem() == q)) return im.isFile || q == "Types";
		return false;
	}
	for (auto &sy : d.syms)
		if (sy.kind == SymKind::TypeName && sy.name == a) return true;
	for (auto &im : d.imports) {
		if (std::find(im.names.begin(), im.names.end(), a) != im.names.end() && (im.isFile || im.module == "Types")) return true;
		if (im.star && (im.isFile || im.module == "Types")) return true; // names unknown here: leave the check to the compiler
	}
	return false;
}

// false only when the argument's type is known and none of the parameter's types takes it
static bool accepts(const Library &lib, const Resolver &r, const Doc &d, const Target &arg, const std::string &param) {
	if (param.empty() || param.find("function(") == 0) return true;
	std::vector<std::string> argNames; // the argument's type and, for objects, its parents
	if (arg.kind == Target::PrimT) {
		if (arg.name.find('|') != std::string::npos && arg.name.find("function(") != 0) return true; // a union: unsure
		argNames.push_back(typeBase(arg.name));
	} else if (arg.kind == Target::ObjectT) {
		if (arg.cls) {
			const ClassDef *c = arg.cls;
			for (int k = 0; c && k < 8; k++) { argNames.push_back(c->name); c = (c->parent.empty() || !arg.mod) ? nullptr : arg.mod->cls(c->parent); }
		} else if (arg.localClass >= 0) {
			int c = arg.localClass;
			for (int k = 0; c >= 0 && k < 8; k++) { argNames.push_back(d.syms[c].name); c = d.findClass(d.syms[c].parent); }
		}
	} else
		return true;
	if (argNames.empty()) return true;
	const std::string &a = argNames[0];
	if (a == "None" || a == "range" || a == "any" || a == "NoType" || a == "object" || a == "class") return true;
	(void)r;
	// a library enum is an int with a name: ints go both ways (the library checks the value)
	auto isEnum = [&](const std::string &n) {
		int lc = d.findClass(n);
		if (lc >= 0 && d.syms[lc].isEnum) return true;
		for (auto *m : lib.modules())
			if (m->enumDef(n)) return true;
		return false;
	};
	for (auto &alt : typeAlternatives(param)) {
		if (isTypeNameText(d, alt)) return true;
		std::string b = typeBase(alt);
		if (b.empty() || b == "any" || b == "NoType" || b == "object") return true;
		for (auto &n : argNames)
			if (n == b) return true;
		if ((a == "int" && isEnum(b)) || (isEnum(a) && (b == "int" || b == "float" || b == "num"))) return true;
		static const std::set<std::string> fixedInts = {"int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "byte"};
		auto isInt = [&](const std::string &n) { return n == "int" || n == "bool" || n == "bigint" || fixedInts.count(n) > 0; };
		auto isFloat = [](const std::string &n) { return n == "float" || n == "float32" || n == "float64"; };
		bool numA = isInt(a) || isFloat(a), numB = isInt(b) || isFloat(b) || b == "num";
		if (numA && numB) return true; // a bool is a number, a fixed-width int is an int; a whole float (2.0) is taken by an int parameter, a fractional one raises at run time
	}
	return false;
}

// is the token inside the braces of a `try: {...}`? A call there is often a deliberate mistake the program catches
static bool inTryBlock(const Doc &d, int idx) {
	int depth = 0;
	for (int k = idx - 1; k >= 1; k--) {
		if (d.code[k].is("}")) depth++;
		else if (d.code[k].is("{")) {
			if (depth > 0) { depth--; continue; }
			if (d.code[k - 1].is(":") && k >= 2 && d.code[k - 2].is("try")) return true;
		}
	}
	return false;
}

json Server::typeDiagnostics(const Doc &d) {
	json out = json::array();
	if (d.strict) return out; // the strict checker types every call itself (S0017, S0019, S0027): ymm -c reports it
	Resolver r(lib_, d);
	auto &c = d.code;
	int n = (int)c.size();
	for (int i = 1; i < n; i++) {
		if (!c[i].is("(") || c[i - 1].kind != Tok::Ident || c[i - 1].end != c[i].offset || (i > 1 && c[i - 2].is("function"))) continue;
		int m = r.matching(i);
		if (m < 0) continue;
		r.setExact(false);
		Target t = r.calleeAt(i - 1);
		if (t.kind != Target::FunctionT && t.kind != Target::ClassRef && t.kind != Target::LocalSymT) continue; // built-ins: no types
		if (c[i - 1].is("super")) continue; // super(): the parent, not a constructor call
		if (inTryBlock(d, i)) continue;
		if (t.mod && t.mod->source == "builtin") continue; // hand-written signatures of the language's own modules
		r.setExact(true);
		auto args = r.splitArgs(i, m);
		bool skip = false;
		for (auto &a : args) // keyword or spread arguments: leave the call to the language
			if (c[a.first].is("*") || c[a.first].is("**") || c[a.first].is("%") || (a.first + 1 <= a.second && c[a.first].kind == Tok::Ident && c[a.first + 1].is("="))) skip = true;
		if (skip) continue;
		// the callables to try: a function defined several times in the file is overloaded
		std::vector<Callable> cands;
		{
			Callable storage;
			const Callable *cc = r.callable(t, storage, (int)args.size());
			if (!cc) continue;
			if (t.kind == Target::ClassRef && t.cls && !t.cls->hasCtor) continue;
			if (t.kind == Target::LocalSymT && d.syms[t.localSym].kind != SymKind::Function && d.syms[t.localSym].kind != SymKind::Method) continue;
			cands.push_back(*cc);
			if (t.kind == Target::ClassRef && t.localClass >= 0) { // several constructors: overloads
				int owner = -1;
				for (int cls = t.localClass, k = 0; cls >= 0 && k < 8 && owner < 0; cls = d.findClass(d.syms[cls].parent), k++)
					for (auto &o : d.syms)
						if (o.owner == cls && o.kind == SymKind::Method && o.name == "__construct__") { owner = cls; break; }
				int seen = 0;
				for (auto &o : d.syms)
					if (o.owner == owner && o.kind == SymKind::Method && o.name == "__construct__" && seen++ > 0) cands.push_back(symCallable(o));
			}
			if (t.kind == Target::LocalSymT)
				for (size_t k = 0; k < d.syms.size(); k++) {
					auto &o = d.syms[k];
					auto &me = d.syms[t.localSym];
					if ((int)k != t.localSym && o.kind == me.kind && o.name == me.name && o.owner == me.owner) cands.push_back(symCallable(o));
				}
		}
		std::string fname = t.kind == Target::LocalSymT ? d.syms[t.localSym].name : (t.qualifier.empty() ? cands[0].name : t.qualifier + "." + cands[0].name);
		if (t.kind == Target::ClassRef) fname = t.name;
		auto rangeOf = [&](int a, int b) { return range(d, c[a].line, c[a].col, c[b].endLine, c[b].endCol); };
		struct Issue { int a, b; std::string msg; };
		std::vector<Target> argTypes;
		for (auto &a : args) argTypes.push_back(r.exprType(a.first, a.second));
		auto check = [&](const Callable &cc) {
			std::vector<Issue> iss;
			auto &ps = cc.params;
			int req = 0, max = 0;
			bool variadic = false;
			for (auto &p : ps) { if (p.variadic) variadic = true; else { max++; if (!p.optional) req++; } }
			if ((int)args.size() < req) {
				iss.push_back({i - 1, i - 1, fname + " needs " + std::to_string(req) + " argument" + (req == 1 ? "" : "s") + ", got " + std::to_string(args.size())});
				return iss;
			}
			if (!variadic && (int)args.size() > max) {
				iss.push_back({args[max].first, args.back().second, fname + " takes " + std::to_string(max) + " argument" + (max == 1 ? "" : "s") + ", got " + std::to_string(args.size())});
				return iss;
			}
			for (size_t k = 0; k < args.size() && !ps.empty(); k++) {
				auto &p = ps[std::min(k, ps.size() - 1)];
				if (k >= ps.size() && !p.variadic) break;
				if (p.ref) continue; // `@x`: the library assigns through it; the argument's type is the variable's own
				if (accepts(lib_, r, d, argTypes[k], p.type)) continue;
				std::string got = argTypes[k].kind == Target::PrimT ? argTypes[k].name : r.typeName(argTypes[k]);
				iss.push_back({args[k].first, args[k].second, "argument " + std::to_string(k + 1) + " (" + p.name + ") of " + fname + " must be " + p.type + ", not " + got});
			}
			return iss;
		};
		std::vector<Issue> first;
		bool fits = false;
		for (size_t k = 0; k < cands.size() && !fits; k++) {
			auto iss = check(cands[k]);
			if (iss.empty()) fits = true;
			else if (k == 0) first = iss;
		}
		if (fits) continue;
		if (cands.size() > 1) { // no overload takes these arguments: one message at the call
			out.push_back({{"range", rangeOf(i - 1, m)}, {"severity", 1}, {"code", "type-mismatch"}, {"source", "ymm-lsp"},
			               {"message", "no definition of " + fname + " takes these arguments (" + first[0].msg + ")"}});
			continue;
		}
		for (auto &is : first)
			out.push_back({{"range", rangeOf(is.a, is.b)}, {"severity", 1}, {"code", "type-mismatch"}, {"source", "ymm-lsp"}, {"message", is.msg}});
	}
	return out;
}

void Server::publishDiagnostics(Doc &d) {
	json typed = typeDiagnostics(d);
	if (compiler_.empty()) {
		notify("textDocument/publishDiagnostics", {{"uri", d.uri}, {"version", d.version}, {"diagnostics", typed}});
		return;
	}
	std::string path = uriToPath(d.uri), out;
	std::string dir = path.empty() ? "" : fs::path(path).parent_path().string();
	std::string base = path.empty() ? "buffer.ymm" : fs::path(path).filename().string();
	std::vector<std::string> flags;
	for (auto &df : settings_.defines) { flags.push_back("-D"); flags.push_back(df); }
	if (settings_.release) flags.push_back("--release");
	if (!compileBuffer(compiler_, dir, base, d.text, out, flags)) return;
	auto diags = parseDiagnostics(out);
	// W0050 (reference cycle) is a native-build lint: it comes from the C++ emitter, not from `-c`
	if (d.strict && d.text.find("define class") != std::string::npos) {
		std::string out2;
		if (compileBuffer(compiler_, dir, base, d.text, out2, flags, true))
			for (auto &g : parseDiagnostics(out2))
				if (g.code == "W0050" && (g.file.empty() || fs::path(g.file).filename() == base)) diags.push_back(g);
	}
	json arr = typed;
	for (auto &g : diags) {
		if (!g.file.empty() && fs::path(g.file).filename() != base) { // reported inside another file
			g.message = "(in " + g.file + ") " + g.message;
			g.line = g.col = 0;
		}
		arr.push_back(toLspDiag(d, g));
	}
	diags_[docKey(d.uri)] = diags;
	notify("textDocument/publishDiagnostics", {{"uri", d.uri}, {"version", d.version}, {"diagnostics", arr}});
}

std::chrono::steady_clock::time_point Server::runDue() {
	auto now = std::chrono::steady_clock::now();
	for (auto it = due_.begin(); it != due_.end();) {
		if (it->second <= now) {
			if (Doc *d = doc(it->first)) publishDiagnostics(*d);
			it = due_.erase(it);
		} else ++it;
	}
	auto next = std::chrono::steady_clock::time_point::max();
	for (auto &p : due_) next = std::min(next, p.second);
	return next;
}

// ---- imports of .ymm files -----------------------------------------------------------------------------

std::string Server::resolveImportFile(const Doc &d, const std::string &rel) const {
	std::error_code ec;
	std::vector<fs::path> tries;
	if (!rel.empty() && (rel[0] == '/' || fs::path(rel).is_absolute())) tries.push_back(rel);
	else {
		if (!d.path.empty()) tries.push_back(fs::path(d.path).parent_path() / rel);
		for (auto &f : folders_) tries.push_back(fs::path(f) / rel);
		// installed libraries: ~/.yenv/lib/ymm/<name>.ymm and ~/.yenv/lib/ymm/<name>/<name>.ymm
		fs::path stem = fs::path(rel).stem();
		for (auto &l : lib_.ymmLibraries())
			if (l.name == stem.string() || fs::path(l.path).filename() == fs::path(rel).filename()) tries.push_back(l.path);
		if (const std::string yenv = yenvDir(); !yenv.empty()) {
			tries.push_back(fs::path(yenv) / "lib/ymm" / rel);
			tries.push_back(fs::path(yenv) / "lib/ymm" / stem / rel);
		}
	}
	for (auto &t : tries)
		if (fs::is_regular_file(t, ec)) return fs::weakly_canonical(t, ec).string();
	return "";
}

const Doc *Server::loadFile(const std::string &path) {
	for (auto &p : docs_)
		if (pathKey(p.second->path) == pathKey(path)) return p.second.get();
	std::error_code ec;
	auto mt = (long long)fs::last_write_time(path, ec).time_since_epoch().count();
	auto &c = fileCache_[path];
	if (!c.doc || c.mtime != mt) {
		std::ifstream f(path, std::ios::binary);
		if (!f) return nullptr;
		std::stringstream ss;
		ss << f.rdbuf();
		c.doc = std::make_shared<Doc>();
		c.doc->uri = pathToUri(path);
		c.doc->path = path;
		c.doc->update(ss.str());
		c.mtime = mt;
	}
	return c.doc.get();
}

// The cursor stands where a type is written: after `x:` in a `let` or a parameter list, after `->`, after `is`, and inside
// the brackets and unions of such a type. `prev` is the code token before the word being typed.
bool Server::isTypeContext(const Doc &d, int prev) const {
	auto &c = d.code;
	if (prev < 0) return false;
	int line = c[prev].line, depth = 0;
	for (int k = prev; k >= 0 && k > prev - 60; k--) {
		auto &t = c[k];
		if (t.line != line && depth == 0) return false;
		if (t.is("]") || t.is(")")) { depth++; continue; }
		if (t.is("[") || t.is("(")) {
			if (depth > 0) { depth--; continue; }
			if (t.is("[")) continue; // inside list[...]: the type goes on to the left
			return false;
		}
		if (t.is("->") || t.is("is")) return true;
		if (t.is(":")) {
			if (k < 1 || c[k - 1].kind != Tok::Ident) return false;
			int b = k - 2;
			while (b >= 0 && (c[b].is("@") || c[b].is("$") || c[b].is("const") || c[b].is("private") || c[b].is("public") || c[b].is("protected") || c[b].is("cached"))) b--;
			if (b >= 0 && c[b].is("let")) return true;
			if (b >= 2 && c[b].is(".") && c[b - 1].is("self") && c[b - 2].is("let")) return true; // let self.x: T
			if (b >= 0 && (c[b].is("(") || c[b].is(","))) { // a parameter of define function / lambda?
				int dp = 0;
				for (int q = b; q >= 0 && q > b - 120; q--) {
					if (c[q].is(")") || c[q].is("]")) dp++;
					else if (c[q].is("(") || c[q].is("[")) {
						if (dp == 0) return q >= 1 && (c[q - 1].is("function") || (q >= 2 && c[q - 2].is("function")));
						dp--;
					}
				}
			}
			return false;
		}
		if (t.kind == Tok::Ident || t.is(".") || t.is("|") || t.is(",") || t.is("...") || t.is("?") || t.is("->")) continue;
		return false;
	}
	return false;
}

// ---- completion --------------------------------------------------------------------------------------

static json item(const std::string &label, int kind, const std::string &detail = "", const std::string &doc = "") {
	json j = {{"label", label}, {"kind", kind}};
	if (!detail.empty()) j["detail"] = detail;
	if (!doc.empty()) j["documentation"] = {{"kind", "markdown"}, {"value", doc}};
	return j;
}
enum { KMethod = 2, KFunction = 3, KField = 5, KVariable = 6, KClass = 7, KModule = 9, KEnum = 13, KKeyword = 14, KSnippet = 15,
	KEnumMember = 20, KConstant = 21, KInterface = 8 };

static json snippet(const std::string &label, const std::string &text, const std::string &detail) {
	json j = item(label, KSnippet, detail);
	j["insertText"] = text;
	j["insertTextFormat"] = 2;
	return j;
}

// "name(${1:a}, ${2:b})$0": the required parameters to fill in, Tab moving to the next one
static std::string callSnippet(const std::string &name, const Callable &c) {
	auto esc = [](const std::string &x) {
		std::string o;
		for (char ch : x) {
			if (ch == '$' || ch == '}' || ch == '\\') o += '\\';
			o += ch;
		}
		return o;
	};
	std::string s = esc(name) + "(";
	int n = 0;
	for (auto &p : c.params) {
		if (p.optional || p.variadic) break;
		if (n) s += ", ";
		s += "${" + std::to_string(++n) + ":" + esc(p.name) + "}";
	}
	if (n == 0 && !c.params.empty()) return esc(name) + "($0)";
	return s + ")$0";
}
static json callItem(const std::string &label, int kind, const std::string &detail, const std::string &doc, const Callable &c) {
	json j = item(label, kind, detail, doc);
	j["insertText"] = callSnippet(label, c);
	j["insertTextFormat"] = 2;
	return j;
}
static Callable noParams;

// ---- named arguments: `f(%name = value)` -------------------------------------------------------------

// What is written between the "(" of a call and the cursor: the arguments already finished (named ones by name) and the
// one being typed.
struct ArgInfo {
	int commas = 0, positional = 0;
	std::vector<std::string> named;
	bool curNamed = false;    // the current argument starts with `%name`
	std::string curName;      // that name (possibly partial)
	bool atStart = true;      // the current argument has nothing but, maybe, a `%` and the word being typed
	bool percent = false;     // ... and the `%` is there
};
static ArgInfo argInfo(const Doc &d, int open, int off) {
	ArgInfo a;
	std::vector<int> cur;
	int depth = 0;
	auto finish = [&]() {
		if (cur.size() >= 2 && d.code[cur[0]].is("%") && d.code[cur[1]].kind == Tok::Ident) a.named.push_back(d.code[cur[1]].text);
		else if (!cur.empty()) a.positional++;
		cur.clear();
	};
	for (int i = open + 1; i < (int)d.code.size() && d.code[i].offset < off; i++) {
		auto &t = d.code[i];
		if (t.kind == Tok::Punct) {
			if (t.is("(") || t.is("[") || t.is("{")) depth++;
			else if (t.is(")") || t.is("]") || t.is("}")) { if (--depth < 0) break; }
			else if (t.is(",") && depth == 0) { finish(); a.commas++; continue; }
		}
		cur.push_back(i);
	}
	a.curNamed = cur.size() >= 2 && d.code[cur[0]].is("%") && d.code[cur[1]].kind == Tok::Ident;
	if (a.curNamed) a.curName = d.code[cur[1]].text;
	a.percent = !cur.empty() && d.code[cur[0]].is("%");
	size_t word = (!cur.empty() && d.code[cur.back()].kind == Tok::Ident && d.code[cur.back()].end >= off) ? 1 : 0;
	a.atStart = cur.empty() || (a.percent && cur.size() <= 1 + word) || (!a.percent && cur.size() == 1 && word == 1);
	return a;
}

// the "(" of the call the cursor is in (code-token index), -1 when none
static int enclosingCallOpen(const Doc &d, int off) {
	int i = d.tokenBefore(off + 1);
	while (i >= 0 && d.code[i].offset >= off) i--;
	int depth = 0;
	for (; i >= 0; i--) {
		auto &t = d.code[i];
		if (t.kind != Tok::Punct) continue;
		if (t.is(")") || t.is("]")) depth++;
		else if (t.is("[")) { if (depth > 0) depth--; }
		else if (t.is("(")) { if (depth == 0) return i; depth--; }
		else if ((t.is("{") || t.is("}")) && depth == 0) break;
	}
	return -1;
}

// every overload of the callee (built-in functions and methods have several), each with its parameter names
static std::vector<Callable> calleeOverloads(const Resolver &r, const Target &t) {
	std::vector<Callable> v;
	if (t.kind == Target::BuiltinFnT && t.builtin) return builtinOverloads(*t.builtin);
	if (t.kind == Target::BuiltinMethodT) {
		for (auto *m : r.methodOverloads(t.recv, t.name))
			if (m->typed) v.push_back(r.methodCallable(*m, t.recv));
		return v;
	}
	Callable storage;
	if (const Callable *c = r.callable(t, storage)) v.push_back(*c);
	return v;
}

// `%name = ` items for the parameters not given yet. typedPercent: the user wrote the `%` already.
static void namedArgItems(json &out, const std::vector<Callable> &ovs, const ArgInfo &a, bool typedPercent) {
	std::set<std::string> seen(a.named.begin(), a.named.end());
	for (auto &c : ovs)
		for (size_t k = 0; k < c.params.size(); k++) {
			auto &p = c.params[k];
			if (p.variadic || p.name.empty() || p.name == "..." || (int)k < a.positional || p.name.compare(0, 2, "__") == 0) continue;
			if (!seen.insert(p.name).second) continue;
			std::string detail = p.type + (p.defaultText.empty() ? (p.optional ? " (optional)" : "") : " = " + p.defaultText);
			json j = item("%" + p.name, KVariable, detail, "named argument of `" + c.name + "`");
			j["insertText"] = (typedPercent ? "" : "%") + p.name + " = ";
			j["filterText"] = p.name;
			j["sortText"] = (typedPercent ? "0" : "zz") + p.name;
			out.push_back(j);
		}
}

static void addMembers(json &out, const Target &t, const Doc &d, const Resolver *r = nullptr, const Library *lib = nullptr) {
	auto add = [&](json j) { out.push_back(std::move(j)); };
	// reflection members every class and object has: __var_names__, __mro__, ...
	auto reflection = [&]() {
		if (!lib) return;
		for (auto &u : lib->dunders())
			if (u.kind == "reflection") add(item(u.name, KField, "reflection", u.doc));
	};
	switch (t.kind) {
	case Target::ModuleT:
		for (auto &f : t.mod->functions) add(callItem(f.name, KFunction, f.label(), f.doc, f));
		for (auto &v : t.mod->values) add(item(v.name, KConstant, v.type, v.doc));
		for (auto &v : t.mod->typeNames) add(item(v.name, KInterface, "type name", v.doc));
		for (auto &e : t.mod->enums) add(item(e.name, KEnum, "enum", e.doc));
		for (auto &c : t.mod->classes) add(c.hasCtor ? callItem(c.name, KClass, c.ctor.label(), c.doc, c.ctor) : item(c.name, KClass, "class", c.doc));
		break;
	case Target::ClassRef:
		if (t.cls) {
			for (auto &f : t.cls->statics) add(callItem(f.name, KFunction, f.label(), f.doc, f));
			for (auto &v : t.cls->constants) add(item(v.name, KConstant, v.type, v.doc));
			reflection();
		} else if (t.localClass >= 0) {
			for (auto &s : d.syms)
				if (s.owner == t.localClass && s.kind != SymKind::Param)
					add(s.kind == SymKind::Method ? callItem(s.name, KMethod, s.detail, "", symCallable(s))
					                              : item(s.name, s.kind == SymKind::EnumMember ? KEnumMember : KField, s.detail));
		}
		break;
	case Target::EnumT:
		for (auto &m : t.en->members) add(item(m.first, KEnumMember, m.second));
		break;
	case Target::PrimT: // methods of a built-in value: str, list, set, dict, ...
		if (r) {
			std::set<std::string> seen;
			auto *ms = r->builtinMethodsOf(t.name);
			if (!ms) break;
			for (auto &m : *ms) {
				if (!seen.insert(m.name).second) continue;
				if (!m.typed) { add(callItem(m.name, KMethod, m.name + "()", "", Callable{})); continue; }
				Callable c = r->methodCallable(m, t.name);
				std::string detail;
				for (auto *o : r->methodOverloads(t.name, m.name)) detail += (detail.empty() ? "" : "\n") + r->methodCallable(*o, t.name).label();
				add(callItem(m.name, KMethod, detail, c.doc, c));
			}
		}
		break;
	case Target::ObjectT:
		if (t.cls) {
			const ClassDef *c = t.cls;
			std::set<std::string> seen;
			for (int depth = 0; c && depth < 8; depth++) {
				for (auto &f : c->methods)
					if (seen.insert(f.name).second) add(callItem(f.name, KMethod, f.label(), f.doc, f));
				for (auto &f : c->fields)
					if (seen.insert(f).second) add(item(f, KField, c->name));
				for (auto &f : c->statics) // reachable through an object as well
					if (seen.insert(f.name).second) add(callItem(f.name, KFunction, f.label(), f.doc, f));
				for (auto &v : c->constants)
					if (seen.insert(v.name).second) add(item(v.name, KConstant, v.type, v.doc));
				for (auto &v : c->properties) // fields of the object, with their types
					if (seen.insert(v.name).second) add(item(v.name, KField, v.type + (v.readonly ? " (read only)" : ""), v.doc));
				c = (c->parent.empty() || !t.mod) ? nullptr : t.mod->cls(c->parent);
			}
			reflection();
		} else if (t.localClass >= 0) {
			int cls = t.localClass;
			std::set<std::string> seen;
			for (int depth = 0; cls >= 0 && depth < 8; depth++) {
				for (auto &s : d.syms)
					if (s.owner == cls && s.kind != SymKind::Param && seen.insert(s.name).second)
						add(s.kind == SymKind::Method ? callItem(s.name, KMethod, s.detail, "", symCallable(s))
						                              : item(s.name, s.kind == SymKind::EnumMember ? KEnumMember : KField, s.detail));
				cls = d.findClass(d.syms[cls].parent);
			}
			reflection();
		}
		break;
	default: break;
	}
}

json Server::completionItems(const Doc &d, int line, int col16) {
	json out = json::array();
	int off = d.toOffset(line, col16);
	int at = d.allTokenAt(off - 1 >= 0 ? off - 1 : 0);
	if (at >= 0 && off > d.all[at].offset) {
		auto &tk = d.all[at];
		if (tk.kind == Tok::Comment && (tk.text[0] == '~' || off < tk.end)) return out;
		if (tk.kind == Tok::String && off < tk.end) { // import "file.ymm": the .ymm files nearby and the installed y-- libraries
			int p = d.tokenBefore(tk.offset);
			bool isImport = false;
			for (int k = p; k >= 0 && k > p - 8; k--)
				if (d.code[k].is("import")) isImport = true;
			if (!isImport) return out;
			std::set<std::string> seenFile;
			std::error_code ec;
			if (!d.path.empty())
				for (auto it = fs::directory_iterator(fs::path(d.path).parent_path(), ec); !ec && it != fs::directory_iterator(); it.increment(ec))
					if (it->path().extension() == ".ymm" && it->path() != fs::path(d.path) && seenFile.insert(it->path().filename().string()).second)
						out.push_back(item(it->path().filename().string(), 17, "file"));
			for (auto &l : lib_.ymmLibraries())
				if (seenFile.insert(fs::path(l.path).filename().string()).second) out.push_back(item(fs::path(l.path).filename().string(), 17, "installed library " + l.name, l.path));
			return out;
		}
		if (tk.kind == Tok::FString && off < tk.end) return out;
	}
	int ws = off;
	while (ws > 0 && isIdChar(d.text[ws - 1])) ws--;
	int prev = d.tokenBefore(ws);
	Resolver r(lib_, d);

	// `%` at the start of an argument: the names of the parameters
	if (prev >= 0 && d.code[prev].is("%") && d.code[prev].end == ws && prev >= 1 && (d.code[prev - 1].is("(") || d.code[prev - 1].is(","))) {
		int open = enclosingCallOpen(d, off);
		if (open >= 1 && d.code[open - 1].kind == Tok::Ident) {
			ArgInfo a = argInfo(d, open, off);
			if (a.atStart) {
				namedArgItems(out, calleeOverloads(r, r.calleeAt(open - 1)), a, true);
				return out;
			}
		}
	}
	// macros: `<<` at the start of a line
	if (prev >= 0 && d.code[prev].is("<<") && d.code[prev].end == ws && (prev == 0 || d.code[prev - 1].line != d.code[prev].line)) {
		static const std::map<std::string, std::string> ins = {{"import", "import>> \"$0\""}, {"if", "if>> $0"}, {"elif", "elif>> $0"}, {"else", "else>>"}, {"endif", "endif>>"},
			{"ifdef", "ifdef>> ${1:NAME}"}, {"ifndef", "ifndef>> ${1:NAME}"}, {"endifdef", "endifdef>>"}, {"engrave", "engrave>> \"${1:file}\" as \"${2:name}\""},
			{"replace", "replace>> \"${1:text}\" with \"${2:other}\""}};
		for (auto &dr : lib_.directives()) {
			json j = item(dr.name, KKeyword, "macro", dr.doc);
			auto it = ins.find(dr.name);
			if (it != ins.end()) { j["insertText"] = it->second; j["insertTextFormat"] = 2; }
			out.push_back(j);
		}
		return out;
	}
	// `#mode=strict` and the sections of a class
	if (prev >= 0 && d.code[prev].is("#") && d.code[prev].end == ws) {
		out.push_back(item("mode=strict", KKeyword, "pragma", "Strict mode: every variable, field, parameter and result gets a written type; the compiler checks them."));
		out.push_back(item("mode=dynamic", KKeyword, "pragma", "Dynamic mode (the default)."));
		out.push_back(item("module", KKeyword, "pragma", "`#module [name]`: this file is a module, imported and never run (no `main` needed). Top-level `#public:` / `#private:` sections follow."));
		out.push_back(item("constraint", KKeyword, "pragma", "`#constraint Name = has __plus__, __minus__`: a named constraint for type parameters, `[T: Name]`."));
		for (const char *sct : {"public:", "private:", "protected:"}) out.push_back(item(sct, KKeyword, d.isModule ? "section (class, or top level of a #module file)" : "class section"));
		return out;
	}
	// `is T as @v`: what may follow `as`
	if (prev >= 0 && d.code[prev].is("as")) {
		bool afterIs = false;
		for (int k = prev - 1; k >= 0 && k > prev - 40 && !d.code[k].is("{") && !d.code[k].is("}"); k--) {
			if (d.code[k].is("catch")) break;
			if (d.code[k].is("is")) { afterIs = true; break; }
		}
		if (afterIs) {
			out.push_back(item("@", KKeyword, "as @v", "Bind a reference to the tested variable: writes through v change it. Needs a variable that nothing else can change (S0035)."));
			out.push_back(item("$", KKeyword, "as $v", "Bind a copy of the value."));
			out.push_back(item("const", KKeyword, "as const v", "Bind a read-only name."));
			out.push_back(item("@const", KKeyword, "as @const v", "A read-only reference."));
			return out;
		}
	}
	// a type is written here
	if (!(prev >= 0 && d.code[prev].is(".") && d.code[prev].end == ws) && isTypeContext(d, prev)) {
		std::set<std::string> seenT;
		auto addT = [&](json j) { if (seenT.insert(j["label"].get<std::string>()).second) out.push_back(std::move(j)); };
		for (auto &ty : lib_.types()) {
			if (ty.name == "string" || ty.name == "float64" || ty.name == "NoType") continue; // spellings nobody should start with
			if (ty.name == "list") addT(snippet("list[T]", "list[${1:int}]", "list of T"));
			else if (ty.name == "set") addT(snippet("set[T]", "set[${1:int}]", "set of T"));
			else if (ty.name == "dict") addT(snippet("dict[K, V]", "dict[${1:str}, ${2:int}]", "dict from K to V"));
			else if (ty.name == "tuple") { addT(snippet("tuple[A, B]", "tuple[${1:int}, ${2:int}]", "tuple of fixed types")); addT(snippet("tuple[T, ...]", "tuple[${1:int}, ...]", "tuple of any length")); }
			else if (ty.name == "function") addT(snippet("function[(A) -> R]", "function[(${1:int}) -> ${2:int}]", "function type"));
			else if (ty.name == "class") addT(snippet("class[T]", "class[${1:Name}]", "a class value"));
			else if (ty.name == "object") addT(snippet("object()", "object()", ty.doc));
			else addT(item(ty.name, KClass, "type", ty.doc));
		}
		for (auto &sy : d.syms)
			if (sy.kind == SymKind::Class && sy.owner < 0) addT(item(sy.name, sy.isEnum ? KEnum : KClass, sy.isEnum ? "enum" : "class", sy.detail));
		for (auto &sy : d.syms)
			if (sy.kind == SymKind::TypeName && sy.owner < 0) addT(item(sy.name, KInterface, "type name", sy.detail));
		for (auto *m : r.importedModules(off)) addT(item(m->name, KModule, "module", m->doc));
		for (auto &im : d.imports) { // type names of other files: `import Size from "shapes.ymm"`
			if (!im.isFile) continue;
			std::string path = resolveImportFile(d, im.module);
			const Doc *w = path.empty() ? nullptr : loadFile(path);
			if (!w) continue;
			for (auto &sy : w->syms)
				if (sy.kind == SymKind::TypeName && sy.owner < 0 && !sy.isPrivate && (im.star || std::find(im.names.begin(), im.names.end(), sy.name) != im.names.end()))
					addT(item(sy.name, KInterface, "type name", sy.detail));
		}
		for (auto &im : d.imports) { // classes and enums that came in by name: `import Window from Raylib`
			const Module *m = im.isFile ? nullptr : lib_.find(im.module);
			if (!m) continue;
			for (auto &c : m->classes) if (im.star || std::find(im.names.begin(), im.names.end(), c.name) != im.names.end()) addT(item(c.name, KClass, m->name + "." + c.name, c.doc));
			for (auto &e : m->enums) if (im.star || std::find(im.names.begin(), im.names.end(), e.name) != im.names.end()) addT(item(e.name, KEnum, m->name + "." + e.name, e.doc));
			for (auto &v : m->typeNames) if (im.star || std::find(im.names.begin(), im.names.end(), v.name) != im.names.end()) addT(item(v.name, KInterface, "define type " + m->name + "." + v.type, v.doc));
		}
		addT(item("None", KKeyword, "type", "The type of None: `T | None` makes T optional."));
		return out;
	}
	if (prev >= 1 && d.code[prev].is(".") && d.code[prev].end == ws) {
		int b = prev - 1;
		Target t;
		if (d.code[b].kind == Tok::Ident) t = r.resolve(r.chainEndingAt(b), b);
		if (t.kind == Target::None || t.kind == Target::LocalSymT) { // a call, an index, an annotated or inferred variable
			Target e = r.exprType(r.exprStartBefore(b), b);
			if (e.kind != Target::None) t = e;
		}
		if (t.kind == Target::ModuleT && isTypeContext(d, prev)) { // `x: Raylib.` wants a class or an enum, not a function
			Target mt = t;
			json all = json::array();
			addMembers(all, mt, d, &r, &lib_);
			for (auto &j : all) if (j["kind"] == KClass || j["kind"] == KEnum || j["kind"] == KInterface) out.push_back(j);
			return out;
		}
		addMembers(out, t, d, &r, &lib_);
		return out;
	}
	if (prev >= 0 && d.code[prev].is(".") && d.code[prev].end == ws) return out; // member of something unknown

	// "import <Module>" lines: offer every known module
	std::string lt = d.lineText(line);
	size_t f = lt.find_first_not_of(" \t");
	if (f != std::string::npos && lt.compare(f, 6, "import") == 0 && lt.find('"') == std::string::npos) {
		for (auto *m : lib_.modules()) out.push_back(item(m->name, KModule, "module", m->doc));
		return out;
	}

	std::set<std::string> seen;
	auto add = [&](json j) {
		if (seen.insert(j["label"].get<std::string>()).second) out.push_back(std::move(j));
	};
	int fn = d.enclosingFunction(off);
	for (auto &s : d.syms) {
		bool visible = s.owner < 0 && s.kind != SymKind::Method;
		if (!visible && fn >= 0 && s.owner == fn) visible = true;
		if (!visible) continue;
		int k = s.kind == SymKind::Function ? KFunction : s.kind == SymKind::Class ? KClass : s.kind == SymKind::TypeName ? KInterface : KVariable;
		if (k == KFunction) add(callItem(s.name, k, s.detail, "", symCallable(s)));
		else add(item(s.name, k, s.detail));
	}
	if (fn >= 0 && d.syms[fn].kind == SymKind::Method) {
		add(item("self", KVariable, "the object"));
		add(item("obj", KVariable, "the class: its class fields"));
		if (!d.syms[d.syms[fn].owner].parent.empty()) add(item("super", KVariable, "the parent class"));
	}
	for (auto *m : r.importedModules(off)) add(item(m->name, KModule, "module", m->doc));
	for (auto &im : d.imports) { // names brought in by "import a, b from X" / "import * from X"
		const Module *m = im.isFile ? nullptr : lib_.find(im.module);
		if (!m) continue;
		Target mt;
		mt.kind = Target::ModuleT;
		mt.mod = m;
		json members = json::array();
		addMembers(members, mt, d);
		for (auto &j : members)
			if (im.star || std::find(im.names.begin(), im.names.end(), j["label"].get<std::string>()) != im.names.end()) add(j);
	}
	// snippets first: they win over the plain keyword of the same label
	add(snippet("define function", "define function ${1:name}(${2}): {\n\t$0\n}", "function definition"));
	add(snippet("define class", "define class ${1:Name}: {\n\t#public:\n\t\tdefine function __construct__(${2}): {\n\t\t\t$0\n\t\t}\n\t#private:\n\t#protected:\n}", "class definition"));
	add(snippet("define type", "define type ${1:Name} = ${2:int | float}", "a name for a type (or a constraint: `has ...`, `not ...`)"));
	add(snippet("for", "for ${1:i} in ${2:items} do: {\n\t$0\n}", "for loop"));
	add(snippet("while", "while ${1:condition} do: {\n\t$0\n}", "while loop"));
	add(snippet("if", "if ${1:condition}: {\n\t$0\n}", "if statement"));
	add(snippet("ifelse", "if ${1:condition}: {\n\t$2\n} else: {\n\t$0\n}", "if / else"));
	add(snippet("try", "try: {\n\t$1\n} catch ${2:Error} as ${3:e} do: {\n\t$0\n}", "try / catch"));
	add(snippet("main", "define function main(): {\n\t$0\n}", "program entry point"));
	for (auto &k : lib_.keywords()) add(item(k, KKeyword, "keyword", lib_.keywordDoc(k)));
	for (auto &ty : lib_.types()) // `int(x)` conversions and the names of annotations
		if (!lib_.builtinFn(ty.name) && ty.name != "NoType" && ty.name != "string" && ty.name != "float64") add(item(ty.name, KClass, "type", ty.doc));
	{ // double underscore names: the hooks a class defines, the reflection members
		std::string word = d.text.substr(ws, off - ws);
		if (word.compare(0, 2, "__") == 0) {
			for (auto &u : lib_.dunders()) add(item(u.name, u.kind == "hook" ? KMethod : KField, u.kind, u.doc));
		}
	}
	// names that `import a, b from "file.ymm"` / `import * from "file.ymm"` bring in (a library written in y-- too)
	for (auto &im : d.imports) {
		if (!im.isFile || (im.owner >= 0 && im.owner != fn)) continue;
		std::string path = resolveImportFile(d, im.module);
		const Doc *w = path.empty() ? nullptr : loadFile(path);
		if (!w) continue;
		for (auto &sy : w->syms) {
			if (sy.owner >= 0 || sy.isPrivate || !(sy.kind == SymKind::Function || sy.kind == SymKind::Class || sy.kind == SymKind::Variable || sy.kind == SymKind::TypeName)) continue;
			if (!im.star && !im.names.empty() && std::find(im.names.begin(), im.names.end(), sy.name) == im.names.end()) continue;
			if (sy.kind == SymKind::Function) add(callItem(sy.name, KFunction, sy.detail, "from " + im.module, symCallable(sy)));
			else add(item(sy.name, sy.kind == SymKind::Class ? KClass : sy.kind == SymKind::TypeName ? KInterface : KVariable, sy.detail, "from " + im.module));
		}
	}
	for (auto &b : lib_.builtinFns()) {
		std::string all;
		for (auto &sg : b.sigs) all += (all.empty() ? "" : "\n") + sg;
		add(callItem(b.name, KFunction, all, b.doc, builtinCallable(b)));
	}
	// `weak` / `acyclic`: field modifiers right after `let`, inside a class
	if (prev >= 0 && d.code[prev].is("let") && d.enclosingClass(off) >= 0) {
		add(item("weak", KKeyword, "field modifier", lib_.keywordDoc("weak")));
		add(item("acyclic", KKeyword, "field modifier", lib_.keywordDoc("acyclic")));
	}
	// at the start of an argument: the named form `%name = value` of the callee's parameters
	if (int open = enclosingCallOpen(d, off); open >= 1 && d.code[open - 1].kind == Tok::Ident && !d.code[open - 1].is("if") && !d.code[open - 1].is("while")) {
		ArgInfo a = argInfo(d, open, off);
		if (a.atStart && !a.percent) {
			json named = json::array();
			namedArgItems(named, calleeOverloads(r, r.calleeAt(open - 1)), a, false);
			for (auto &j : named) out.push_back(j);
		}
	}
	return out;
}

json Server::completion(const Doc &d, int line, int col16) {
	json out = completionItems(d, line, col16);
	// a "(" already after the word: insert the name only
	size_t we = d.toOffset(line, col16);
	while (we < d.text.size() && isIdChar(d.text[we])) we++;
	if (we < d.text.size() && d.text[we] == '(')
		for (auto &j : out)
			if (j.contains("insertText") && j["kind"] != KSnippet) {
				j.erase("insertText");
				j.erase("insertTextFormat");
			}
	return out;
}

// ---- hover -------------------------------------------------------------------------------------------

static std::string fenced(const std::string &code, const char *lang = "ymm") { return std::string("```") + lang + "\n" + code + "\n```"; }

std::string Server::explainFor(const Doc &d, int line, int col) const {
	std::string code;
	auto it = diags_.find(docKey(d.uri));
	if (it != diags_.end())
		for (auto &g : it->second) // every diagnostic under the cursor (a lint and an error may share a spot)
			if (g.line == line && col >= g.col && col <= g.col + std::max(g.length, 1) && code.find(g.code) == std::string::npos)
				code += (code.empty() ? "" : " ") + g.code;
	if (code.empty()) { // a code written in text, e.g. in a comment
		std::string lt = d.lineText(line);
		static const std::regex re(R"([EWS]\d{4})");
		for (auto m = std::sregex_iterator(lt.begin(), lt.end(), re); m != std::sregex_iterator(); ++m)
			if ((int)m->position() <= col && col <= (int)(m->position() + m->length())) code = m->str();
	}
	if (code.empty()) return "";
	if (compiler_.empty()) { // no compiler to ask: the one-line table built from `ymm explain`
		std::string r;
		std::stringstream cs(code);
		std::string one;
		while (cs >> one)
			if (const NamedDoc *c = lib_.code(one)) r += (r.empty() ? "" : "\n\n") + std::string("**") + one + " " + c->extra + "**\n\n" + c->doc;
		return r;
	}
	std::string result;
	std::stringstream codes(code);
	std::string one;
	while (codes >> one) {
		std::string text = explainCode(compiler_, one);
		if (text.empty()) continue;
		std::stringstream ss(text), cut;
		std::string l;
		for (int n = 0; n < 40 && std::getline(ss, l); n++) cut << l << "\n";
		result += (result.empty() ? "" : "\n\n") + std::string("**") + one + "**\n\n" + fenced(cut.str(), "text");
	}
	return result;
}

json Server::hover(const Doc &d, int line, int col16) {
	int off = d.toOffset(line, col16);
	int bcol = off - d.lineStarts[std::min<size_t>(line, d.lineStarts.size() - 1)];
	std::string parts;
	json rng;
	int idx = -1;
	for (size_t i = 0; i < d.code.size(); i++)
		if (d.code[i].offset <= off && off <= d.code[i].end && d.code[i].kind == Tok::Ident) { idx = (int)i; if (off < d.code[i].end) break; }
	if (idx >= 0) {
		Resolver r(lib_, d);
		auto chain = r.chainEndingAt(idx);
		Target t = r.resolve(chain, idx);
		auto &tk = d.code[idx];
		std::string body;
		// macros `<<import>> "f"`, the pragma `#mode=strict`, reflection members and hooks (`__var_names__`)
		if (idx >= 1 && d.code[idx - 1].is("<<") && d.code[idx - 1].end == tk.offset)
			if (const NamedDoc *dr = lib_.directive(tk.text)) { t = Target(); t.kind = Target::KeywordT; t.name = tk.text; t.text = "<<" + tk.text + ">>"; t.doc = dr->doc; }
		if (tk.text == "mode" && idx >= 1 && d.code[idx - 1].is("#") && d.code[idx - 1].end == tk.offset) {
			t = Target(); t.kind = Target::KeywordT; t.name = "mode"; t.text = "#mode=strict";
			t.doc = "File mode pragma, before any code. `#mode=strict` makes the compiler check types: every variable, field, parameter and result gets a written type; `#mode=dynamic` is the default.";
		}
		if ((tk.text == "module" || tk.text == "constraint") && idx >= 1 && d.code[idx - 1].is("#") && d.code[idx - 1].end == tk.offset) {
			t = Target(); t.kind = Target::KeywordT; t.name = tk.text; t.text = "#" + tk.text;
			t.doc = tk.text == "module" ? "Module pragma, in the head of the file: `#module [name]`. The file is imported (`import f from \"m.ymm\"`), never run, so it needs no `main`. Names after a top-level `#private:` line are hidden from importers (`#public:` shows them again); a module imports only its public names (ModuleError otherwise)."
			                            : "Named constraint: `#constraint Num = has __plus__, __minus__` then `define function f[T: Num](...)`. Checked at every instantiation (S0047 names the missing method). Old spelling: write `define type Num = has __plus__ and __minus__` (hint W0054, `ymm fix` rewrites it).";
		}
		// `weak` and `acyclic` are modifiers only in `let weak self.x`, anywhere else they are names
		if ((tk.text == "weak" || tk.text == "acyclic") && idx >= 1 && d.code[idx - 1].is("let") && idx + 2 < (int)d.code.size() &&
		    (d.code[idx + 1].is("self") || d.code[idx + 1].is("obj")) && d.code[idx + 2].is(".")) {
			t = Target(); t.kind = Target::KeywordT; t.name = tk.text; t.text = "let " + tk.text + " self.field: Class | None = None";
			t.doc = lib_.keywordDoc(tk.text);
		}
		if (tk.text.size() > 4 && tk.text.compare(0, 2, "__") == 0)
			if (const DunderInfo *du = lib_.dunder(tk.text); du && (t.kind == Target::None || t.kind == Target::KeywordT)) {
				t = Target(); t.kind = Target::KeywordT; t.name = tk.text; t.text = tk.text; t.doc = std::string(du->kind == "hook" ? "hook: " : "reflection member: ") + du->doc;
			}
		switch (t.kind) {
		case Target::None: break;
		case Target::KeywordT:
			body = fenced(t.text) + "\n\n" + (t.doc.empty() ? "keyword" : t.doc);
			break;
		case Target::LocalSymT: {
			body = fenced(t.text);
			if (t.localSym >= 0) { // a variable or parameter: the type it has here (narrowed, declared or inferred)
				auto k = d.syms[t.localSym].kind;
				if (k == SymKind::Variable || k == SymKind::Param) {
					Target ty = r.typeOfVariable(tk.text, idx, 0);
					std::string tn = r.typeName(ty);
					if (!tn.empty()) body += "\n\ntype `" + tn + "`";
				}
			}
			break;
		}
		default:
			body = fenced(t.text.empty() ? t.name : t.text);
			if (!t.doc.empty()) body += "\n\n" + t.doc;
			if (t.kind == Target::ModuleT && t.mod) body = fenced("module " + t.mod->name) + "\n\n" + t.mod->doc;
			if (t.kind == Target::ClassRef && t.cls && t.cls->hasCtor) body += "\n\nconstructor: `" + t.cls->ctor.label(t.mod ? t.mod->name : "") + "`";
			break;
		}
		if (!body.empty()) {
			parts = body;
			rng = range(d, tk.line, tk.col, tk.endLine, tk.endCol);
		}
	}
	std::string ex = explainFor(d, line, bcol);
	if (!ex.empty()) parts = parts.empty() ? ex : ex + "\n\n---\n\n" + parts;
	if (parts.empty()) return nullptr;
	json h = {{"contents", {{"kind", "markdown"}, {"value", parts}}}};
	if (!rng.is_null()) h["range"] = rng;
	return h;
}

// ---- signature help ----------------------------------------------------------------------------------

// split "(a, b: T)" parameter offsets inside a label that has the form name(...)...
static std::vector<std::pair<int, int>> paramOffsets(const std::string &label) {
	std::vector<std::pair<int, int>> v;
	size_t open = label.find('(');
	if (open == std::string::npos) return v;
	int depth = 0;
	size_t start = open + 1;
	char quote = 0;
	for (size_t i = open; i < label.size(); i++) {
		char c = label[i];
		if (quote) { if (c == '\\') i++; else if (c == quote) quote = 0; continue; }
		if (c == '"' || c == '\'') { quote = c; continue; }
		if (c == '(' || c == '[') depth++;
		else if (c == ')' || c == ']') {
			depth--;
			if (depth == 0) {
				if (i > start) v.push_back({(int)start, (int)i});
				break;
			}
		} else if (c == ',' && depth == 1) {
			v.push_back({(int)start, (int)i});
			start = i + 1;
			while (start < label.size() && label[start] == ' ') start++;
		}
	}
	return v;
}

json Server::signatureHelp(const Doc &d, int line, int col16) {
	int off = d.toOffset(line, col16);
	int open = enclosingCallOpen(d, off);
	if (open < 1 || d.code[open - 1].kind != Tok::Ident) return nullptr;
	ArgInfo ai = argInfo(d, open, off);
	int commas = ai.commas;
	Resolver r(lib_, d);
	Target t = r.calleeAt(open - 1);
	// the parameter the cursor is at: the one a `%name` names, else the next one nobody has given yet
	auto activeIn = [&](const std::vector<std::string> &names) {
		if (ai.curNamed)
			for (size_t k = 0; k < names.size(); k++) if (names[k] == ai.curName) return (int)k;
		if (!ai.named.empty() || ai.curNamed) {
			for (size_t k = 0; k < names.size(); k++)
				if (std::find(ai.named.begin(), ai.named.end(), names[k]) == ai.named.end() && (int)k >= ai.positional) return (int)k;
		}
		if (names.empty()) return 0;
		if (commas >= (int)names.size()) return (int)names.size() - 1;
		return commas;
	};
	// does an overload have room for what is written (positions, and every `%name` is one of its parameters)?
	auto fits = [&](const Callable &c) {
		int n = 0;
		bool var = false;
		for (auto &p : c.params) { if (p.variadic) var = true; else n++; }
		if (!var && ai.positional > n) return false;
		for (auto &nm : ai.named) {
			bool ok = false;
			for (auto &p : c.params) if (p.name == nm) ok = true;
			if (!ok) return false;
		}
		if (ai.curNamed && !ai.curName.empty()) {
			bool ok = false;
			for (auto &p : c.params) if (p.name.compare(0, ai.curName.size(), ai.curName) == 0) ok = true;
			if (!ok) return false;
		}
		return var || commas < n || ai.positional + (int)ai.named.size() < n || n == 0;
	};
	auto sigJson = [&](const Callable &c, const std::string &qual, const std::string &docText, int &activeOut) {
		std::string lb = c.label(qual);
		auto po = paramOffsets(lb);
		json ps = json::array();
		std::vector<std::string> names;
		for (auto &p : c.params) names.push_back(p.name);
		for (auto &o : po) ps.push_back({{"label", json::array({o.first, o.second})}});
		json one = {{"label", lb}, {"parameters", ps}};
		if (!docText.empty()) one["documentation"] = {{"kind", "markdown"}, {"value", docText}};
		activeOut = po.empty() ? 0 : std::min<int>(activeIn(names), (int)po.size() - 1);
		return one;
	};
	std::vector<Callable> ovs;
	std::string qual, docText;
	if (t.kind == Target::BuiltinFnT || t.kind == Target::BuiltinMethodT) {
		ovs = calleeOverloads(r, t);
		if (t.kind == Target::BuiltinFnT) docText = t.builtin->doc;
	} else {
		Callable storage;
		if (const Callable *c = r.callable(t, storage)) {
			qual = t.qualifier;
			if (t.kind == Target::ClassRef) qual = t.mod ? t.mod->name : "";
			if (t.kind == Target::LocalSymT) qual = "";
			ovs.push_back(*c);
			docText = c->doc;
		} else {
			// a function that `import f from "file.ymm"` brought in
			const Sym *found = nullptr;
			const Doc *fd = nullptr;
			for (auto &im : d.imports) {
				if (!im.isFile || found) continue;
				if (!im.star && !im.names.empty() && std::find(im.names.begin(), im.names.end(), d.code[open - 1].text) == im.names.end()) continue;
				std::string path = resolveImportFile(d, im.module);
				const Doc *w = path.empty() ? nullptr : loadFile(path);
				if (!w) continue;
				for (auto &sy : w->syms)
					if (sy.owner < 0 && !sy.isPrivate && sy.kind == SymKind::Function && sy.name == d.code[open - 1].text) { found = &sy; fd = w; break; }
			}
			if (!found || !fd) return nullptr;
			ovs.push_back(symCallable(*found));
			docText = "from " + fd->path;
		}
	}
	if (ovs.empty()) return nullptr;
	json sigs = json::array();
	int activeSig = -1, activeParam = 0;
	for (size_t k = 0; k < ovs.size(); k++) {
		int ap = 0;
		sigs.push_back(sigJson(ovs[k], qual, t.kind == Target::BuiltinMethodT ? ovs[k].doc : docText, ap));
		if (activeSig < 0 && fits(ovs[k])) { activeSig = (int)k; activeParam = ap; }
	}
	if (activeSig < 0) {
		activeSig = 0;
		sigJson(ovs[0], qual, "", activeParam);
	}
	return {{"signatures", sigs}, {"activeSignature", activeSig}, {"activeParameter", activeParam}};
}


// ---- quick fixes -----------------------------------------------------------------------------------------

json Server::codeActions(const Doc &d, const json &context) {
	json out = json::array();
	auto it = diags_.find(docKey(d.uri));
	if (it == diags_.end() || !context.contains("diagnostics")) return out;
	std::set<std::string> seen;
	auto lineStr = [&](int l) { return l >= 0 && l < (int)d.lineStarts.size() ? d.lineText(l) : std::string(); };
	auto add = [&](const std::string &title, const json &cd, int line, int c0, int c1, const std::string &text) {
		if (!seen.insert(title + "@" + std::to_string(line) + ":" + std::to_string(c0)).second) return;
		json edit = {{"range", range(d, line, c0, line, c1)}, {"newText", text}};
		out.push_back({{"title", title}, {"kind", "quickfix"}, {"diagnostics", json::array({cd})},
		               {"edit", {{"changes", {{d.uri, json::array({edit})}}}}}});
	};
	for (auto &cd : context["diagnostics"]) {
		std::string code = cd.value("code", "");
		int line = cd["range"]["start"]["line"].get<int>();
		const Diag *g = nullptr;
		for (auto &x : it->second) if (x.code == code && x.line == line) { g = &x; break; }
		if (!g) continue;
		// the compiler's own suggestion (`= suggestion:` and the new text of the line): W0051 `%name`, W0044 `const`, ...
		if (g->fixLine >= 0 && g->fixLine < (int)d.lineStarts.size()) {
			std::string title;
			for (auto &n : g->notes) if (n.compare(0, 12, "suggestion: ") == 0) { title = n.substr(12); break; }
			if (!title.empty()) {
				title[0] = (char)std::toupper((unsigned char)title[0]);
				add(title, cd, g->fixLine, 0, d.lineLength(g->fixLine), g->fixText);
			}
		}
		// W0050: `weak` or `acyclic` on a field of the cycle (the help lines name the fields)
		if (g->code == "W0050") {
			static const std::regex fld(R"(\(field '(\w+)\.(\w+)'(?:, line (\d+))?\))");
			for (auto &n : g->notes) {
				std::smatch m;
				if (!std::regex_search(n, m, fld)) continue;
				bool weak = n.find("let weak ") != std::string::npos, acyc = n.find("let acyclic ") != std::string::npos;
				if (!weak && !acyc) continue;
				std::string field = m[2];
				std::regex decl("\\blet\\s+(?:(?:const|public|private|protected|cached)\\s+)*self\\." + field + "\\b");
				int fl = -1;
				if (m[3].matched) fl = std::atoi(m[3].str().c_str()) - 1;
				std::string lt = lineStr(fl);
				std::smatch dm;
				if (fl < 0 || !std::regex_search(lt, dm, decl)) {
					fl = -1;
					for (int l = g->line; l < (int)d.lineStarts.size() && l < g->line + 400; l++) {
						std::string x = lineStr(l);
						if (std::regex_search(x, dm, decl)) { fl = l; lt = x; break; }
					}
				}
				if (fl < 0) continue;
				if (lt.find("weak") != std::string::npos && lt.find("weak") < (size_t)(dm.position() + dm.length())) continue;
				if (lt.find("acyclic") != std::string::npos && lt.find("acyclic") < (size_t)(dm.position() + dm.length())) continue;
				static const std::regex letRe(R"(\blet\s+)");
				std::smatch lm;
				if (!std::regex_search(lt, lm, letRe)) continue;
				int at = (int)(lm.position() + lm.length());
				if (weak) add("Make field `" + field + "` weak", cd, fl, at, at, "weak ");
				else add("Mark field `" + field + "` acyclic", cd, fl, at, at, "acyclic ");
			}
		}
		// a weak field with a wrong type: E0008 (dynamic and parser) or S0073 (checker)
		if (g->code == "S0073" || (g->code == "E0008" && g->message.find("`weak` field") != std::string::npos)) {
			std::string lt = lineStr(g->line);
			static const std::regex wk(R"(\blet\s+(?:const\s+)?(weak)\s+)");
			std::smatch wm;
			if (std::regex_search(lt, wm, wk)) {
				int s0 = (int)wm.position(1), s1 = (int)(wm.position() + wm.length());
				add("Remove `weak`", cd, g->line, s0, s1, "");
				static const std::regex ty(R"(self\.\w+\s*:\s*([A-Za-z_][\w.]*)\s*(=|$))");
				std::smatch tm;
				if (std::regex_search(lt, tm, ty) && tm[1] != "None") {
					int e = (int)(tm.position(1) + tm.length(1));
					add("Make the type `" + tm[1].str() + " | None`", cd, g->line, e, e, " | None");
				}
			}
		}
	}
	return out;
}

// ---- inlay hints: ": Type" after variables, "name:" before arguments -----------------------------

json Server::inlayHints(const Doc &d, int fromLine, int toLine) {
	json out = json::array();
	Resolver r(lib_, d);
	auto &c = d.code;
	auto pos = [&](int line, int byteCol) { return json{{"line", line}, {"character", d.utf16Col(line, byteCol)}}; };
	int n = (int)c.size();
	for (int i = 0; i < n; i++) {
		if (c[i].line < fromLine || c[i].line > toLine) continue;
		// let name = ...   for name in ...
		if ((c[i].is("let") || c[i].is("for")) && i + 2 < n) {
			int v = i + 1;
			while (v < n && (c[v].is("const") || c[v].is("private") || c[v].is("public") || c[v].is("protected") || c[v].is("cached"))) v++;
			bool field = v + 2 < n && c[i].is("let") && c[v].is("self") && c[v + 1].is(".");
			if (field) v += 2; // let self.x = ...
			bool walrus = v + 1 < n && c[v + 1].is(":="); // let x := ...
			bool bare = c[i].is("let") && !field && v < n && c[v].kind == Tok::Ident && (v + 1 >= n || c[v + 1].line != c[v].line || c[v + 1].is(";"));
			// members of an Enum class are values of the enum, not variables
			bool enumMember = false;
			for (auto &sy : d.syms)
				if (sy.kind == SymKind::EnumMember && sy.line == c[v].line && sy.col == c[v].col) enumMember = true;
			if (!enumMember && v < n && c[v].kind == Tok::Ident && (bare || (v + 1 < n && (c[i].is("let") ? (c[v + 1].is("=") || walrus) : c[v + 1].is("in"))))) {
				std::string tn;
				if (field) tn = r.typeName(r.exprType(v + 2));
				else if (c[i].is("let")) tn = r.typeUnion(v); // every type the variable holds
				else tn = r.typeName(r.typeOfVariable(c[v].text, v, 0));
				if (tn.empty()) tn = "NoType";
				out.push_back({{"position", pos(c[v].endLine, c[v].endCol)}, {"label", ": " + tn}, {"kind", 1}, {"paddingLeft", false}});
			}
		}
		// define function f(...) without "-> Type": what it returns
		if (c[i].is("function") && i + 2 < n && c[i + 1].kind == Tok::Ident && c[i + 2].is("(")) {
			int m = r.matching(i + 2);
			if (m > 0 && m + 1 < n && !c[m + 1].is("->")) {
				int sym = -1;
				for (size_t k = 0; k < d.syms.size(); k++)
					if ((d.syms[k].kind == SymKind::Function || d.syms[k].kind == SymKind::Method) && d.syms[k].line == c[i + 1].line && d.syms[k].col == c[i + 1].col) sym = (int)k;
				std::string rt = r.returnType(sym);
				if (!rt.empty())
					out.push_back({{"position", pos(c[m].endLine, c[m].endCol)}, {"label", "-> " + rt}, {"kind", 1}, {"paddingLeft", true}});
			}
		}
		// f(a, b): parameter names
		if (c[i].is("(") && i > 0 && c[i - 1].kind == Tok::Ident && c[i - 1].end == c[i].offset && !(i > 1 && c[i - 2].is("function"))) {
			int m = r.matching(i);
			if (m < 0 || m == i + 1) continue;
			Target t = r.calleeAt(i - 1);
			if (t.kind == Target::None || t.kind == Target::KeywordT || t.kind == Target::BuiltinMethodT) continue; // the method table has no parameter names
			auto argRanges = r.splitArgs(i, m);
			int argc = (int)argRanges.size();
			Callable storage;
			const Callable *cc = r.callable(t, storage, argc);
			if (!cc || cc->params.empty()) continue;
			// print(x), length(x): the name says it; an overloaded one (range(end)) shows which argument it is
			if (t.kind == Target::BuiltinFnT && cc->params.size() == 1 && t.builtin->sigs.size() < 2) continue;
			std::vector<int> starts;
			for (auto &ar : argRanges) starts.push_back(ar.first);
			auto &ps = cc->params;
			for (size_t a = 0; a < starts.size(); a++) {
				size_t pi = a < ps.size() ? a : ps.size() - 1;
				if (a >= ps.size() && !ps.back().variadic) break;
				auto &p = ps[pi];
				if (p.name.empty() || (p.variadic && a != pi)) continue; // *name: once, at its first argument
				int s0 = starts[a];
				int e0 = a + 1 < starts.size() ? starts[a + 1] - 2 : m - 1;
				std::string pn = p.name;
				if (!pn.empty() && pn[0] == '@') pn = pn.substr(1);
				if (s0 == e0 && c[s0].text == pn) continue;                                     // f(width) for width:
				if (c[s0].kind == Tok::Ident && s0 + 1 <= e0 && c[s0 + 1].is("=")) continue; // name = value
				if (c[s0].is("@") && s0 + 1 == e0 && c[e0].text == pn) continue;
				out.push_back({{"position", pos(c[s0].line, c[s0].col)}, {"label", p.mods + pn + ":"}, {"kind", 2}, {"paddingRight", true}});
			}
		}
	}
	return out;
}

// ---- semantic tokens: what each name is, so editors color namespaces, classes, methods, ... ------------

enum { STNamespace, STClass, STEnum, STEnumMember, STFunction, STMethod, STProperty, STParameter, STVariable, STType, STMacro };
enum { SMDeclaration = 1, SMReadonly = 2, SMDefaultLibrary = 4 };

json Server::semanticTokens(const Doc &d) {
	Resolver r(lib_, d);
	auto &c = d.code;
	std::set<std::string> keywords(lib_.keywords().begin(), lib_.keywords().end());
	for (const char *k : {"self", "super", "obj", "true", "false", "None", "NoType"}) keywords.insert(k);
	std::vector<int> data;
	int pl = 0, pc = 0;
	for (int i = 0; i < (int)c.size(); i++) {
		auto &t = c[i];
		if (t.kind != Tok::Ident) continue;
		if (i > 0 && c[i - 1].is("<<") && c[i - 1].end == t.offset && lib_.directive(t.text) && (i == 1 || c[i - 2].line != t.line)) { // <<import>>
			int line = t.line, col = d.utf16Col(t.line, t.col), len = d.utf16Col(t.line, t.endCol) - col;
			data.insert(data.end(), {line - pl, line == pl ? col - pc : col, len, STMacro, 0});
			pl = line;
			pc = col;
			continue;
		}
		if (keywords.count(t.text)) continue;
		bool afterDot = i > 0 && c[i - 1].is(".") && c[i - 1].end == t.offset;
		bool called = i + 1 < (int)c.size() && c[i + 1].is("(");
		Target tg = afterDot ? r.calleeAt(i) : r.resolve({t.text}, i);
		int type = -1, mods = 0;
		switch (tg.kind) {
		case Target::ModuleT: type = STNamespace; mods = SMDefaultLibrary; break;
		case Target::ClassRef: type = STClass; if (tg.cls) mods = SMDefaultLibrary; break;
		case Target::EnumT: type = STEnum; mods = SMDefaultLibrary; break;
		case Target::EnumMemberT: type = STEnumMember; mods = SMReadonly; break;
		case Target::FunctionT: type = STFunction;
			if (afterDot && i >= 2) { // Module.fn is a function, obj.fn and Class.fn a method
				Target b = r.resolve(r.chainEndingAt(i - 2), i - 2);
				type = b.kind == Target::ModuleT ? STFunction : STMethod;
			}
			mods = SMDefaultLibrary; break;
		case Target::BuiltinFnT: type = STFunction; mods = SMDefaultLibrary; break;
		case Target::BuiltinMethodT: type = STMethod; mods = SMDefaultLibrary; break;
		case Target::FieldT: type = STProperty; break;
		case Target::ValueT: type = afterDot ? STProperty : STVariable; mods = SMReadonly; break;
		case Target::ObjectT: case Target::PrimT: type = STVariable; break;
		case Target::LocalSymT: {
			auto &s = d.syms[tg.localSym];
			switch (s.kind) {
			case SymKind::Function: type = STFunction; break;
			case SymKind::Method: type = STMethod; break;
			case SymKind::Class: type = s.isEnum ? STEnum : STClass; break;
			case SymKind::TypeName: type = STType; break;
			case SymKind::Param: type = STParameter; break;
			case SymKind::Variable: type = STVariable; break;
			case SymKind::EnumMember: type = STEnumMember; mods = SMReadonly; break;
			default: type = STProperty; break;
			}
			if (s.line == t.line && s.col == t.col) mods |= SMDeclaration;
			break;
		}
		case Target::KeywordT:
			if (lib_.typeInfo(t.text)) { type = STType; mods = SMDefaultLibrary; }
			break;
		default:
			if (afterDot) type = called ? STMethod : STProperty;
		}
		if (type == STFunction && !afterDot && tg.kind == Target::BuiltinFnT && lib_.typeInfo(t.text) && !called) { type = STType; } // `x: int`
		if (afterDot && t.text.compare(0, 2, "__") == 0 && lib_.dunder(t.text)) { type = STProperty; mods = SMDefaultLibrary; } // __var_names__
		if (type == STVariable && !afterDot) { // a typed local: parameter or variable
			int fn = d.enclosingFunction(t.offset);
			for (auto &s : d.syms)
				if (s.owner == fn && fn >= 0 && s.name == t.text && s.kind == SymKind::Param) { type = STParameter; break; }
		}
		if (type < 0) continue;
		int line = t.line, col = d.utf16Col(t.line, t.col), len = d.utf16Col(t.line, t.endCol) - col;
		data.insert(data.end(), {line - pl, line == pl ? col - pc : col, len, type, mods});
		pl = line;
		pc = col;
	}
	return {{"data", data}};
}

// ---- folding: blocks and brackets over several lines, block comments, comment runs, imports ----------

json Server::foldingRanges(const Doc &d) {
	json out = json::array();
	auto range = [&](int a, int b, const char *kind) {
		if (b <= a) return;
		json j = {{"startLine", a}, {"endLine", b}};
		if (kind) j["kind"] = kind;
		out.push_back(j);
	};
	std::vector<int> open;
	for (auto &t : d.code) {
		if (t.kind != Tok::Punct) continue;
		if (t.is("{") || t.is("(") || t.is("[")) open.push_back(t.line);
		else if ((t.is("}") || t.is(")") || t.is("]")) && !open.empty()) {
			int a = open.back();
			open.pop_back();
			// the closing line stays visible when the bracket starts it: "}" or "} else: {"
			range(a, t.line - 1, nullptr);
		}
	}
	if (d.isModule && !d.code.empty()) { // top-level `#public:` / `#private:` sections run to the next tag or the end of the file
		int depth = 0, start = -1;
		for (size_t i = 0; i < d.code.size(); i++) {
			auto &t = d.code[i];
			if (t.is("{")) depth++;
			else if (t.is("}")) depth--;
			else if (depth == 0 && t.is("#") && i + 2 < d.code.size() && d.code[i + 2].is(":") &&
			         (d.code[i + 1].is("public") || d.code[i + 1].is("private") || d.code[i + 1].is("protected"))) {
				if (start >= 0) range(start, t.line - 1, nullptr);
				start = t.line;
			}
		}
		if (start >= 0) range(start, d.code.back().endLine, nullptr);
	}
	int runA = -1, runB = -1, impA = -1, impB = -1;
	for (auto &t : d.all) {
		if (t.kind != Tok::Comment) continue;
		if (t.endLine > t.line) { range(t.line, t.endLine, "comment"); continue; }
		if (t.line == runB + 1) runB = t.line;
		else { range(runA, runB, "comment"); runA = runB = t.line; }
	}
	range(runA, runB, "comment");
	for (auto &im : d.imports) {
		if (im.owner >= 0) continue;
		if (impB >= 0 && im.line <= impB + 1) impB = im.line;
		else { range(impA, impB, "imports"); impA = impB = im.line; }
	}
	range(impA, impB, "imports");
	return out;
}

// ---- formatting: the "format" object of the nearest ymm.json, else the editor's tab settings ---------

json Server::formatting(const Doc &d, const json &options, int fromLine, int toLine) {
	FormatOptions o;
	if (options.is_object()) {
		if (options.contains("tabSize") && options["tabSize"].is_number_integer()) o.indentSize = std::max(1, options["tabSize"].get<int>());
		if (options.contains("insertSpaces") && options["insertSpaces"].is_boolean()) o.useTabs = !options["insertSpaces"].get<bool>();
	}
	std::string path = uriToPath(d.uri);
	if (!path.empty()) loadFormatOptions(fs::path(path).parent_path().string(), o);
	else if (!folders_.empty()) loadFormatOptions(folders_[0], o);
	std::string out = formatText(d.text, o, fromLine, toLine);
	if (out == d.text) return json::array();
	int last = (int)d.lineStarts.size() - 1;
	return json::array({{{"range", range(d, 0, 0, last, d.lineLength(last))}, {"newText", out}}});
}

// ---- definition, references, symbols --------------------------------------------------------------

static std::vector<const Doc *> noDocs;

json Server::definition(const Doc &d, int line, int col16) {
	int off = d.toOffset(line, col16);
	// import "file.ymm"
	for (auto &t : d.code)
		if (t.kind == Tok::String && t.offset <= off && off <= t.end && t.offset > 0) {
			int p = d.tokenBefore(t.offset);
			bool isImport = false;
			for (int k = p; k >= 0 && k > p - 8; k--)
				if (d.code[k].is("import")) isImport = true;
			if (!isImport || t.text.size() < 2) continue;
			std::string target = resolveImportFile(d, t.text.substr(1, t.text.size() - 2));
			if (!target.empty())
				return {{"uri", pathToUri(target)},
					{"range", {{"start", {{"line", 0}, {"character", 0}}}, {"end", {{"line", 0}, {"character", 0}}}}}};
		}
	int idx = -1;
	for (size_t i = 0; i < d.code.size(); i++)
		if (d.code[i].kind == Tok::Ident && d.code[i].offset <= off && off <= d.code[i].end) { idx = (int)i; if (off < d.code[i].end) break; }
	if (idx < 0) return nullptr;
	Resolver r(lib_, d);
	auto chain = r.chainEndingAt(idx);
	Target t = r.resolve(chain, idx);
	int sym = -1;
	if (t.kind == Target::LocalSymT) sym = t.localSym;
	else if (t.kind == Target::ClassRef || t.kind == Target::ObjectT) sym = t.localClass;
	if (sym >= 0) {
		auto &s = d.syms[sym];
		return loc(d, s.line, s.col, s.endCol, d.uri);
	}
	if (t.kind == Target::None && chain.size() == 1) { // a name that `import a from "file.ymm"` brought in
		for (auto &im : d.imports) {
			if (!im.isFile) continue;
			if (!im.star && !im.names.empty() && std::find(im.names.begin(), im.names.end(), chain[0]) == im.names.end()) continue;
			std::string path = resolveImportFile(d, im.module);
			const Doc *w = path.empty() ? nullptr : loadFile(path);
			if (!w) continue;
			for (auto &s : w->syms)
				if (s.owner < 0 && !s.isPrivate && s.name == chain[0] && (s.kind == SymKind::Function || s.kind == SymKind::Class || s.kind == SymKind::Variable || s.kind == SymKind::TypeName))
					return loc(*w, s.line, s.col, s.endCol, w->uri);
		}
	}
	if (t.kind == Target::None && chain.size() == 1) { // a top-level name in another workspace file
		for (const Doc *w : workspaceDocs()) {
			if (w->uri == d.uri) continue;
			for (auto &s : w->syms)
				if (s.owner < 0 && s.name == chain[0] && (s.kind == SymKind::Function || s.kind == SymKind::Class || s.kind == SymKind::Variable || s.kind == SymKind::TypeName))
					return loc(*w, s.line, s.col, s.endCol, w->uri);
		}
	}
	return nullptr;
}

json Server::references(const Doc &d, int line, int col16) {
	int off = d.toOffset(line, col16);
	int idx = -1;
	for (size_t i = 0; i < d.code.size(); i++)
		if (d.code[i].kind == Tok::Ident && d.code[i].offset <= off && off <= d.code[i].end) { idx = (int)i; if (off < d.code[i].end) break; }
	json out = json::array();
	if (idx < 0) return out;
	const std::string name = d.code[idx].text;
	bool member = idx > 0 && d.code[idx - 1].is(".");
	for (size_t i = 0; i < d.code.size(); i++) {
		auto &t = d.code[i];
		if (t.kind != Tok::Ident || t.text != name) continue;
		if ((i > 0 && d.code[i - 1].is(".")) != member) continue;
		out.push_back(loc(d, t.line, t.col, t.endCol, d.uri));
	}
	return out;
}

static int lspKind(SymKind k, bool isEnum = false) {
	switch (k) {
	case SymKind::Function: return 12;
	case SymKind::Class: return isEnum ? 10 : 5;
	case SymKind::Method: return 6;
	case SymKind::TypeName: return 11; // Interface
	case SymKind::Field: return 8;
	case SymKind::EnumMember: return 22;
	default: return 13;
	}
}

json Server::documentSymbols(const Doc &d) {
	auto make = [&](const Sym &s) {
		return json{{"name", s.name}, {"detail", s.detail}, {"kind", lspKind(s.kind, s.isEnum)},
			{"range", range(d, s.rangeStartLine, 0, s.rangeEndLine, s.rangeEndCol)},
			{"selectionRange", range(d, s.line, s.col, s.line, s.endCol)}, {"children", json::array()}};
	};
	json out = json::array();
	for (size_t i = 0; i < d.syms.size(); i++) {
		auto &s = d.syms[i];
		if (s.owner >= 0 || s.kind == SymKind::Param || s.kind == SymKind::Method || s.kind == SymKind::Field || s.kind == SymKind::EnumMember) continue;
		json j = make(s);
		if (s.kind == SymKind::Class)
			for (auto &c : d.syms)
				if (c.owner == (int)i && (c.kind == SymKind::Method || c.kind == SymKind::Field || c.kind == SymKind::EnumMember))
					j["children"].push_back(make(c));
		out.push_back(j);
	}
	return out;
}

std::vector<const Doc *> Server::workspaceDocs() {
	std::vector<const Doc *> v;
	std::set<std::string> openPaths;
	for (auto &p : docs_) {
		v.push_back(p.second.get());
		openPaths.insert(pathKey(p.second->path));
	}
	static const std::set<std::string> skip = {"node_modules", "build", "third_party", "out", "dist"};
	int count = 0;
	for (auto &folder : folders_) {
		std::error_code ec;
		for (auto it = fs::recursive_directory_iterator(folder, fs::directory_options::skip_permission_denied, ec);
			 !ec && it != fs::recursive_directory_iterator() && count < 2000; it.increment(ec)) {
			auto name = it->path().filename().string();
			if (it->is_directory(ec)) {
				if ((!name.empty() && name[0] == '.') || skip.count(name)) it.disable_recursion_pending();
				continue;
			}
			if (it->path().extension() != ".ymm") continue;
			std::string path = it->path().string();
			if (openPaths.count(pathKey(path))) continue;
			count++;
			auto mt = (long long)fs::last_write_time(it->path(), ec).time_since_epoch().count();
			auto &c = fileCache_[path];
			if (!c.doc || c.mtime != mt) {
				std::ifstream f(path, std::ios::binary);
				std::stringstream ss;
				ss << f.rdbuf();
				c.doc = std::make_shared<Doc>();
				c.doc->uri = pathToUri(path);
				c.doc->update(ss.str());
				c.mtime = mt;
			}
			v.push_back(c.doc.get());
		}
	}
	return v;
}

json Server::workspaceSymbols(const std::string &query) {
	json out = json::array();
	std::string q = lower(query);
	auto matches = [&](const std::string &name) {
		std::string n = lower(name);
		size_t j = 0;
		for (char c : n) if (j < q.size() && c == q[j]) j++; // subsequence match
		return j == q.size();
	};
	for (const Doc *w : workspaceDocs())
		for (auto &s : w->syms) {
			if (s.kind == SymKind::Param || (s.kind == SymKind::Variable && s.owner >= 0) || !matches(s.name)) continue;
			json j = {{"name", s.name}, {"kind", lspKind(s.kind, s.isEnum)},
				{"location", loc(*w, s.line, s.col, s.endCol, w->uri)}};
			if (s.owner >= 0) j["containerName"] = w->syms[s.owner].name;
			out.push_back(j);
			if (out.size() >= 300) return out;
		}
	return out;
}

// ---- message dispatch ------------------------------------------------------------------------------

void Server::handle(const json &msg) {
	std::string method = msg.value("method", "");
	json id = msg.contains("id") ? msg["id"] : json();
	bool isRequest = msg.contains("id") && !method.empty();
	const json params = msg.contains("params") ? msg["params"] : json::object();
	if (method.empty()) return; // a response to something we sent

	auto onDoc = [&](auto fn) -> json {
		Doc *d = doc(params["textDocument"]["uri"].get<std::string>());
		if (!d) return nullptr;
		auto &p = params["position"];
		return fn(*d, p["line"].get<int>(), p["character"].get<int>());
	};

	try {
		if (method == "initialize") {
			if (params.contains("workspaceFolders") && params["workspaceFolders"].is_array())
				for (auto &f : params["workspaceFolders"]) folders_.push_back(uriToPath(f["uri"].get<std::string>()));
			else if (params.contains("rootUri") && params["rootUri"].is_string())
				folders_.push_back(uriToPath(params["rootUri"].get<std::string>()));
			if (params.contains("initializationOptions")) applySettings(params["initializationOptions"]);
			else applySettings(json::object());
			json caps = {{"textDocumentSync", {{"openClose", true}, {"change", 1}, {"save", {{"includeText", false}}}}},
				{"completionProvider", {{"triggerCharacters", json::array({".", "<", "#", "\"", "/", "%"})}, {"resolveProvider", false}}},
				{"hoverProvider", true},
				{"signatureHelpProvider", {{"triggerCharacters", json::array({"(", ","})}}},
				{"codeActionProvider", {{"codeActionKinds", json::array({"quickfix"})}}},
				{"inlayHintProvider", true},
				{"semanticTokensProvider", {{"legend", {{"tokenTypes", json::array({"namespace", "class", "enum", "enumMember", "function", "method", "property", "parameter", "variable", "type", "macro"})},
				                                         {"tokenModifiers", json::array({"declaration", "readonly", "defaultLibrary"})}}},
				                            {"full", true}}},
				{"documentFormattingProvider", true}, {"foldingRangeProvider", true}, {"documentRangeFormattingProvider", true},
				{"definitionProvider", true}, {"referencesProvider", true}, {"documentHighlightProvider", true},
				{"documentSymbolProvider", true}, {"workspaceSymbolProvider", true}};
			reply(id, {{"capabilities", caps}, {"serverInfo", {{"name", "ymm-lsp"}, {"version", YMM_LSP_VERSION}}}});
		} else if (method == "initialized") {
			if (compiler_.empty() && !warnedNoCompiler_) {
				warnedNoCompiler_ = true;
				notify("window/showMessage", {{"type", 2}, {"message", "ymm-lsp: no y-- compiler found (set ymm.path, env YMM, or install ymm); diagnostics are off."}});
			}
		} else if (method == "shutdown") {
			shutdown_ = true;
			reply(id, nullptr);
		} else if (method == "exit") {
			exit_ = true;
		} else if (method == "workspace/didChangeConfiguration") {
			if (params.contains("settings")) applySettings(params["settings"]);
			for (auto &p : docs_) scheduleDiagnostics(p.second->uri, true);
		} else if (method == "textDocument/didOpen") {
			auto &td = params["textDocument"];
			auto d = std::make_unique<Doc>();
			d->uri = td["uri"].get<std::string>();
			d->path = uriToPath(d->uri);
			d->version = td.value("version", 0);
			d->update(td.value("text", ""));
			std::string uri = d->uri;
			std::string dir = d->path.empty() ? "" : fs::path(d->path).parent_path().string();
			docs_[docKey(uri)] = std::move(d);
			// libraries may have been installed since the last scan, or sit next to a file in a new folder
			if (std::chrono::steady_clock::now() - lastScan_ > std::chrono::seconds(3) || (!dir.empty() && scannedDirs_.insert(dir).second)) scanLibraries();
			scheduleDiagnostics(uri, true);
		} else if (method == "textDocument/didChange") {
			if (Doc *d = doc(params["textDocument"]["uri"].get<std::string>())) {
				d->version = params["textDocument"].value("version", d->version);
				for (auto &c : params["contentChanges"]) {
					if (c.contains("range")) { // incremental change
						auto &r = c["range"];
						int a = d->toOffset(r["start"]["line"].get<int>(), r["start"]["character"].get<int>());
						int b = d->toOffset(r["end"]["line"].get<int>(), r["end"]["character"].get<int>());
						std::string t = d->text;
						t.replace(a, b - a, c["text"].get<std::string>());
						d->update(t);
					} else d->update(c["text"].get<std::string>());
				}
				if (settings_.onType) scheduleDiagnostics(d->uri, false);
			}
		} else if (method == "textDocument/didSave") {
			scheduleDiagnostics(params["textDocument"]["uri"].get<std::string>(), true);
		} else if (method == "textDocument/didClose") {
			std::string uri = params["textDocument"]["uri"].get<std::string>();
			docs_.erase(docKey(uri));
			due_.erase(docKey(uri));
			diags_.erase(docKey(uri));
			notify("textDocument/publishDiagnostics", {{"uri", uri}, {"diagnostics", json::array()}});
		} else if (method == "textDocument/completion") {
			reply(id, onDoc([&](const Doc &d, int l, int c) { return completion(d, l, c); }));
		} else if (method == "textDocument/hover") {
			reply(id, onDoc([&](const Doc &d, int l, int c) { return hover(d, l, c); }));
		} else if (method == "textDocument/foldingRange") {
			Doc *d = doc(params["textDocument"]["uri"].get<std::string>());
			reply(id, d ? foldingRanges(*d) : json::array());
		} else if (method == "textDocument/semanticTokens/full") {
			Doc *d = doc(params["textDocument"]["uri"].get<std::string>());
			reply(id, d ? semanticTokens(*d) : json(nullptr));
		} else if (method == "textDocument/formatting" || method == "textDocument/rangeFormatting") {
			Doc *d = doc(params["textDocument"]["uri"].get<std::string>());
			int a = 0, b = INT_MAX;
			if (params.contains("range")) {
				a = params["range"]["start"]["line"].get<int>();
				b = params["range"]["end"]["line"].get<int>();
				if (params["range"]["end"]["character"].get<int>() == 0 && b > a) b--;
			}
			reply(id, d ? formatting(*d, params.value("options", json::object()), a, b) : json::array());
		} else if (method == "textDocument/inlayHint") {
			Doc *d = doc(params["textDocument"]["uri"].get<std::string>());
			auto &rg = params["range"];
			reply(id, d ? inlayHints(*d, rg["start"]["line"].get<int>(), rg["end"]["line"].get<int>()) : json::array());
		} else if (method == "textDocument/codeAction") {
			Doc *d = doc(params["textDocument"]["uri"].get<std::string>());
			reply(id, d ? codeActions(*d, params.value("context", json::object())) : json::array());
		} else if (method == "textDocument/signatureHelp") {
			reply(id, onDoc([&](const Doc &d, int l, int c) { return signatureHelp(d, l, c); }));
		} else if (method == "textDocument/definition") {
			reply(id, onDoc([&](const Doc &d, int l, int c) { return definition(d, l, c); }));
		} else if (method == "textDocument/references") {
			reply(id, onDoc([&](const Doc &d, int l, int c) { return references(d, l, c); }));
		} else if (method == "textDocument/documentHighlight") {
			json refs = onDoc([&](const Doc &d, int l, int c) { return references(d, l, c); });
			json out = json::array();
			if (refs.is_array())
				for (auto &r : refs) out.push_back({{"range", r["range"]}, {"kind", 1}});
			reply(id, out);
		} else if (method == "textDocument/documentSymbol") {
			Doc *d = doc(params["textDocument"]["uri"].get<std::string>());
			reply(id, d ? documentSymbols(*d) : json::array());
		} else if (method == "workspace/symbol") {
			reply(id, workspaceSymbols(params.value("query", "")));
		} else if (isRequest) {
			replyError(id, -32601, "method not supported: " + method);
		}
	} catch (const std::exception &e) {
		if (isRequest) replyError(id, -32603, std::string("internal error: ") + e.what());
	}
}

} // namespace ymm
