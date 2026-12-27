#include "analysis.hpp"
#include <algorithm>
#include <map>
#include <regex>
#include <set>

namespace ymm {

// ---- Doc -------------------------------------------------------------------------------------------

int Doc::lineLength(int line) const {
	if (line < 0 || line >= (int)lineStarts.size()) return 0;
	int e = line + 1 < (int)lineStarts.size() ? lineStarts[line + 1] - 1 : (int)text.size();
	return e - lineStarts[line];
}

std::string Doc::lineText(int line) const {
	if (line < 0 || line >= (int)lineStarts.size()) return "";
	return text.substr(lineStarts[line], lineLength(line));
}

// LSP columns are UTF-16 code units; the tokenizer counts bytes.
int Doc::toOffset(int line, int col16) const {
	if (line < 0) return 0;
	if (line >= (int)lineStarts.size()) return (int)text.size();
	int off = lineStarts[line], end = off + lineLength(line), units = 0;
	while (off < end && units < col16) {
		unsigned char c = text[off];
		int len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
		units += len == 4 ? 2 : 1;
		off += len;
	}
	return std::min(off, end);
}

int Doc::utf16Col(int line, int byteCol) const {
	if (line < 0 || line >= (int)lineStarts.size()) return byteCol;
	int off = lineStarts[line], end = std::min(off + byteCol, (int)text.size()), units = 0;
	while (off < end) {
		unsigned char c = text[off];
		int len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
		units += len == 4 ? 2 : 1;
		off += len;
	}
	return units;
}

int Doc::tokenBefore(int offset) const {
	int lo = 0, hi = (int)code.size() - 1, r = -1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (code[mid].offset < offset) r = mid, lo = mid + 1;
		else hi = mid - 1;
	}
	return r;
}

int Doc::allTokenAt(int offset) const {
	for (size_t i = 0; i < all.size(); i++)
		if (all[i].offset <= offset && offset < all[i].end) return (int)i;
	return -1;
}

static int enclosing(const Doc &d, int offset, SymKind a, SymKind b) {
	int best = -1;
	for (size_t i = 0; i < d.syms.size(); i++) {
		auto &s = d.syms[i];
		if ((s.kind != a && s.kind != b) || s.bodyOpen < 0 || s.bodyClose < 0) continue;
		if (d.code[s.bodyOpen].offset <= offset && offset <= d.code[s.bodyClose].offset)
			if (best < 0 || d.code[s.bodyOpen].offset >= d.code[d.syms[best].bodyOpen].offset) best = (int)i;
	}
	return best;
}
int Doc::enclosingFunction(int offset) const { return enclosing(*this, offset, SymKind::Function, SymKind::Method); }
int Doc::enclosingClass(int offset) const { return enclosing(*this, offset, SymKind::Class, SymKind::Class); }

const Sym *Doc::findTop(SymKind k, const std::string &name) const {
	for (auto &s : syms)
		if (s.kind == k && s.owner < 0 && s.name == name) return &s;
	return nullptr;
}
int Doc::findClass(const std::string &name) const {
	for (size_t i = 0; i < syms.size(); i++)
		if (syms[i].kind == SymKind::Class && syms[i].name == name) return (int)i;
	return -1;
}

// ---- extraction ------------------------------------------------------------------------------------

namespace {
struct Extractor {
	Doc &d;
	std::vector<Token> &t;
	int n;
	std::vector<int> stack; // per open '{': sym index or -1
	std::vector<int> pending; // token index of '{' -> sym index (size n, -1 default)

	Extractor(Doc &doc) : d(doc), t(doc.code), n((int)doc.code.size()), pending(doc.code.size(), -1) {}

	bool isId(int i) const { return i >= 0 && i < n && t[i].kind == Tok::Ident; }
	bool is(int i, const char *s) const { return i >= 0 && i < n && t[i].is(s); }

	int innermost(SymKind a, SymKind b = SymKind::Class) const {
		for (int k = (int)stack.size() - 1; k >= 0; k--)
			if (stack[k] >= 0 && (d.syms[stack[k]].kind == a || d.syms[stack[k]].kind == b)) return stack[k];
		return -1;
	}
	int innermostFn() const { return innermost(SymKind::Function, SymKind::Method); }

	int addSym(SymKind k, int tokIdx, std::string detail, int rangeStartTok) {
		Sym s;
		s.kind = k;
		s.name = t[tokIdx].text;
		s.detail = std::move(detail);
		s.line = t[tokIdx].line;
		s.col = t[tokIdx].col;
		s.endCol = t[tokIdx].endCol;
		s.rangeStartLine = t[rangeStartTok].line;
		s.rangeEndLine = t[tokIdx].endLine;
		s.rangeEndCol = t[tokIdx].endCol;
		d.syms.push_back(std::move(s));
		return (int)d.syms.size() - 1;
	}

	std::string textBetween(int a, int b) const { // tokens a..b-1 as source text
		if (b <= a) return "";
		return d.text.substr(t[a].offset, t[b - 1].end - t[a].offset);
	}

	// matching ')' for the '(' at i, or -1
	int matchParen(int i) const {
		int depth = 0;
		for (int k = i; k < n; k++) {
			if (t[k].is("(")) depth++;
			else if (t[k].is(")") && --depth == 0) return k;
		}
		return -1;
	}
	// first '{' after i within a few tokens of a header
	int findOpen(int i) const {
		for (int k = i; k < n && k < i + 40; k++) {
			if (t[k].is("{")) return k;
			if (t[k].is("define") || t[k].is("let")) break;
		}
		return -1;
	}

	void params(int sym, int open, int close) {
		int depth = 0, start = open + 1;
		auto flush = [&](int end) {
			if (end <= start) return;
			std::string name;
			bool variadic = false;
			for (int k = start; k < end; k++) {
				if (t[k].is("*") || t[k].is("...")) variadic = true;
				else if (t[k].kind == Tok::Ident && !t[k].is("const")) { name = t[k].text; break; }
			}
			if (name.empty()) return;
			d.syms[sym].params.push_back((variadic ? "*" : "") + name);
			d.syms[sym].paramText.push_back(textBetween(start, end));
			int p = -1;
			for (int k = start; k < end; k++)
				if (t[k].kind == Tok::Ident && t[k].text == name) { p = k; break; }
			if (p >= 0) {
				int ps = addSym(SymKind::Param, p, textBetween(start, end), start);
				d.syms[ps].owner = sym;
			}
		};
		for (int k = open + 1; k < close; k++) {
			if (t[k].is("(") || t[k].is("[") || t[k].is("{")) depth++;
			else if (t[k].is(")") || t[k].is("]") || t[k].is("}")) depth--;
			else if (depth == 0 && t[k].is(",")) { flush(k); start = k + 1; }
		}
		flush(close);
	}

	void run() {
		for (int i = 0; i < n; i++) {
			if (t[i].is("{")) {
				stack.push_back(pending[i]);
				continue;
			}
			if (t[i].is("}")) {
				if (!stack.empty()) {
					int s = stack.back();
					stack.pop_back();
					if (s >= 0) {
						d.syms[s].bodyClose = i;
						d.syms[s].rangeEndLine = t[i].endLine;
						d.syms[s].rangeEndCol = t[i].endCol;
					}
				}
				continue;
			}
			if (t[i].kind != Tok::Ident) continue;
			const std::string &w = t[i].text;
			if (w == "define" && is(i + 1, "function") && isId(i + 2)) {
				int nameTok = i + 2;
				int open = is(nameTok + 1, "(") ? nameTok + 1 : -1;
				int close = open >= 0 ? matchParen(open) : -1;
				int body = findOpen(close >= 0 ? close + 1 : nameTok + 1);
				int cls = stack.empty() ? -1 : stack.back();
				bool method = cls >= 0 && d.syms[cls].kind == SymKind::Class;
				int hdrEnd = body >= 0 ? body : (close >= 0 ? close + 1 : nameTok + 1);
				std::string detail = textBetween(i, hdrEnd);
				while (!detail.empty() && (detail.back() == ' ' || detail.back() == ':')) detail.pop_back();
				int s = addSym(method ? SymKind::Method : SymKind::Function, nameTok, detail, i);
				d.syms[s].owner = method ? cls : innermostFn();
				d.syms[s].bodyOpen = body;
				if (body >= 0) pending[body] = s;
				if (open >= 0 && close >= 0) params(s, open, close);
			} else if (w == "define" && is(i + 1, "class") && isId(i + 2)) {
				int nameTok = i + 2;
				int body = findOpen(nameTok + 1);
				std::string parent;
				for (int k = nameTok + 1; k < (body < 0 ? n : body); k++)
					if (t[k].is("inherits") && isId(k + 1)) parent = t[k + 1].text;
				std::string detail = textBetween(i, body >= 0 ? body : nameTok + 1);
				while (!detail.empty() && (detail.back() == ' ' || detail.back() == ':')) detail.pop_back();
				int s = addSym(SymKind::Class, nameTok, detail, i);
				d.syms[s].parent = parent;
				d.syms[s].isEnum = parent == "Enum";
				d.syms[s].bodyOpen = body;
				if (body >= 0) pending[body] = s;
			} else if (w == "define" && is(i + 1, "type") && isId(i + 2) && (is(i + 3, "=") || is(i + 3, "["))) {
				// `define type Name[P] = right side`: one line, a name for a type or a constraint
				int e = i + 3;
				while (e < n && t[e].line == t[i].line) e++;
				addSym(SymKind::TypeName, i + 2, textBetween(i, e), i);
			} else if (w == "let") {
				int k = i + 1;
				while (is(k, "const") || is(k, "private") || is(k, "public") || is(k, "protected") || is(k, "cached")) k++;
				if (!isId(k)) continue;
				if (is(k, "self") && is(k + 1, ".") && isId(k + 2)) { // let self.x: a field of the class
					int cls = innermost(SymKind::Class);
					if (cls < 0) {
						// inside a method the class is the method's owner
						int fn = innermostFn();
						if (fn >= 0 && d.syms[fn].kind == SymKind::Method) cls = d.syms[fn].owner;
					}
					bool dup = false;
					for (auto &s : d.syms)
						if (s.kind == SymKind::Field && s.owner == cls && s.name == t[k + 2].text) dup = true;
					if (cls >= 0 && !dup) {
						int s = addSym(SymKind::Field, k + 2, "let self." + t[k + 2].text, i);
						d.syms[s].owner = cls;
					}
					continue;
				}
				int top = stack.empty() ? -1 : stack.back();
				if (top >= 0 && d.syms[top].kind == SymKind::Class) {
					int s = addSym(d.syms[top].isEnum ? SymKind::EnumMember : SymKind::Field, k, textBetween(i, k + 1), i);
					d.syms[s].owner = top;
				} else {
					// detail: the statement up to the end of its line
					int e = k + 1;
					while (e < n && t[e].line == t[k].line) e++;
					int s = addSym(SymKind::Variable, k, textBetween(i, e), i);
					d.syms[s].owner = innermostFn();
				}
			} else if (w == "for") {
				int k = i + 1;
				std::vector<int> ids;
				while (isId(k) && !t[k].is("in")) {
					ids.push_back(k);
					k++;
					if (is(k, ",")) k++;
					else break;
				}
				if (is(k, "in"))
					for (int id : ids) {
						int s = addSym(SymKind::Variable, id, "for " + t[id].text + " in ...", i);
						d.syms[s].owner = innermostFn();
					}
			} else if (w == "as" && i > 0) {
				// catch ... as e
				bool afterCatch = false, afterIs = false;
				for (int k = i - 1; k >= 0 && k > i - 40; k--) {
					if (t[k].is("{") || t[k].is("}")) break;
					if (t[k].is("catch")) { afterCatch = true; break; }
					if (t[k].is("is") || t[k].is("!==") || t[k].is("===")) { afterIs = true; break; }
				}
				int nm = i + 1; // `as @n`, `as $n`, `as const n`, `as @const n`
				while (is(nm, "@") || is(nm, "$") || is(nm, "const")) nm++;
				if (isId(nm) && (afterCatch || afterIs)) {
					std::string detail = afterCatch ? "catch ... as " + t[nm].text : "";
					if (afterIs) {
						int a = i;
						while (a > 0 && !(t[a - 1].is("{") || t[a - 1].is("}") || t[a - 1].is("if") || t[a - 1].is("elif") || t[a - 1].is("while") || t[a - 1].is("and"))) a--;
						detail = textBetween(a, nm + 1);
					}
					int s = addSym(SymKind::Variable, nm, detail, i);
					d.syms[s].owner = innermostFn();
				}
			} else if (w == "import") {
				Import im;
				int k = i + 1;
				im.owner = innermostFn();
				auto setLoc = [&](int tk) { im.line = t[tk].line; im.col = t[tk].col; im.endCol = t[tk].endCol; };
				if (k < n && t[k].kind == Tok::String) {
					im.isFile = true;
					im.module = t[k].text.size() >= 2 ? t[k].text.substr(1, t[k].text.size() - 2) : "";
					setLoc(k);
				} else {
					if (is(k, "*")) { im.star = true; k++; }
					else {
						while (isId(k) && !t[k].is("from")) {
							im.names.push_back(t[k].text);
							k++;
							if (is(k, ",")) k++;
							else break;
						}
					}
					if (is(k, "from")) {
						k++;
						if (k < n && t[k].kind == Tok::String) {
							im.isFile = true;
							im.module = t[k].text.size() >= 2 ? t[k].text.substr(1, t[k].text.size() - 2) : "";
							setLoc(k);
						} else if (isId(k)) {
							im.module = t[k].text;
							setLoc(k);
						} else continue;
					} else if (im.names.size() == 1 && !im.star) {
						// "import X": the name is the module
						im.module = im.names[0];
						im.names.clear();
						setLoc(k - 1);
					} else continue;
				}
				d.imports.push_back(im);
			}
		}
	}
};
} // namespace

// `#mode=strict`: only a shebang, blanks and comments may come before the pragma
static bool hasStrictPragma(const std::string &t) {
	size_t i = 0, n = t.size();
	if (t.compare(0, 2, "#!") == 0) while (i < n && t[i] != '\n') i++;
	while (i < n) {
		char c = t[i];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') i++;
		else if (c == '~') while (i < n && t[i] != '\n') i++;
		else if (c == '`') { i++; while (i < n && t[i] != '`') i++; if (i < n) i++; }
		else if (c == '#' && t.compare(i, 5, "#mode") == 0) {
			i += 5;
			while (i < n && (t[i] == ' ' || t[i] == '\t')) i++;
			if (i < n && t[i] == '=') {
				i++;
				while (i < n && (t[i] == ' ' || t[i] == '\t')) i++;
				return t.compare(i, 6, "strict") == 0 && (i + 6 >= n || !(std::isalnum((unsigned char)t[i + 6]) || t[i + 6] == '_'));
			}
			return false;
		} else return false;
	}
	return false;
}

// `#module [name]` in the head of the file (only comments, blanks, a shebang and `#mode=...` before it), and which top-level
// names stand after a `#private:` line (docs/modules.md): importers see the public names only
static void markModule(Doc &d) {
	d.isModule = false;
	d.moduleName.clear();
	auto &c = d.code;
	for (size_t i = 0; i + 1 < c.size(); i++) {
		if (c[i].is("#") && c[i + 1].is("mode")) { // #mode = strict
			size_t k = i + 2;
			while (k < c.size() && c[k].line == c[i].line) k++;
			i = k - 1;
			continue;
		}
		if (c[i].is("#") && c[i + 1].is("module") && c[i].end == c[i + 1].offset) {
			d.isModule = true;
			if (i + 2 < c.size() && c[i + 2].line == c[i].line && c[i + 2].kind == Tok::Ident) d.moduleName = c[i + 2].text;
		}
		break;
	}
	if (!d.isModule) return;
	std::vector<std::pair<int, bool>> tags; // line of a top-level section tag, true for #private:
	int depth = 0;
	for (size_t i = 0; i < c.size(); i++) {
		if (c[i].is("{")) depth++;
		else if (c[i].is("}")) depth--;
		else if (depth == 0 && c[i].is("#") && i + 2 < c.size() && c[i + 2].is(":") && (c[i + 1].is("private") || c[i + 1].is("public") || c[i + 1].is("protected")))
			tags.push_back({c[i].line, c[i + 1].is("private")});
	}
	for (auto &s : d.syms) {
		if (s.owner >= 0) continue;
		bool priv = false;
		for (auto &t : tags) if (t.first <= s.line) priv = t.second;
		s.isPrivate = priv;
	}
}

void Doc::update(const std::string &newText) {
	text = newText;
	strict = hasStrictPragma(text);
	all = tokenize(text);
	code.clear();
	for (auto &t : all)
		if (t.kind != Tok::Comment) code.push_back(t);
	lineStarts.assign(1, 0);
	for (size_t i = 0; i < text.size(); i++)
		if (text[i] == '\n') lineStarts.push_back((int)i + 1);
	syms.clear();
	imports.clear();
	Extractor(*this).run();
	markModule(*this);
}

// ---- resolution ------------------------------------------------------------------------------------

std::vector<std::string> Resolver::chainEndingAt(int idx) const {
	std::vector<std::string> chain;
	int i = idx;
	while (i >= 0 && doc.code[i].kind == Tok::Ident) {
		chain.insert(chain.begin(), doc.code[i].text);
		if (i >= 2 && doc.code[i - 1].is(".") && doc.code[i - 2].kind == Tok::Ident && doc.code[i - 1].line == doc.code[i].line) i -= 2; // no statement terminator: a dot at a line start is not a chain
		else break;
	}
	return chain;
}

const Module *Resolver::moduleFor(const std::string &name) const { return lib.find(name); }

std::vector<const Module *> Resolver::importedModules(int offset) const {
	std::vector<const Module *> v;
	int fn = doc.enclosingFunction(offset);
	for (auto &im : doc.imports) {
		if (im.isFile) continue;
		if (im.owner >= 0 && im.owner != fn) continue;
		if (auto *m = lib.find(im.module)) v.push_back(m);
	}
	return v;
}

static std::string stripType(std::string r) {
	while (!r.empty() && (r.back() == '?' || r.back() == ' ')) r.pop_back();
	return r;
}

Target Resolver::member(const Target &base, const std::string &name) const {
	Target t;
	t.name = name;
	if (base.kind == Target::PrimT) { // a method of a built-in value
		if (!methodOverloads(base.name, name).empty()) { t.kind = Target::BuiltinMethodT; t.recv = base.name; }
		return t;
	}
	switch (base.kind) {
	case Target::ModuleT: {
		const Module *m = base.mod;
		t.mod = m;
		t.qualifier = m->name;
		if (auto *f = m->function(name)) { t.kind = Target::FunctionT; t.fn = f; t.doc = f->doc; t.text = f->label(m->name); }
		else if (auto *c = m->cls(name)) { t.kind = Target::ClassRef; t.cls = c; t.doc = c->doc; t.text = "class " + m->name + "." + c->name; }
		else if (auto *e = m->enumDef(name)) { t.kind = Target::EnumT; t.en = e; t.doc = e->doc; t.text = "enum " + m->name + "." + e->name; }
		else if (auto *tn = m->typeName(name)) { t.kind = Target::ValueT; t.val = tn; t.doc = tn->doc; t.text = "define type " + m->name + "." + tn->type; }
		else if (auto *v = m->value(name)) { t.kind = Target::ValueT; t.val = v; t.doc = v->doc; t.text = m->name + "." + v->name + (v->type.empty() ? "" : ": " + v->type); }
		break;
	}
	case Target::ClassRef: {
		if (base.cls) {
			t.mod = base.mod;
			t.qualifier = (base.mod ? base.mod->name + "." : "") + base.cls->name;
			if (auto *f = base.cls->staticFn(name)) { t.kind = Target::FunctionT; t.fn = f; t.doc = f->doc; t.text = f->label(t.qualifier); }
			else for (auto &c : base.cls->constants)
				if (c.name == name) { t.kind = Target::ValueT; t.val = &c; t.doc = c.doc; t.text = t.qualifier + "." + c.name + (c.type.empty() ? "" : ": " + c.type); }
		} else if (base.localClass >= 0) {
			for (size_t i = 0; i < doc.syms.size(); i++)
				if (doc.syms[i].owner == base.localClass && doc.syms[i].name == name) {
					t.kind = Target::LocalSymT; t.localSym = (int)i; t.text = doc.syms[i].detail;
					break;
				}
		}
		break;
	}
	case Target::EnumT:
		for (auto &m : base.en->members)
			if (m.first == name) {
				t.kind = Target::EnumMemberT;
				t.mod = base.mod;
				t.text = base.en->name + "." + m.first + (m.second.empty() ? "" : " = " + m.second);
				t.doc = base.en->doc;
			}
		break;
	case Target::ObjectT: {
		if (base.cls) {
			t.mod = base.mod;
			t.qualifier = (base.mod ? base.mod->name + "." : "") + base.cls->name;
			const ClassDef *c = base.cls;
			for (int depth = 0; c && depth < 8; depth++) { // walk parents inside the same module
				if (auto *f = c->method(name)) { t.kind = Target::FunctionT; t.fn = f; t.doc = f->doc; t.text = f->label(base.cls->name); break; }
				if (std::find(c->fields.begin(), c->fields.end(), name) != c->fields.end()) {
					t.kind = Target::FieldT;
					t.text = "(field) " + base.cls->name + "." + name;
					t.doc = c->doc;
					break;
				}
				// statics and constants are reachable through an object too (Keyboard().is_down(k))
				if (auto *f = c->staticFn(name)) { t.kind = Target::FunctionT; t.fn = f; t.doc = f->doc; t.text = f->label(base.cls->name); break; }
				bool hit = false;
				for (auto &k : c->constants)
					if (k.name == name) { t.kind = Target::ValueT; t.val = &k; t.doc = k.doc; t.text = base.cls->name + "." + k.name + (k.type.empty() ? "" : ": " + k.type); hit = true; break; }
				if (hit) break;
				c = (c->parent.empty() || !base.mod) ? nullptr : base.mod->cls(c->parent);
			}
		} else if (base.localClass >= 0) {
			int cls = base.localClass;
			for (int depth = 0; cls >= 0 && depth < 8; depth++) {
				bool found = false;
				for (size_t i = 0; i < doc.syms.size(); i++)
					if (doc.syms[i].owner == cls && doc.syms[i].name == name) {
						t.kind = Target::LocalSymT; t.localSym = (int)i; t.text = doc.syms[i].detail;
						found = true;
						break;
					}
				if (found) break;
				cls = doc.findClass(doc.syms[cls].parent);
			}
		}
		break;
	}
	default: break;
	}
	return t;
}

// ---- types of expressions ------------------------------------------------------------------------------

static const std::set<std::string> kPrimitive = {"int", "float", "num", "str", "string", "bool", "bigint", "list", "dict", "set", "tuple",
                                                  "vector", "function", "lambda", "range", "any", "bytes", "int8", "int16", "int32", "int64",
                                                  "uint8", "uint16", "uint32", "uint64", "byte", "float32", "float64", "object", "class", "NoType"};

// "function[(int) -> str]" / "function(x: int) -> str" / "lambda(x) -> str": the result type text, "" when there is none
static std::string functionResult(const std::string &t) {
	int base = t.rfind("function[", 0) == 0 ? 1 : (t.rfind("function(", 0) == 0 || t.rfind("lambda(", 0) == 0) ? 0 : -1;
	if (base < 0) return "";
	int depth = 0;
	for (size_t k = 0; k + 4 <= t.size(); k++) {
		char ch = t[k];
		if (ch == '(' || ch == '[') depth++;
		else if (ch == ')' || ch == ']') depth--;
		else if (depth == base && t.compare(k, 4, " -> ") == 0) {
			std::string r = t.substr(k + 4);
			if (base == 1 && !r.empty() && r.back() == ']') r.pop_back();
			return r;
		}
	}
	return "";
}
static bool isFunctionType(const std::string &t) { return t.rfind("function(", 0) == 0 || t.rfind("function[", 0) == 0 || t.rfind("lambda(", 0) == 0; }

static std::vector<std::string> topAlternatives(const std::string &t) {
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

int Resolver::matching(int idx) const {
	auto &c = doc.code;
	if (idx < 0 || idx >= (int)c.size()) return -1;
	std::string o = c[idx].text;
	std::string open = "([{", close = ")]}";
	size_t oi = open.find(o), ci = close.find(o);
	if (o.size() != 1 || (oi == std::string::npos && ci == std::string::npos)) return -1;
	int dir = oi != std::string::npos ? 1 : -1;
	std::string a = o, b = std::string(1, dir == 1 ? close[oi] : open[ci]);
	int depth = 0;
	for (int i = idx; i >= 0 && i < (int)c.size(); i += dir) {
		if (c[i].kind != Tok::Punct) continue;
		if (c[i].text == a) depth++;
		else if (c[i].text == b && --depth == 0) return i;
	}
	return -1;
}

// index of the ">" closing a vector literal opened at idx, or -1
static int vectorClose(const std::vector<Token> &c, int idx) {
	int depth = 0;
	for (int k = idx + 1; k < (int)c.size() && c[k].line == c[idx].line; k++) {
		if (c[k].kind != Tok::Punct) continue;
		if (c[k].is("(") || c[k].is("[") || c[k].is("{")) depth++;
		else if (c[k].is(")") || c[k].is("]") || c[k].is("}")) { if (--depth < 0) return -1; }
		else if (depth == 0 && c[k].is(">")) return k;
		else if (depth == 0 && c[k].is("<")) { int m = vectorClose(c, k); if (m < 0) return -1; k = m; }
	}
	return -1;
}

// the parts of a type text between top-level commas: "str, list[int]" -> {"str", "list[int]"}
static std::vector<std::string> splitTypes(const std::string &t) {
	std::vector<std::string> out;
	int depth = 0;
	std::string cur;
	for (char ch : t) {
		if (ch == '[') depth++;
		if (ch == ']') depth--;
		if (ch == ',' && depth == 0) { out.push_back(cur); cur.clear(); continue; }
		cur += ch;
	}
	out.push_back(cur);
	for (auto &x : out) {
		size_t a = x.find_first_not_of(' '), b = x.find_last_not_of(' ');
		x = a == std::string::npos ? "" : x.substr(a, b - a + 1);
	}
	return out;
}


std::string Resolver::typeTextAt(int k, int &end) const {
	auto &c = doc.code;
	int n = (int)c.size();
	end = k;
	if (k < 0 || k >= n) return "";
	int line = c[k].line;
	std::string out;
	auto group = [&](int open) { // the bracket group at `open`, as text; returns its closing index
		int m = matching(open);
		if (m < 0) return -1;
		std::string g = "[";
		for (int q = open + 1; q < m; q++) {
			if (c[q].is(",")) g += ", ";
			else if (c[q].is("->")) g += " -> ";
			else if (c[q].is("|")) g += " | ";
			else g += c[q].text;
		}
		out += g + "]";
		return m;
	};
	for (;;) {
		if (k >= n || c[k].line != line || c[k].kind != Tok::Ident) break;
		out += c[k].text;
		end = k++;
		while (k + 1 < n && c[k].is(".") && c[k + 1].kind == Tok::Ident && c[k].line == line) { out += "." + c[k + 1].text; end = k + 1; k += 2; }
		if (k < n && c[k].is("(") && c[k - 1].end == c[k].offset) { // `list()[int]`, `object()`, or a default `int(3)`
			int m = matching(k);
			if (m < 0) break;
			end = m;
			k = m + 1;
		}
		if (k < n && c[k].is("[") && c[k - 1].end == c[k].offset) {
			int m = group(k);
			if (m < 0) break;
			end = m;
			k = m + 1;
		}
		if (k < n && c[k].is("?") && c[k].line == line) { end = k++; }
		if (k < n && c[k].is("|") && c[k].line == line && k + 1 < n && c[k + 1].kind == Tok::Ident) { out += " | "; k++; continue; }
		break;
	}
	return out;
}

Target Resolver::narrowedAt(const std::string &name, int tokIdx) const {
	Target none;
	auto &c = doc.code;
	int n = (int)c.size();
	if (tokIdx < 0 || tokIdx >= n) return none;
	// 1. `... name is T as [@|$|const] x` right at the binding itself
	{
		int b = tokIdx - 1;
		while (b >= 0 && (c[b].is("@") || c[b].is("$") || c[b].is("const"))) b--;
		if (b >= 0 && c[b].is("as") && c[tokIdx].text == name) {
			for (int k = b - 1; k >= 0 && k > b - 40 && c[k].line >= c[b].line - 1; k--) {
				if (c[k].is("{") || c[k].is("}")) break;
				if (c[k].is("is") && k + 1 < b) {
					if (c[k + 1].is("not")) return none;
					int e = k + 1;
					std::string ty = typeTextAt(k + 1, e);
					if (e == b - 1 && !ty.empty()) return typeFromText(ty, nullptr);
					return none;
				}
			}
		}
	}
	// 2. inside `if name is T: {` (and-chains), also `elif` and `while`
	int depth = 0;
	for (int k = tokIdx - 1; k >= 0; k--) {
		if (c[k].is("}")) depth++;
		else if (c[k].is("{")) {
			if (depth > 0) { depth--; continue; }
			// the header of this block: back to if / elif / while on the way, within one statement
			int h = k - 1, lim = std::max(0, k - 60);
			bool found = false;
			for (; h >= lim; h--) {
				if (c[h].is("}") || c[h].is("{")) break;
				if (c[h].is("if") || c[h].is("elif") || c[h].is("while")) { found = true; break; }
			}
			if (!found) continue;
			bool hasOr = false;
			for (int q = h + 1; q < k; q++) if (c[q].is("or") || c[q].is("not") || c[q].is("nor") || c[q].is("xor")) hasOr = true;
			if (hasOr) continue;
			for (int q = h + 1; q + 1 < k; q++) {
				if (!(c[q].kind == Tok::Ident && c[q].text == name && c[q + 1].is("is")) || (q > 0 && c[q - 1].is("."))) continue;
				if (q + 2 < k && c[q + 2].is("not")) continue;
				int e = q + 2;
				std::string ty = typeTextAt(q + 2, e);
				if (!ty.empty()) {
					Target r = typeFromText(ty, nullptr);
					if (r.kind != Target::None) return r;
				}
			}
		}
	}
	return none;
}

int Resolver::exprEnd(int start) const {
	auto &c = doc.code;
	int i = start, last = start;
	if (start < (int)c.size() && c[start].is("<")) { // <x, y> ...
		int m = vectorClose(c, start);
		if (m > 0) { last = m; i = m + 1; }
	}
	while (i < (int)c.size()) {
		auto &t = c[i];
		if (i > start && t.line > c[last].endLine) break; // a new line ends the statement
		if (t.kind == Tok::Punct && (t.text == "(" || t.text == "[" || t.text == "{")) {
			int m = matching(i);
			if (m < 0) return (int)c.size() - 1;
			last = i = m;
			i++;
			continue;
		}
		if (t.kind == Tok::Punct && (t.text == ")" || t.text == "]" || t.text == "}" || t.text == "," || t.text == ";" || t.text == ":")) break;
		if (t.is("do") || t.is("then")) break;
		last = i++;
	}
	return last;
}

int Resolver::exprStartBefore(int idx) const {
	auto &c = doc.code;
	int i = idx;
	while (i >= 0) {
		if (c[i].kind == Tok::Punct && (c[i].text == ")" || c[i].text == "]")) {
			int m = matching(i);
			if (m < 0) return i + 1;
			i = m;
			if (i > 0 && c[i - 1].kind == Tok::Ident && !c[i - 1].is("if") && !c[i - 1].is("while") && !c[i - 1].is("return") && !c[i - 1].is("in")) { i--; }
			else if (c[i].text == "(") return i; // a parenthesized expression
		}
		if (c[i].kind == Tok::String || c[i].kind == Tok::FString || c[i].kind == Tok::Number) return i; // "a,b".replace(...)
		if (c[i].kind != Tok::Ident && !(c[i].kind == Tok::Punct && c[i].text == "(")) return i + 1;
		if (i >= 1 && c[i - 1].is(".") && c[i - 1].line == c[i].line) { i -= 2; continue; }
		return i;
	}
	return 0;
}

static std::string trimS(std::string x) {
	size_t a = x.find_first_not_of(" \t\n"), b = x.find_last_not_of(" \t\n");
	return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
}

Target Resolver::typeFromText(const std::string &text0, const Module *ctx) const {
	Target t;
	std::string text = trimS(text0);
	while (!text.empty() && (text.back() == '?')) text.pop_back();
	if (isFunctionType(text)) { // a function type; its "->" part may hold a |
		t.kind = Target::PrimT;
		t.name = text;
		return t;
	}
	// A | B | None: the one alternative that is not None
	auto altsAll = topAlternatives(text);
	if (altsAll.size() > 1) {
		std::vector<std::string> alts;
		for (auto &x : altsAll) {
			std::string a = trimS(x);
			if (!a.empty() && a != "None" && a != "list" && a != "vector") alts.push_back(a);
		}
		if (alts.size() == 1) return typeFromText(alts[0], ctx);
		if (alts.empty()) return t;
		// several: keep the first class among them (the documented object type), else the union itself as a plain type
		for (auto &a : alts) {
			Target x = typeFromText(a, ctx);
			if (x.kind == Target::ObjectT) return x;
		}
		t.kind = Target::PrimT;
		t.name = text;
		return t;
	}
	if (text.empty() || text == "None" || text == "any") return t;
	std::string base = text.substr(0, text.find('['));
	if (kPrimitive.count(base)) {
		t.kind = Target::PrimT;
		t.name = base == "string" ? "str" + text.substr(6) : text;
		return t;
	}
	auto obj = [&](const Module *m, const ClassDef *c) {
		t.kind = Target::ObjectT; t.mod = m; t.cls = c; t.name = c->name;
		return t;
	};
	size_t dot = text.find('.');
	if (dot != std::string::npos) {
		const Module *m = lib.find(text.substr(0, dot));
		if (m) {
			std::string n = text.substr(dot + 1);
			if (auto *c = m->cls(n)) return obj(m, c);
			if (m->enumDef(n)) { t.kind = Target::PrimT; t.name = n; return t; }
		}
		return t;
	}
	if (ctx) {
		if (auto *c = ctx->cls(text)) return obj(ctx, c);
		if (ctx->enumDef(text)) { t.kind = Target::PrimT; t.name = text; return t; }
	}
	int lc = doc.findClass(text);
	if (lc >= 0) { t.kind = Target::ObjectT; t.localClass = lc; t.name = text; return t; }
	for (auto *m : lib.modules())
		if (auto *c = m->cls(text)) return obj(m, c);
	return t;
}

std::string Resolver::typeName(const Target &t) const {
	if (t.kind == Target::ObjectT) return t.cls ? t.cls->name : t.localClass >= 0 ? doc.syms[t.localClass].name : "";
	if (t.kind == Target::PrimT) return t.name;
	return "";
}

Target Resolver::callOf(const Target &callee, int depth, int argc) const {
	Target none;
	if (depth > 6) return none;
	if (callee.kind == Target::BuiltinMethodT) {
		auto ovs = methodOverloads(callee.recv, callee.name);
		const BuiltinMethod *pick = nullptr;
		for (auto *m : ovs) { // the overload taking argc arguments
			if (!m->typed) continue;
			int req = 0, max = 0;
			bool var = false;
			for (auto &p : m->params) { Param q = parseParamText(p); if (q.variadic) var = true; else { max++; if (!q.optional) req++; } }
			if (argc < 0 || (argc >= req && (var || argc <= max))) { pick = m; break; }
		}
		if (!pick) return none;
		std::string r = methodResult(*pick, callee.recv);
		return r.empty() ? none : typeFromText(r, nullptr);
	}
	if (callee.kind == Target::PrimT && isFunctionType(callee.name)) {
		std::string r = functionResult(callee.name);
		return r.empty() ? none : typeFromText(r, nullptr);
	}
	if (callee.kind == Target::ClassRef) {
		Target obj;
		obj.kind = Target::ObjectT; obj.mod = callee.mod; obj.cls = callee.cls; obj.localClass = callee.localClass; obj.name = callee.name;
		return obj;
	}
	if (callee.kind == Target::FunctionT && callee.fn) return typeFromText(callee.fn->returns, callee.mod);
	if (callee.kind == Target::BuiltinFnT && callee.builtin) {
		// conversions are named after their type: int(x), float(x), string(x), list(x), ...
		std::string n = callee.builtin->name == "string" ? "str" : callee.builtin->name;
		if (kPrimitive.count(n) && n != "range" && n != "function" && n != "any") { Target r; r.kind = Target::PrimT; r.name = n; return r; }
		if (n == "range") { Target r; r.kind = Target::PrimT; r.name = "range"; return r; }
		size_t arrow = callee.builtin->sig.find("->");
		if (arrow != std::string::npos) return typeFromText(callee.builtin->sig.substr(arrow + 2), nullptr);
		return none;
	}
	if (callee.kind == Target::LocalSymT && callee.localSym >= 0) {
		auto &s = doc.syms[callee.localSym];
		if ((s.kind != SymKind::Function && s.kind != SymKind::Method) || s.bodyOpen < 0 || s.bodyClose < 0) return none;
		if (exact_) { // only a declared "-> Type"
			for (int i = s.bodyOpen - 1; i > 0 && i > s.bodyOpen - 40; i--)
				if (doc.code[i].is("->")) {
					int e = i + 1;
					return typeFromText(typeTextAt(i + 1, e), nullptr);
				}
			return none;
		}
		// a declared return type "): Type: {" or the first `return expr` of the body
		for (int i = s.bodyOpen - 1; i > 0 && i > s.bodyOpen - 40; i--)
			if (doc.code[i].is("->") && i + 1 < s.bodyOpen) {
				int e = i + 1; // -> Type, -> Module.Type, -> list[int], -> A | B, -> bool(false)
				return typeFromText(typeTextAt(i + 1, e), nullptr);
			}
		for (int i = s.bodyOpen + 1; i < s.bodyClose; i++)
			if (doc.code[i].is("return") && i + 1 < s.bodyClose && doc.code[i + 1].line == doc.code[i].line) {
				Target r = exprType(i + 1, -1, depth + 1);
				if (r.kind != Target::None) return r;
			}
	}
	return none;
}

Target Resolver::exprType(int start, int end, int depth) const {
	Target none;
	auto &c = doc.code;
	if (start < 0 || start >= (int)c.size() || depth > 8) return none;
	if (end < 0) end = exprEnd(start);
	int i = start;
	while (i <= end && (c[i].is("@") || c[i].is("$") || c[i].is("-") || c[i].is("+") || c[i].is("const"))) i++;
	if (i > end) return none;
	Target cur;
	auto &t = c[i];
	if (t.kind == Tok::Number) {
		cur.kind = Target::PrimT;
		bool radix = t.text.size() > 1 && t.text[0] == '0' && std::string("xXbBoO").find(t.text[1]) != std::string::npos; // 0xE6 is an int
		bool fl = !radix && (t.text.find('.') != std::string::npos || t.text.find('e') != std::string::npos || t.text.find('E') != std::string::npos ||
		                     t.text.back() == 'f' || t.text.back() == 'F');
		cur.name = fl ? "float" : "int";
		{ // fixed-width suffix: 255u8, -3i16, 1.5f32, 0xFFu8
			const std::string &x = t.text;
			size_t sp = x.find_last_of("iuf");
			if (sp != std::string::npos && sp > 0 && sp + 1 < x.size() && std::all_of(x.begin() + sp + 1, x.end(), [](char ch) { return std::isdigit((unsigned char)ch); })) {
				std::string bits = x.substr(sp + 1);
				if (x[sp] == 'f' && (bits == "32" || bits == "64") && !radix) cur.name = bits == "32" ? "float32" : "float";
				else if (x[sp] != 'f' && (bits == "8" || bits == "16" || bits == "32" || bits == "64") && (radix || x.find_first_of(".eE") == std::string::npos))
					cur.name = std::string(x[sp] == 'u' ? "uint" : "int") + bits;
			}
		}
		i++;
	} else if (t.kind == Tok::String || t.kind == Tok::FString) {
		cur.kind = Target::PrimT; cur.name = (t.kind == Tok::String && t.text[0] == 'b') ? "bytes" : "str"; i++;
	} else if (t.is("true") || t.is("false")) {
		cur.kind = Target::PrimT; cur.name = "bool"; i++;
	} else if (t.is("None")) {
		cur.kind = Target::PrimT; cur.name = "None"; i++;
	} else if (t.is("not")) {
		cur.kind = Target::PrimT; cur.name = "bool"; return cur;
	} else if (t.is("[")) {
		int m = matching(i);
		if (m < 0) return none;
		Target e = m > i + 1 ? exprType(i + 1, -1, depth + 1) : Target();
		std::string en = typeName(e);
		cur.kind = Target::PrimT; cur.name = en.empty() ? "list" : "list[" + en + "]";
		i = m + 1;
	} else if (t.is("{")) { // {} and {k: v} are dicts, {a, b} a set
		int m = matching(i);
		if (m < 0) return none;
		int colon = -1;
		for (int k = i + 1, d = 0; k < m; k++) {
			if (c[k].is("(") || c[k].is("[") || c[k].is("{")) d++;
			else if (c[k].is(")") || c[k].is("]") || c[k].is("}")) d--;
			else if (d == 0 && c[k].is(":") && !(k + 1 < m && c[k + 1].is("=") && c[k + 1].offset == c[k].end)) { colon = k; break; }
			else if (d == 0 && c[k].is(",")) break;
		}
		cur.kind = Target::PrimT;
		if (m == i + 1) cur.name = "dict";
		else if (colon > 0) {
			std::string kn = typeName(exprType(i + 1, colon - 1, depth + 1)), vn = typeName(exprType(colon + 1, -1, depth + 1));
			cur.name = kn.empty() || vn.empty() ? "dict" : "dict[" + kn + ", " + vn + "]";
		} else {
			std::string en = typeName(exprType(i + 1, -1, depth + 1));
			cur.name = en.empty() ? "set" : "set[" + en + "]";
		}
		i = m + 1;
	} else if (t.is("define") || t.is("lambda") || t.is("cached")) { // define lambda function(x): {...}
		int f = i;
		while (f <= end + 8 && f < (int)c.size() && !c[f].is("function")) f++;
		if (f >= (int)c.size() || f + 1 >= (int)c.size() || !c[f + 1].is("(")) return none;
		int pc = matching(f + 1);
		if (pc < 0) return none;
		Callable cl;
		std::vector<int> starts{f + 2};
		for (int k = f + 2, d = 0; k < pc; k++) {
			if (c[k].is("(") || c[k].is("[") || c[k].is("{")) d++;
			else if (c[k].is(")") || c[k].is("]") || c[k].is("}")) d--;
			else if (d == 0 && c[k].is(",")) starts.push_back(k + 1);
		}
		Sym tmp;
		for (size_t p = 0; p < starts.size() && pc > f + 2; p++) {
			int a = starts[p], b = p + 1 < starts.size() ? starts[p + 1] - 1 : pc;
			tmp.paramText.push_back(doc.text.substr(c[a].offset, c[b - 1].end - c[a].offset));
		}
		cl = symCallable(tmp);
		std::string ret;
		int k = pc + 1;
		if (k < (int)c.size() && c[k].is("->")) {
			for (k++; k < (int)c.size() && (c[k].kind == Tok::Ident || c[k].is(".")); k++) ret += c[k].text;
		}
		int ob = k;
		while (ob < (int)c.size() && !c[ob].is("{") && ob < k + 3) ob++;
		int cb = ob < (int)c.size() && c[ob].is("{") ? matching(ob) : -1;
		if (ret.empty() && cb > 0) ret = bodyReturnType(ob, cb);
		cur.kind = Target::PrimT;
		cur.name = functionTypeName(cl, ret);
		return cur; // nothing follows a lambda literal in a declaration
	} else if (t.is("<")) { // <x, y>: a vector
		int m = vectorClose(c, i);
		if (m < 0) return none;
		cur.kind = Target::PrimT; cur.name = "vector";
		i = m + 1;
	} else if (t.is("(")) { // (a) or a tuple (a, b)
		int m = matching(i);
		if (m < 0) return none;
		std::vector<int> parts{i + 1};
		for (int k = i + 1, d = 0; k < m; k++) {
			if (c[k].is("(") || c[k].is("[") || c[k].is("{")) d++;
			else if (c[k].is(")") || c[k].is("]") || c[k].is("}")) d--;
			else if (d == 0 && c[k].is("<")) { int v = vectorClose(c, k); if (v > 0 && v < m) k = v; }
			else if (d == 0 && c[k].is(",")) parts.push_back(k + 1);
		}
		if (parts.size() > 1) {
			std::string n = "tuple[";
			for (size_t p = 0; p < parts.size(); p++) {
				int pe = p + 1 < parts.size() ? parts[p + 1] - 2 : m - 1;
				if (parts[p] > pe) continue; // (a,) trailing comma
				std::string tn = typeName(exprType(parts[p], pe, depth + 1));
				n += (p ? ", " : "") + (tn.empty() ? std::string("any") : tn);
			}
			cur.kind = Target::PrimT; cur.name = n + "]";
		} else
			cur = exprType(i + 1, m - 1, depth + 1);
		i = m + 1;
	} else if (t.kind == Tok::Ident) {
		bool variable = false;
		if (exact_) {
			int fnUse = doc.enclosingFunction(t.offset);
			for (auto &sy : doc.syms)
				if ((sy.kind == SymKind::Variable || sy.kind == SymKind::Param) && sy.name == t.text && (sy.owner == fnUse || sy.owner < 0)) variable = true;
		}
		if (variable) {
			cur = certainVarType(t.text, i, depth + 1);
			if (cur.kind == Target::None) return none;
			i++;
			goto postfix;
		}
		cur = resolve({t.text}, i, depth + 1);
		if (cur.kind == Target::LocalSymT) { // a variable whose type is not known
			auto &s = doc.syms[cur.localSym];
			if (s.kind == SymKind::Variable || s.kind == SymKind::Param) {
				Target ty = typeOfVariable(t.text, i - 1, depth + 1);
				if (ty.kind != Target::None) cur = ty;
			}
		}
		i++;
	} else
		return none;
	// postfix: .name  (args)  [index]
postfix:
	while (i <= end && cur.kind != Target::None) {
		if (c[i].is(".") && i + 1 <= end && c[i + 1].kind == Tok::Ident) {
			if (cur.kind == Target::FieldT || cur.kind == Target::ValueT) return none;
			Target base = cur;
			cur = member(cur, c[i + 1].text);
			if (cur.kind == Target::LocalSymT && base.kind == Target::ObjectT && base.localClass >= 0 && doc.syms[cur.localSym].kind == SymKind::Field) {
				Target ft = fieldType(base.localClass, c[i + 1].text, depth + 1);
				if (ft.kind != Target::None) cur = ft;
			}
			i += 2;
		} else if (c[i].is("(")) {
			int m = matching(i);
			if (m < 0) return none;
			cur = callOf(cur, depth + 1, (int)splitArgs(i, m).size());
			i = m + 1;
		} else if (c[i].is("[")) {
			int m = matching(i);
			if (m < 0) return none;
			bool slice = false;
			for (int k = i + 1; k < m; k++) if (c[k].is(":")) slice = true;
			if (cur.kind != Target::PrimT) return none;
			if (slice) { /* a slice keeps the type */ }
			else if (cur.name.rfind("dict[", 0) == 0) {
				auto kv = splitTypes(cur.name.substr(5, cur.name.size() - 6));
				cur = kv.size() == 2 ? typeFromText(kv[1], cur.mod) : Target();
			} else if (cur.name.rfind("tuple[", 0) == 0) {
				auto ts = splitTypes(cur.name.substr(6, cur.name.size() - 7));
				int n = m == i + 2 && c[i + 1].kind == Tok::Number ? std::atoi(c[i + 1].text.c_str()) : -1;
				if (n >= 0 && n < (int)ts.size()) cur = typeFromText(ts[n], cur.mod);
				else if (!ts.empty() && std::all_of(ts.begin(), ts.end(), [&](const std::string &x) { return x == ts[0]; })) cur = typeFromText(ts[0], cur.mod);
				else return none;
			} else if (cur.name.rfind("list[", 0) == 0 || cur.name == "str") cur = elemType(cur);
			else return none;
			if (cur.kind == Target::None) return none;
			i = m + 1;
		} else
			break;
	}
	if (cur.kind == Target::FunctionT && cur.fn) { // Raylib.get_time without a call
		Target f; f.kind = Target::PrimT; f.name = functionTypeName(*cur.fn, cur.fn->returns.empty() ? "NoType" : cur.fn->returns);
		cur = f;
	} else if (cur.kind == Target::BuiltinFnT && cur.builtin) {
		Callable cl = builtinCallable(*cur.builtin);
		Target f; f.kind = Target::PrimT; f.name = functionTypeName(cl, "NoType");
		cur = f;
	} else if (cur.kind == Target::LocalSymT && cur.localSym >= 0 &&
	           (doc.syms[cur.localSym].kind == SymKind::Function || doc.syms[cur.localSym].kind == SymKind::Method)) {
		auto &sy = doc.syms[cur.localSym];
		std::string ret;
		for (int k = sy.bodyOpen - 1; k > 0 && k > sy.bodyOpen - 8; k--) // a declared "-> Type"
			if (c[k].is("->")) { for (int q = k + 1; q < sy.bodyOpen && (c[q].kind == Tok::Ident || c[q].is(".")); q++) ret += c[q].text; break; }
		if (ret.empty()) ret = returnType(cur.localSym);
		Target f; f.kind = Target::PrimT; f.name = functionTypeName(symCallable(sy), ret);
		cur = f;
	}
	if (cur.kind == Target::FieldT || cur.kind == Target::FunctionT) return none;
	// arithmetic, left to right: the result type of a + b * c is the promotion of all three
	while (i <= end && cur.kind != Target::None && isArithmetic(c[i])) {
		std::string op = c[i].text;
		int oe = operandEnd(i + 1, end);
		if (oe < 0) { if (exact_) return none; break; }
		Target rhs = exprType(i + 1, oe, depth + 1);
		Target r = binaryType(cur, op, rhs);
		if (r.kind == Target::None) {
			if (exact_) return none;
			break; // keep the left operand's type as a guess
		}
		cur = r;
		i = oe + 1;
	}
	// a comparison or logic operator makes a bool
	if (i <= end && (c[i].is("==") || c[i].is("===") || c[i].is("!=") || c[i].is("!==") || c[i].is("<") || c[i].is(">") || c[i].is("<=") ||
	                 c[i].is(">=") || c[i].is("and") || c[i].is("or") || c[i].is("is") || c[i].is("in"))) {
		Target b; b.kind = Target::PrimT; b.name = "bool";
		return b;
	}
	if (exact_ && i <= end) return none; // something else follows (x if c else y, ...): not certain
	return cur;
}

bool Resolver::isArithmetic(const Token &t) {
	for (const char *op : {"+", "-", "*", "/", "//", "%", "**", "<<", ">>", "&&", "||", "^^", "..", "..."})
		if (t.is(op)) return true;
	return false;
}

int Resolver::operandEnd(int start, int end) const {
	auto &c = doc.code;
	int k = start;
	while (k <= end && (c[k].is("-") || c[k].is("+") || c[k].is("!!") || c[k].is("@") || c[k].is("$"))) k++;
	if (k > end) return -1;
	if (c[k].is("(") || c[k].is("[") || c[k].is("{")) { int m = matching(k); if (m < 0 || m > end) return -1; k = m + 1; }
	else if (c[k].is("<")) { int m = vectorClose(c, k); if (m < 0 || m > end) return -1; k = m + 1; }
	else if (c[k].kind == Tok::Ident || c[k].kind == Tok::Number || c[k].kind == Tok::String || c[k].kind == Tok::FString) k++;
	else return -1;
	while (k <= end) {
		if (c[k].is(".") && k + 1 <= end && c[k + 1].kind == Tok::Ident) k += 2;
		else if (c[k].is("(") || c[k].is("[")) { int m = matching(k); if (m < 0 || m > end) return -1; k = m + 1; }
		else break;
	}
	return k - 1;
}

Target Resolver::binaryType(const Target &a, const std::string &op, const Target &b) const {
	Target none, r;
	r.kind = Target::PrimT;
	if (op == ".." || op == "...") { r.name = "range"; return r; }
	if (a.kind != Target::PrimT || b.kind != Target::PrimT) return none;
	auto base = [](const std::string &n) { return n.substr(0, n.find('[')); };
	std::string x = base(a.name), y = base(b.name);
	auto num = [](const std::string &n) { return n == "int" || n == "bool" || n == "float"; };
	if (num(x) && num(y)) {
		if (op == "<<" || op == ">>" || op == "&&" || op == "||" || op == "^^") { if (x == "float" || y == "float") return none; r.name = "int"; return r; }
		r.name = (op == "/" || x == "float" || y == "float") ? "float" : "int";
		return r;
	}
	bool arith = op == "+" || op == "-" || op == "*" || op == "/" || op == "//" || op == "%";
	if (arith && ((x == "vector" && (num(y) || y == "vector")) || (num(x) && y == "vector"))) { r.name = "vector"; return r; }
	if (x == "str" && ((op == "+" && y == "str") || (op == "*" && (y == "int" || y == "bool")) || op == "%")) { r.name = "str"; return r; }
	if (y == "str" && op == "*" && x == "int") { r.name = "str"; return r; }
	if (x == "list" && ((op == "+" && y == "list") || (op == "*" && y == "int"))) { r.name = (op == "+" && a.name != b.name) ? "list" : a.name; return r; }
	if (y == "list" && op == "*" && x == "int") { r.name = b.name; return r; }
	return none;
}

// "<" that opens a vector literal (an operand is expected there), not a comparison
static bool opensVector(const std::vector<Token> &c, int k) {
	if (!c[k].is("<")) return false;
	if (k == 0) return true;
	auto &p = c[k - 1];
	if (p.kind == Tok::Punct) return !(p.is(")") || p.is("]") || p.is("}"));
	return p.is("return") || p.is("in") || p.is("and") || p.is("or") || p.is("not") || p.is("is") || p.is("then") || p.is("do") || p.is("else");
}

std::vector<std::pair<int, int>> Resolver::splitArgs(int open, int close) const {
	auto &c = doc.code;
	std::vector<std::pair<int, int>> out;
	int s0 = open + 1;
	for (int k = open + 1; k <= close; k++) {
		if (k < close && (c[k].is("(") || c[k].is("[") || c[k].is("{"))) { int m = matching(k); if (m > 0 && m < close) k = m; continue; }
		if (k < close && opensVector(c, k)) { int m = vectorClose(c, k); if (m > 0 && m < close) k = m; continue; }
		if (k == close || c[k].is(",")) {
			if (k - 1 >= s0) out.push_back({s0, k - 1});
			s0 = k + 1;
		}
	}
	return out;
}

Target Resolver::certainVarType(const std::string &name, int useIdx, int depth) const {
	Target none;
	if (depth > 8) return none;
	auto &c = doc.code;
	int fn = doc.enclosingFunction(c[useIdx].offset);
	// a parameter: its declared type (the language checks it at the call)
	if (fn >= 0) {
		Callable cl = symCallable(doc.syms[fn]);
		for (auto &p : cl.params)
			if (p.name == name) return p.type.empty() ? none : typeFromText(p.type, nullptr);
	}
	for (int scope : {fn, -1}) {
		if (scope == -1 && fn == -1 && scope != fn) break;
		int a = scope >= 0 ? doc.syms[scope].bodyOpen : 0, b = scope >= 0 ? doc.syms[scope].bodyClose : (int)c.size() - 1;
		if (a < 0 || b < 0) continue;
		bool declared = false;
		Target agreed;
		for (int k = a; k <= b && k + 1 < (int)c.size(); k++) {
			if (c[k].kind != Tok::Ident || c[k].text != name || (k > 0 && c[k - 1].is("."))) continue;
			if (doc.enclosingFunction(c[k].offset) != scope) continue;
			int p = k - 1;
			while (p >= 0 && (c[p].is("const") || c[p].is("private") || c[p].is("public") || c[p].is("protected") || c[p].is("cached"))) p--;
			bool isLet = p >= 0 && c[p].is("let");
			if (isLet && c[k + 1].is(":")) { // let x: Type: the language keeps it
				int q = k + 2;
				std::string ty = typeTextAt(q, q);
				return typeFromText(ty, nullptr);
			}
			if (p >= 0 && c[p].is("for") && c[k + 1].is("in")) { declared = true; agreed = elemType(exprType(k + 2, -1, depth + 1)); if (agreed.kind == Target::None) return none; continue; }
			if (!(c[k + 1].is("=") || c[k + 1].is(":=") || c[k + 1].is("+=") || c[k + 1].is("-=") || c[k + 1].is("*=") || c[k + 1].is("/=") || c[k + 1].is("//=") || c[k + 1].is("%=") || c[k + 1].is("**="))) {
				if (isLet) { declared = true; return none; } // let x without a value
				continue;
			}
			if (!c[k + 1].is("=") && !c[k + 1].is(":=")) return none; // x += ...: leave it to the language
			if (isLet) declared = true;
			Target r = exprType(k + 2, -1, depth + 1);
			if (r.kind == Target::None) return none;
			if (agreed.kind != Target::None && typeName(agreed) != typeName(r)) return none;
			agreed = r;
		}
		if (declared) return agreed;
	}
	return none;
}

std::string Resolver::typeUnion(int nameIdx) const {
	auto &c = doc.code;
	if (nameIdx < 0 || nameIdx >= (int)c.size()) return "NoType";
	const std::string &name = c[nameIdx].text;
	std::vector<std::string> types;
	auto add = [&](const Target &t) {
		std::string n = typeName(t);
		if (!n.empty() && std::find(types.begin(), types.end(), n) == types.end()) types.push_back(n);
	};
	add(typeOfVariable(name, nameIdx, 0));
	int fn = doc.enclosingFunction(c[nameIdx].offset);
	int end = fn >= 0 && doc.syms[fn].bodyClose >= 0 ? doc.syms[fn].bodyClose : (int)c.size() - 1;
	for (int k = nameIdx + 1; k < end && k + 1 < (int)c.size(); k++) {
		if (c[k].kind != Tok::Ident || c[k].text != name || c[k - 1].is(".")) continue;
		if (c[k - 1].is("let") || c[k - 1].is("const")) break; // declared again
		if (doc.enclosingFunction(c[k].offset) != fn) continue; // a nested function's own variable
		int e = k + 1, rhs = -1;
		if (c[e].is("=") || c[e].is(":=")) rhs = e + 1;
		if (rhs > 0 && rhs < (int)c.size()) add(exprType(rhs, -1, 1));
	}
	if (types.empty()) return "NoType";
	std::string out;
	for (auto &t : types) out += (out.empty() ? "" : " | ") + t;
	return out;
}

std::string Resolver::returnType(int sym) const {
	if (sym < 0) return "";
	auto &s = doc.syms[sym];
	if (s.name == "__construct__") return "self";
	if (s.bodyOpen < 0 || s.bodyClose < 0) return "";
	return bodyReturnType(s.bodyOpen, s.bodyClose);
}

std::string Resolver::bodyReturnType(int open, int close) const {
	// a function whose result depends on a call of itself (a recursive lambda) would never finish: the depth restarts at every
	// `return`, so count the nesting here
	static thread_local int nesting = 0;
	struct Guard { Guard() { nesting++; } ~Guard() { nesting--; } } guard;
	if (nesting > 3) return "NoType";
	auto &c = doc.code;
	std::vector<std::string> types;
	bool value = false;
	for (int k = open + 1; k < close; k++) {
		if (c[k].is("function")) { // a nested function or lambda returns for itself: skip its body
			int b = k + 1;
			while (b < close && !c[b].is("{")) b++;
			int m = matching(b);
			if (m > 0) k = m;
			continue;
		}
		if (!c[k].is("return")) continue;
		if (k + 1 >= close || c[k + 1].line != c[k].line || c[k + 1].is("}")) continue; // a bare return
		value = true;
		std::string n = typeName(exprType(k + 1, -1, 1));
		if (n.empty()) n = "NoType";
		if (std::find(types.begin(), types.end(), n) == types.end()) types.push_back(n);
	}
	if (!value) return "None";
	std::string out;
	for (auto &t : types) out += (out.empty() ? "" : " | ") + t;
	return out;
}

std::string Resolver::functionTypeName(const Callable &c, const std::string &ret) const {
	std::string s = "function(";
	for (size_t i = 0; i < c.params.size(); i++) {
		auto &p = c.params[i];
		s += (i ? ", " : "") + p.mods + (p.variadic ? "*" : "") + p.name + (p.optional && !p.variadic ? "?" : "");
		if (!p.type.empty()) s += ": " + p.type;
	}
	return s + ") -> " + (ret.empty() ? "NoType" : ret);
}

Target Resolver::elemType(const Target &t) const {
	Target none;
	if (t.kind != Target::PrimT) return none;
	auto inner = [&](size_t prefix) { return t.name.substr(prefix, t.name.size() - prefix - 1); };
	if (t.name.rfind("list[", 0) == 0) return typeFromText(inner(5), t.mod);
	if (t.name.rfind("set[", 0) == 0) return typeFromText(inner(4), t.mod);
	if (t.name.rfind("dict[", 0) == 0) { auto kv = splitTypes(inner(5)); return kv.size() == 2 ? typeFromText(kv[0], t.mod) : none; }
	if (t.name.rfind("tuple[", 0) == 0) {
		auto ts = splitTypes(inner(6));
		if (!ts.empty() && std::all_of(ts.begin(), ts.end(), [&](const std::string &x) { return x == ts[0]; })) return typeFromText(ts[0], t.mod);
		return none;
	}
	if (t.name == "str") return t;
	if (t.name == "range") { Target b; b.kind = Target::PrimT; b.name = "int"; return b; }
	return none;
}

Target Resolver::fieldType(int cls, const std::string &name, int depth) const {
	Target none;
	if (cls < 0 || depth > 6) return none;
	auto &s = doc.syms[cls];
	auto &c = doc.code;
	int a = s.bodyOpen < 0 ? 0 : s.bodyOpen, b = s.bodyClose < 0 ? (int)c.size() - 1 : s.bodyClose;
	Target fallback;
	for (int k = a; k + 2 <= b; k++) {
		if (!c[k].is("self") || !c[k + 1].is(".") || c[k + 2].text != name) continue;
		int n = k + 2, e = n + 1;
		if (e >= (int)c.size()) continue;
		int p = k - 1;
		while (p >= 0 && (c[p].is("const") || c[p].is("private") || c[p].is("public") || c[p].is("protected") || c[p].is("cached"))) p--;
		bool isLet = p >= 0 && c[p].is("let");
		bool walrus = c[e].is(":=");
		if (c[e].is(":") && !walrus) { // let self.x: Type = ...
			int q = e + 1;
			std::string ty = typeTextAt(q, q);
			q++;
			Target r = typeFromText(ty, nullptr);
			if (r.kind != Target::None) return r;
			if (q < (int)c.size() && c[q].is("=")) { e = q; }
			else continue;
		}
		int rhs = (walrus || c[e].is("=")) ? e + 1 : -1;
		if (rhs < 0) continue;
		Target r = exprType(rhs, -1, depth + 1);
		if (exact_) { // every assignment must agree
			if (r.kind == Target::None) return none;
			if (fallback.kind != Target::None && typeName(fallback) != typeName(r)) return none;
			fallback = r;
			continue;
		}
		if (r.kind == Target::ObjectT || r.kind == Target::PrimT) {
			if (isLet) return r;
			if (fallback.kind == Target::None) fallback = r;
		}
	}
	return fallback;
}

Target Resolver::typeOfVariable(const std::string &name, int tokIdx, int depth) const {
	Target none;
	if (depth > 6) return none;
	auto &c = doc.code;
	if (Target nt = narrowedAt(name, tokIdx); nt.kind != Target::None) return nt;
	// walk back to the closest declaration or assignment of name
	for (int i = std::min(tokIdx, (int)c.size() - 1); i >= 0; i--) {
		auto &tk = c[i];
		if (tk.kind != Tok::Ident || tk.text != name) continue;
		if (i > 0 && c[i - 1].is(".")) continue;
		int e = i + 1;
		if (e >= (int)c.size()) continue;
		{ // `x is T as name`: the binding has the tested type
			int ab = i - 1;
			while (ab >= 0 && (c[ab].is("@") || c[ab].is("$") || c[ab].is("const"))) ab--;
			if (ab >= 0 && c[ab].is("as") && !c[ab].is("catch"))
				if (Target nt = narrowedAt(name, i); nt.kind != Target::None) return nt;
		}
		// modifiers before the name: let const x, let private const x, (@x: T, @const y: T, $z)
		int b = i - 1;
		while (b >= 0 && (c[b].is("@") || c[b].is("$") || c[b].is("const") || c[b].is("private") || c[b].is("public") ||
		                  c[b].is("protected") || c[b].is("cached")))
			b--;
		bool isLet = b >= 0 && c[b].is("let");
		// let name: Type = ...   (and parameters `name: Type`, `name: Type(default)`)
		if (c[e].is(":") && (isLet || (b >= 0 && (c[b].is("(") || c[b].is(","))))) {
			int k = e + 1;
			std::string ty = typeTextAt(k, k);
			k++;
			while (k < (int)c.size() && c[k].is("?")) k++;
			Target r = typeFromText(ty, nullptr);
			if (r.kind != Target::None) return r;
			if (k < (int)c.size() && c[k].is("=")) return exprType(k + 1, -1, depth + 1);
			return none;
		}
		// for name in expr
		if (i > 0 && c[i - 1].is("for") && c[e].is("in")) {
			Target b; b.kind = Target::PrimT; b.name = "int";
			if (e + 1 < (int)c.size() && c[e + 1].is("range")) return b;
			return elemType(exprType(e + 1, -1, depth + 1));
		}
		if (!c[e].is("=") && !c[e].is(":=")) continue;
		Target r = exprType(e + 1, -1, depth + 1);
		if (r.kind == Target::ObjectT || r.kind == Target::PrimT) return r;
		if (isLet) return none;
	}
	return none;
}

Target Resolver::callResult(const std::vector<std::string> &chain, int tokIdx, int depth) const {
	Target none;
	if (chain.empty() || depth > 4) return none;
	Target callee = resolve(chain, tokIdx, depth);
	Target obj;
	obj.kind = Target::ObjectT;
	if (callee.kind == Target::ClassRef) { // constructor call
		obj.mod = callee.mod; obj.cls = callee.cls; obj.localClass = callee.localClass;
		obj.name = callee.name;
		return obj;
	}
	if (callee.kind == Target::FunctionT && callee.fn && callee.mod) {
		std::string r = stripType(callee.fn->returns);
		if (auto *c = callee.mod->cls(r)) { obj.mod = callee.mod; obj.cls = c; obj.name = c->name; return obj; }
	}
	return none;
}

Target Resolver::resolve(const std::vector<std::string> &chain, int tokIdx, int depth) const {
	Target cur;
	if (chain.empty() || depth > 5) return cur;
	const std::string &a = chain[0];
	size_t next = 1;
	int offset = tokIdx >= 0 && tokIdx < (int)doc.code.size() ? doc.code[tokIdx].offset : 0;
	int fn = doc.enclosingFunction(offset);
	auto local = [&]() -> int { // visible local variable / parameter named a
		int best = -1;
		for (size_t i = 0; i < doc.syms.size(); i++) {
			auto &s = doc.syms[i];
			if ((s.kind == SymKind::Variable || s.kind == SymKind::Param) && s.name == a && s.owner >= 0 && s.owner == fn) best = (int)i;
		}
		return best;
	};
	auto asLocal = [&](int si) {
		cur.kind = Target::LocalSymT; cur.localSym = si; cur.text = doc.syms[si].detail; cur.name = a;
	};

	if (a == "self") {
		int cls = -1;
		if (fn >= 0 && doc.syms[fn].kind == SymKind::Method) cls = doc.syms[fn].owner;
		if (cls < 0) return cur;
		cur.kind = Target::ObjectT; cur.localClass = cls; cur.name = doc.syms[cls].name;
	} else if (a == "obj" || a == "super") { // obj: the class (its class fields); super: the parent class
		int cls = -1;
		if (fn >= 0 && doc.syms[fn].kind == SymKind::Method) cls = doc.syms[fn].owner;
		if (cls < 0) return cur;
		if (a == "super") {
			const std::string &parent = doc.syms[cls].parent;
			int pc = doc.findClass(parent);
			if (pc >= 0) { cur.kind = Target::ClassRef; cur.localClass = pc; cur.name = parent; }
			else {
				for (auto *m : lib.modules())
					if (auto *lc = m->cls(parent)) { cur.kind = Target::ClassRef; cur.mod = m; cur.cls = lc; cur.name = parent; break; }
			}
			return cur;
		}
		cur.kind = Target::ClassRef; cur.localClass = cls; cur.name = doc.syms[cls].name;
	} else if (int l = local(); l >= 0) {
		// a variable: its class may be known from its initializer
		Target ty = typeOfVariable(a, tokIdx, depth);
		if (ty.kind == Target::ObjectT) cur = ty;
		else { asLocal(l); }
	} else if (const Sym *g = doc.findTop(SymKind::Class, a)) {
		cur.kind = Target::ClassRef; cur.localClass = doc.findClass(a); cur.name = a; cur.text = g->detail;
	} else if (const Sym *g = doc.findTop(SymKind::TypeName, a)) { // a `define type` name: hover and definition
		cur.kind = Target::LocalSymT; cur.localSym = (int)(g - &doc.syms[0]); cur.text = g->detail; cur.name = a;
	} else if (const Sym *f = doc.findTop(SymKind::Function, a)) {
		cur.kind = Target::LocalSymT; cur.localSym = (int)(f - &doc.syms[0]); cur.text = f->detail; cur.name = a;
	} else if (const Sym *v = doc.findTop(SymKind::Variable, a)) {
		Target ty = typeOfVariable(a, tokIdx, depth);
		if (ty.kind == Target::ObjectT) cur = ty;
		else { cur.kind = Target::LocalSymT; cur.localSym = (int)(v - &doc.syms[0]); cur.text = v->detail; cur.name = a; }
	} else {
		bool found = false;
		// a module imported as a whole or by name
		for (auto &im : doc.imports) {
			if (im.isFile || (im.owner >= 0 && im.owner != fn)) continue;
			const Module *m = lib.find(im.module);
			if (!m) continue;
			bool visible = im.star || std::find(im.names.begin(), im.names.end(), a) != im.names.end();
			if (!visible) continue;
			Target mt;
			mt.kind = Target::ModuleT; mt.mod = m; mt.name = m->name;
			Target mem = member(mt, a);
			if (mem.kind != Target::None) { cur = mem; found = true; break; }
		}
		if (!found) {
			if (const Module *m = moduleFor(a)) {
				cur.kind = Target::ModuleT; cur.mod = m; cur.name = m->name; cur.text = "module " + m->name; cur.doc = m->doc;
			} else if (const BuiltinFn *b = lib.builtinFn(a)) {
				cur.kind = Target::BuiltinFnT; cur.builtin = b; cur.name = a; cur.text = b->sig; cur.doc = b->doc;
			} else if (std::find(lib.keywords().begin(), lib.keywords().end(), a) != lib.keywords().end()) {
				cur.kind = Target::KeywordT; cur.name = a; cur.text = a; cur.doc = lib.keywordDoc(a);
			} else if (const TypeInfo *ti = lib.typeInfo(a)) {
				cur.kind = Target::KeywordT; cur.name = a; cur.text = "type " + a; cur.doc = ti->doc;
			}
		}
	}
	for (; next < chain.size() && cur.kind != Target::None; next++) {
		if (cur.kind == Target::FunctionT || cur.kind == Target::LocalSymT || cur.kind == Target::PrimT) return Target(); // calls go through exprType
		cur = member(cur, chain[next]);
	}
	return cur;
}

static std::string trimP(std::string x) {
	size_t a = x.find_first_not_of(" \t\n*"), b = x.find_last_not_of(" \t\n");
	return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
}

Callable symCallable(const Sym &s) {
	Callable c;
	c.name = s.name;
	for (auto &p : s.paramText) {
		Param q;
		std::string txt = p;
		q.variadic = !txt.empty() && txt[0] == '*';
		size_t eq = txt.find('=');
		q.optional = eq != std::string::npos;
		if (eq != std::string::npos) { q.defaultText = trimP(txt.substr(eq + 1)); txt = txt.substr(0, eq); }
		size_t colon = txt.find(':');
		if (colon != std::string::npos) {
			// Type(default) makes the parameter optional; Type() and A() | B() only name types
			std::string raw = trimP(txt.substr(colon + 1)), ty;
			int depth = 0;
			std::string inside;
			for (char ch : raw) {
				if (ch == '(') { if (depth++ == 0) { inside.clear(); continue; } }
				else if (ch == ')') { if (--depth == 0) { if (!trimP(inside).empty()) { q.optional = true; q.defaultText = trimP(inside); } continue; } }
				if (depth > 0) inside += ch;
				else ty += ch;
			}
			q.type = trimP(ty);
		}
		// the name without @ / $ / const in front; those are kept in mods ("@const ")
		std::string nm = trimP(txt.substr(0, colon));
		for (bool again = true; again;) {
			again = false;
			while (!nm.empty() && (nm[0] == '@' || nm[0] == '$')) { q.mods += nm[0]; nm.erase(0, 1); again = true; }
			while (!nm.empty() && nm[0] == ' ') { nm.erase(0, 1); again = true; }
			if (nm.rfind("const ", 0) == 0) { q.mods += "const "; nm.erase(0, 6); again = true; }
		}
		q.name = nm;
		c.params.push_back(q);
	}
	return c;
}

static Callable sigCallable(const std::string &name, const std::string &doc, const std::string &sig);

std::vector<Callable> builtinOverloads(const BuiltinFn &b) {
	std::vector<Callable> v;
	for (auto &sg : b.sigs) v.push_back(sigCallable(b.name, b.doc, sg));
	if (v.empty()) v.push_back(sigCallable(b.name, b.doc, b.sig));
	return v;
}

Callable builtinCallable(const BuiltinFn &b, int argc) {
	// the overload taking argc arguments (range(end) / range(start, end) / ...), else the first
	if (argc >= 0)
		for (auto &sg : b.sigs) {
			Callable c = sigCallable(b.name, b.doc, sg);
			int req = 0, max = 0;
			bool var = false;
			for (auto &p : c.params) { if (p.variadic) var = true; else { max++; if (!p.optional) req++; } }
			if (argc >= req && (var || argc <= max)) return c;
		}
	return sigCallable(b.name, b.doc, b.sigs.empty() ? b.sig : b.sigs[0]);
}

static Callable sigCallable(const std::string &name, const std::string &doc, const std::string &sig) {
	Callable c;
	c.name = name;
	c.doc = doc;
	c.sig = sig;
	size_t o = sig.find('('), e = sig.rfind(')');
	if (o == std::string::npos || e == std::string::npos || e <= o + 1) return c;
	int depth = 0; // the ")" that closes the list: a "->" result may hold parentheses of its own
	char q = 0;
	for (size_t k = o; k < sig.size(); k++) {
		char ch = sig[k];
		if (q) { if (ch == '\\') k++; else if (ch == q) q = 0; continue; }
		if (ch == '"' || ch == '\'') q = ch;
		else if (ch == '(' || ch == '[') depth++;
		else if (ch == ')' || ch == ']') { if (--depth == 0) { e = k; break; } }
	}
	for (auto &t : splitParamList(sig.substr(o + 1, e - o - 1))) {
		Param pr = parseParamText(t);
		if (pr.name.empty()) { // an old hand-written signature: `name?`, `*values`
			std::string x = trimP(t);
			if (!x.empty() && x.back() == '?') { pr.optional = true; x.pop_back(); }
			pr.name = x;
			pr.type.clear();
			while (!pr.name.empty() && (pr.name[0] == '@' || pr.name[0] == '$')) { pr.mods += pr.name[0]; pr.name.erase(0, 1); }
		}
		if (!pr.name.empty() && pr.name != "...") c.params.push_back(pr);
	}
	size_t arrow = sig.find("->", e);
	if (arrow != std::string::npos) c.returns = trimP(sig.substr(arrow + 2));
	return c;
}

std::string Resolver::valueKind(const std::string &type) {
	std::string b = type.substr(0, type.find('['));
	if (b == "string") b = "str";
	if (b == "bool") b = "int";
	static const std::set<std::string> fixed = {"int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "byte", "float32", "float64"};
	if (fixed.count(b)) b = "fixed"; // wrapping_add, checked_add, ...: one table for every fixed-width type
	return b;
}

std::vector<const BuiltinMethod *> Resolver::methodOverloads(const std::string &recvType, const std::string &name) const {
	std::vector<const BuiltinMethod *> out;
	auto *ms = lib.builtinMethods(valueKind(recvType));
	if (!ms) return out;
	for (auto &m : *ms)
		if (m.name == name) out.push_back(&m);
	return out;
}

// binds the variables of a receiver pattern ("dict[K, V]", "seq[list[U]]") against an actual type ("dict[str, int]")
static void bindVars(const std::string &pat, const std::string &act, std::map<std::string, std::string> &b) {
	auto trim = [](std::string x) {
		size_t a = x.find_first_not_of(' '), e = x.find_last_not_of(' ');
		return a == std::string::npos ? std::string() : x.substr(a, e - a + 1);
	};
	std::string p = trim(pat), a = trim(act);
	if (p.size() == 1 && std::isupper((unsigned char)p[0])) { if (!a.empty() && !b.count(p)) b[p] = a; return; }
	size_t pb = p.find('['), ab = a.find('[');
	if (pb == std::string::npos || ab == std::string::npos) return;
	std::string pbase = p.substr(0, pb), abase = a.substr(0, ab);
	auto pargs = splitTypes(p.substr(pb + 1, p.size() - pb - 2)), aargs = splitTypes(a.substr(ab + 1, a.size() - ab - 2));
	if (pbase == "seq" && abase == "tuple") { // a tuple's elements must agree to bind T
		for (auto &x : aargs) if (x != aargs[0]) return;
		aargs.resize(1);
	} else if (pbase != abase && !(pbase == "seq" && abase == "list") && !(pbase == "iter")) return;
	for (size_t k = 0; k < pargs.size() && k < aargs.size(); k++) bindVars(pargs[k], aargs[k], b);
}

static std::string substVars(const std::string &t, const std::map<std::string, std::string> &b, const std::string &self) {
	std::string out;
	for (size_t k = 0; k < t.size(); k++) {
		bool word = std::isupper((unsigned char)t[k]) && (k == 0 || !std::isalnum((unsigned char)t[k - 1])) &&
		            (k + 1 >= t.size() || !std::isalnum((unsigned char)t[k + 1]));
		if (word && b.count(std::string(1, t[k]))) out += b.at(std::string(1, t[k]));
		else out += t[k];
	}
	if (out == "self") return self;
	return out;
}

Callable Resolver::methodCallable(const BuiltinMethod &m, const std::string &recvType) const {
	std::map<std::string, std::string> b;
	bindVars(m.recv, recvType, b);
	Callable c;
	c.name = m.name;
	for (auto &p : m.params) {
		Param q = parseParamText(p);
		if (q.name.empty()) { // a row without names: the type stands for it
			q.name = substVars(q.type, b, recvType);
			q.type.clear();
		} else q.type = substVars(q.type, b, recvType);
		c.params.push_back(q);
	}
	c.returns = methodResult(m, recvType);
	c.doc = std::string(m.mutates ? "Changes the " + valueKind(recvType) + " in place." : "");
	return c;
}

std::string Resolver::methodResult(const BuiltinMethod &m, const std::string &recvType) const {
	if (!m.typed) return "";
	std::map<std::string, std::string> b;
	bindVars(m.recv, recvType, b);
	std::string r = substVars(m.returns, b, recvType);
	// variables left unbound: drop the element part ("list[U]" -> "list"), a bare one is unknown
	static const std::regex unbound(R"(\[[^\[\]]*\b[TKVUW]\b[^\[\]]*\])");
	for (int k = 0; k < 4; k++) r = std::regex_replace(r, unbound, "");
	if (r.size() == 1 && std::isupper((unsigned char)r[0])) return "";
	return r;
}

Target Resolver::calleeAt(int idx) const {
	auto &c = doc.code;
	Target t = resolve(chainEndingAt(idx), idx);
	if (t.kind != Target::None && !(t.kind == Target::LocalSymT && doc.syms[t.localSym].kind != SymKind::Function && doc.syms[t.localSym].kind != SymKind::Method)) return t;
	if (idx >= 2 && c[idx - 1].is(".")) {
		Target base = exprType(exprStartBefore(idx - 2), idx - 2);
		if (base.kind == Target::ObjectT || base.kind == Target::ModuleT || base.kind == Target::ClassRef || base.kind == Target::EnumT || base.kind == Target::PrimT)
			return member(base, c[idx].text);
	}
	return t;
}

const Callable *Resolver::callable(const Target &t, Callable &storage, int argc) const {
	if (t.kind == Target::FunctionT && t.fn) return t.fn;
	if (t.kind == Target::ClassRef && t.cls && t.cls->hasCtor) return &t.cls->ctor;
	if (t.kind == Target::ClassRef && t.cls) {
		storage = Callable();
		storage.name = t.cls->name;
		storage.doc = t.cls->doc;
		return &storage;
	}
	auto fromSym = [&](const Sym &s, bool) {
		storage = symCallable(s);
		return &storage;
	};
	if (t.kind == Target::BuiltinFnT && t.builtin) {
		storage = builtinCallable(*t.builtin, argc);
		return &storage;
	}
	if (t.kind == Target::BuiltinMethodT) {
		auto ovs = methodOverloads(t.recv, t.name);
		if (ovs.empty() || !ovs[0]->typed) return nullptr;
		const BuiltinMethod *pick = ovs[0];
		for (auto *m : ovs)
			if (argc >= 0 && (int)m->params.size() == argc) { pick = m; break; }
		storage = methodCallable(*pick, t.recv);
		return &storage;
	}
	if (t.kind == Target::LocalSymT && t.localSym >= 0) {
		auto &s = doc.syms[t.localSym];
		if (s.kind == SymKind::Function || s.kind == SymKind::Method) return fromSym(s, false);
	}
	if (t.kind == Target::ClassRef && t.localClass >= 0) {
		// its own constructor, else the nearest parent's
		for (int cls = t.localClass, k = 0; cls >= 0 && k < 8; cls = doc.findClass(doc.syms[cls].parent), k++)
			for (auto &s : doc.syms)
				if (s.owner == cls && s.kind == SymKind::Method && s.name == "__construct__") return fromSym(s, false);
		if (!doc.syms[t.localClass].parent.empty() && doc.findClass(doc.syms[t.localClass].parent) < 0) return nullptr; // a library parent
		storage = Callable();
		storage.name = doc.syms[t.localClass].name;
		return &storage;
	}
	return nullptr;
}

} // namespace ymm
