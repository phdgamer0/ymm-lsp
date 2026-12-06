#include "format.hpp"
#include "tokenizer.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace ymm {

std::string loadFormatOptions(const std::string &dir, FormatOptions &o) {
	if (dir.empty()) return "";
	std::error_code ec;
	for (fs::path p = fs::absolute(dir, ec); !p.empty(); p = p.parent_path()) {
		fs::path f = p / "ymm.json";
		if (fs::is_regular_file(f, ec)) {
			try {
				std::ifstream in(f);
				json j = json::parse(in, nullptr, true, true);
				if (j.contains("format") && j["format"].is_object()) {
					auto &fm = j["format"];
					auto num = [&](const char *k, int &v) { if (fm.contains(k) && fm[k].is_number_integer()) v = std::max(0, fm[k].get<int>()); };
					auto flag = [&](const char *k, bool &v) { if (fm.contains(k) && fm[k].is_boolean()) v = fm[k].get<bool>(); };
					num("indent_size", o.indentSize);
					flag("use_tabs", o.useTabs);
					num("max_blank_lines", o.maxBlankLines);
					flag("trim_trailing_whitespace", o.trimTrailingWhitespace);
					flag("insert_final_newline", o.insertFinalNewline);
					flag("space_after_comma", o.spaceAfterComma);
					flag("indent_sections", o.indentSections);
					if (o.indentSize == 0) o.indentSize = 4;
					if (fm.contains("type_parens") && fm["type_parens"].is_string()) {
						std::string v = fm["type_parens"].get<std::string>();
						o.typeParens = v == "add" ? 1 : v == "remove" ? -1 : 0;
					}
					auto tri = [&](const char *k, int &v) { if (fm.contains(k) && fm[k].is_boolean()) v = fm[k].get<bool>() ? 1 : 0; };
					tri("space_before_colon", o.spaceBeforeColon);
					tri("space_before_brace", o.spaceBeforeBrace);
					flag("break_one_line_blocks", o.breakOneLineBlocks);
					num("max_line_length", o.maxLineLength);
				}
			} catch (...) {
			}
			return f.string(); // the nearest manifest decides, with or without a "format" object
		}
		if (p == p.parent_path()) break;
	}
	return "";
}

namespace {
struct Edit {
	int a, b;
	std::string text;
};
struct Open {
	int level;
	char ch;
	bool section = false;
};
bool isOpener(const Token &t) { return t.kind == Tok::Punct && (t.text == "{" || t.text == "(" || t.text == "["); }
bool isCloser(const Token &t) { return t.kind == Tok::Punct && (t.text == "}" || t.text == ")" || t.text == "]"); }
} // namespace

static std::string formatWhitespace(const std::string &src, const FormatOptions &o, int fromLine, int toLine) {
	auto toks = tokenize(src);
	std::vector<int> starts{0};
	for (size_t i = 0; i < src.size(); i++)
		if (src[i] == '\n') starts.push_back((int)i + 1);
	int nLines = (int)starts.size();
	auto lineEnd = [&](int l) { // offset of the '\n' (or end), before a '\r'
		int e = l + 1 < nLines ? starts[l + 1] - 1 : (int)src.size();
		if (e > starts[l] && src[e - 1] == '\r') e--;
		return e;
	};
	// lines that begin inside a string or comment spanning lines stay as they are
	std::vector<char> inside(nLines, 0);
	std::vector<std::vector<int>> onLine(nLines);
	for (int i = 0; i < (int)toks.size(); i++) {
		auto &t = toks[i];
		for (int l = t.line + 1; l <= t.endLine && l < nLines; l++) inside[l] = 1;
		if (t.line < nLines) onLine[t.line].push_back(i);
	}
	bool full = fromLine <= 0 && toLine >= nLines - 1;
	std::string unit = o.useTabs ? "\t" : std::string(o.indentSize, ' ');
	std::vector<Edit> edits;
	std::vector<Open> stack;
	for (int l = 0; l < nLines; l++) {
		auto &ts = onLine[l];
		bool edit = l >= fromLine && l <= toLine && !inside[l];
		// leading closers belong to the outer level
		size_t k = 0;
		while (k < ts.size() && isCloser(toks[ts[k]])) {
			if (!stack.empty()) stack.pop_back();
			k++;
		}
		bool label = ts.size() >= 3 && toks[ts[0]].is("#") && (toks[ts[1]].is("public") || toks[ts[1]].is("private") || toks[ts[1]].is("protected")) &&
		             toks[ts[2]].is(":");
		if (label && o.indentSections && !stack.empty() && stack.back().ch == '{') stack.back().section = true;
		int level = stack.empty() ? 0 : stack.back().level + (stack.back().section && !label ? 1 : 0);
		for (; k < ts.size(); k++) {
			auto &t = toks[ts[k]];
			if (isOpener(t)) stack.push_back({level + 1, t.text[0]});
			else if (isCloser(t) && !stack.empty()) stack.pop_back();
		}
		if (!edit) continue;
		int a = starts[l], e = lineEnd(l);
		int ws = a;
		while (ws < e && (src[ws] == ' ' || src[ws] == '\t')) ws++;
		if (ws == e) { // blank line
			if (o.trimTrailingWhitespace && e > a) edits.push_back({a, e, ""});
			continue;
		}
		std::string ind;
		for (int i = 0; i < level; i++) ind += unit;
		if (src.compare(a, ws - a, ind) != 0) edits.push_back({a, ws, ind});
		// spaces between tokens on this line: none before a comma, at least one after it
		if (o.spaceAfterComma)
			for (size_t j = 0; j < ts.size(); j++) {
				auto &t = toks[ts[j]];
				if (!t.is(",")) continue;
				if (j > 0 && toks[ts[j - 1]].endLine == l && toks[ts[j - 1]].end < t.offset && toks[ts[j - 1]].kind != Tok::Comment)
					edits.push_back({toks[ts[j - 1]].end, t.offset, ""});
				if (j + 1 < ts.size()) {
					auto &n = toks[ts[j + 1]];
					if (n.kind == Tok::Punct && (n.text == ")" || n.text == "]" || n.text == "}")) continue;
					if (n.offset == t.end) edits.push_back({t.end, n.offset, " "}); // a missing space; wider gaps may align columns
				}
			}
		// trailing whitespace, unless the line ends inside a string or comment that goes on
		if (o.trimTrailingWhitespace) {
			bool open = !ts.empty() && toks[ts.back()].endLine > l;
			int te = e;
			while (te > ws && (src[te - 1] == ' ' || src[te - 1] == '\t')) te--;
			if (!open && te < e) edits.push_back({te, e, ""});
		}
	}
	std::sort(edits.begin(), edits.end(), [](const Edit &x, const Edit &y) { return x.a > y.a; });
	std::string out = src;
	for (auto &ed : edits) out.replace(ed.a, ed.b - ed.a, ed.text);
	if (!full) return out;

	// blank-line runs and the final newline (line numbers are unchanged by the edits above)
	std::vector<std::string> lines;
	size_t p = 0;
	while (true) {
		size_t q = out.find('\n', p);
		lines.push_back(out.substr(p, q == std::string::npos ? std::string::npos : q - p));
		if (q == std::string::npos) break;
		p = q + 1;
	}
	std::string res;
	int blank = 0;
	for (size_t l = 0; l < lines.size(); l++) {
		bool last = l + 1 == lines.size();
		std::string s = lines[l];
		bool isBlank = !inside[l] && s.find_first_not_of(" \t\r") == std::string::npos;
		if (last && isBlank && s.empty()) break; // the text after the last '\n'
		if (isBlank) {
			if (++blank > o.maxBlankLines) continue;
		} else blank = 0;
		res += s;
		if (!last) res += '\n';
	}
	if (o.insertFinalNewline) {
		// no blank lines at the end of the file
		while (res.size() >= 2 && res.back() == '\n' && res[res.size() - 2] == '\n') res.pop_back();
		if (!res.empty() && res.back() != '\n') res += '\n';
	} else if (src.empty() || src.back() != '\n') {
		while (!res.empty() && res.back() == '\n') res.pop_back();
	}
	return res;
}

// ---- what each colon and brace is ------------------------------------------------------------------

namespace {
enum ColonKind { CNone, CBlock, CAnnot, COther };
struct Shape {
	std::vector<int> colon;      // per token: ColonKind for ":" tokens
	std::vector<char> blockOpen; // per token: 1 for a "{" that opens a block (after a block colon)
	std::vector<int> match;      // per bracket token: index of its partner
};

Shape shapeOf(const std::vector<Token> &t) {
	int n = (int)t.size();
	Shape s;
	s.colon.assign(n, CNone);
	s.blockOpen.assign(n, 0);
	s.match.assign(n, -1);
	struct Open { int idx; char ch; bool block; bool params; };
	std::vector<Open> st;
	int stmtStart = 0; // first token of the statement at block level
	for (int i = 0; i < n; i++) {
		auto &k = t[i];
		if (k.kind == Tok::Comment) continue;
		bool blockLevel = st.empty() || (st.back().ch == '{' && st.back().block);
		if (blockLevel && (i == 0 || t[i - 1].endLine < k.line || (i > 0 && (t[i - 1].is("{") || t[i - 1].is("}") || t[i - 1].is(";"))))) stmtStart = i;
		if (k.is("{") || k.is("(") || k.is("[")) {
			bool block = k.is("{") && i > 0 && t[i - 1].is(":") && s.colon[i - 1] == CBlock;
			s.blockOpen[i] = block;
			// define function f(...) and define lambda function(...)
			bool params = k.is("(") && i > 0 && (t[i - 1].is("function") || (i > 1 && t[i - 1].kind == Tok::Ident && t[i - 2].is("function")));
			st.push_back({i, k.text[0], block, params});
			continue;
		}
		if (k.is("}") || k.is(")") || k.is("]")) {
			if (!st.empty()) { s.match[i] = st.back().idx; s.match[st.back().idx] = i; st.pop_back(); }
			continue;
		}
		if (!k.is(":")) continue;
		bool label = i > 1 && t[i - 2].is("#");
		if (label) { s.colon[i] = COther; continue; }
		if (!st.empty() && st.back().ch == '(') { s.colon[i] = st.back().params && i > 0 && t[i - 1].kind == Tok::Ident ? CAnnot : COther; continue; }
		if (!blockLevel) { s.colon[i] = COther; continue; } // dict entry, slice
		if (i + 1 < n && (t[i + 1].is("{") || t[i + 1].is("omit"))) { s.colon[i] = CBlock; continue; }
		if (t[stmtStart].is("let") && i > 0 && t[i - 1].kind == Tok::Ident) { s.colon[i] = CAnnot; continue; }
		s.colon[i] = COther;
	}
	return s;
}

struct Ed {
	int a, b;
	std::string text;
};
std::string apply(std::string src, std::vector<Ed> eds) {
	std::sort(eds.begin(), eds.end(), [](const Ed &x, const Ed &y) { return x.a > y.a; });
	int last = INT_MAX;
	for (auto &e : eds) {
		if (e.b > last) continue; // overlapping: keep the later one
		src.replace(e.a, e.b - e.a, e.text);
		last = e.a;
	}
	return src;
}

// colons, braces and type parentheses (no line changes)
std::string inlinePass(const std::string &src, const FormatOptions &o, int from, int to) {
	auto t = tokenize(src);
	Shape sh = shapeOf(t);
	std::vector<Ed> eds;
	int n = (int)t.size();
	auto inRange = [&](int i) { return t[i].line >= from && t[i].line <= to; };
	for (int i = 0; i < n; i++) {
		if (!inRange(i)) continue;
		bool typeStart = false;
		if (t[i].is(":") && (sh.colon[i] == CBlock || sh.colon[i] == CAnnot)) {
			if (o.spaceBeforeColon >= 0 && i > 0 && t[i - 1].endLine == t[i].line && t[i - 1].kind != Tok::Comment) {
				std::string want = o.spaceBeforeColon ? " " : "";
				if (src.compare(t[i - 1].end, t[i].offset - t[i - 1].end, want) != 0) eds.push_back({t[i - 1].end, t[i].offset, want});
			}
			if (sh.colon[i] == CBlock && o.spaceBeforeBrace >= 0 && i + 1 < n && t[i + 1].is("{") && t[i + 1].line == t[i].line) {
				std::string want = o.spaceBeforeBrace ? " " : "";
				if (src.compare(t[i].end, t[i + 1].offset - t[i].end, want) != 0) eds.push_back({t[i].end, t[i + 1].offset, want});
			}
			typeStart = sh.colon[i] == CAnnot;
		}
		if (t[i].is("->")) typeStart = true;
		if (!typeStart || o.typeParens == 0) continue;
		// Type, Module.Type; each alternative of A | B
		int j = i + 1;
		while (j < n && t[j].line == t[i].line) {
			if (t[j].kind != Tok::Ident) break;
			int e = j;
			while (e + 2 < n && t[e + 1].is(".") && t[e + 2].kind == Tok::Ident) e += 2;
			int after = e + 1;
			if (after < n && t[after].is("(") && t[after].offset == t[e].end) {
				int m = sh.match[after];
				if (o.typeParens < 0 && m == after + 1) eds.push_back({t[after].offset, t[m].end, ""});
				after = m < 0 ? after + 1 : m + 1;
			} else if (o.typeParens > 0)
				eds.push_back({t[e].end, t[e].end, "()"});
			if (after < n && t[after].is("[") && sh.match[after] > 0) after = sh.match[after] + 1;
			if (after < n && t[after].is("|")) { j = after + 1; continue; }
			break;
		}
	}
	return apply(src, eds);
}

// newline before and after the content of every block written on one line
std::string breakBlocks(const std::string &src, int from, int to, int &added) {
	auto t = tokenize(src);
	Shape sh = shapeOf(t);
	std::vector<Ed> eds;
	for (int i = 0; i < (int)t.size(); i++) {
		if (!sh.blockOpen[i] || t[i].line < from || t[i].line > to) continue;
		int m = sh.match[i];
		if (m < 0 || t[m].line != t[i].line || m == i + 1) continue;
		eds.push_back({t[i].end, t[i + 1].offset, "\n"});
		eds.push_back({t[m - 1].end, t[m].offset, "\n"});
		added += 2;
	}
	return apply(src, eds);
}

// one long line: break at the commas of its outermost bracket that has some, else open its first one-line block
std::string wrapLine(const std::string &src, int line, bool &changed) {
	auto t = tokenize(src);
	Shape sh = shapeOf(t);
	std::vector<Ed> eds;
	for (int i = 0; i < (int)t.size() && eds.empty(); i++) {
		if (t[i].line != line || !(t[i].is("(") || t[i].is("[") || t[i].is("{")) || sh.blockOpen[i]) continue;
		int m = sh.match[i];
		if (m < 0 || t[m].line != line) continue;
		std::vector<int> commas;
		for (int k = i + 1; k < m; k++) {
			if ((t[k].is("(") || t[k].is("[") || t[k].is("{")) && sh.match[k] > 0) { k = sh.match[k]; continue; }
			if (t[k].is(",")) commas.push_back(k);
		}
		if (commas.empty()) continue;
		eds.push_back({t[i].end, t[i + 1].offset, "\n"});
		for (int k : commas)
			if (k + 1 < m) eds.push_back({t[k].end, t[k + 1].offset, "\n"});
		eds.push_back({t[m - 1].end, t[m].offset, "\n"});
	}
	for (int i = 0; i < (int)t.size() && eds.empty(); i++) {
		if (t[i].line != line || !sh.blockOpen[i]) continue;
		int m = sh.match[i];
		if (m < 0 || t[m].line != line || m == i + 1) continue;
		eds.push_back({t[i].end, t[i + 1].offset, "\n"});
		eds.push_back({t[m - 1].end, t[m].offset, "\n"});
	}
	changed = !eds.empty();
	return apply(src, eds);
}

int countLines(const std::string &s) { return (int)std::count(s.begin(), s.end(), '\n'); }
} // namespace

std::string formatText(const std::string &src, const FormatOptions &o, int fromLine, int toLine) {
	std::string s = src;
	int to = toLine;
	if (o.typeParens || o.spaceBeforeColon >= 0 || o.spaceBeforeBrace >= 0) s = inlinePass(s, o, fromLine, to);
	if (o.breakOneLineBlocks)
		for (int round = 0; round < 8; round++) {
			int added = 0;
			s = breakBlocks(s, fromLine, to, added);
			if (!added) break;
			if (to != INT_MAX) to += added;
		}
	s = formatWhitespace(s, o, fromLine, to);
	if (o.maxLineLength > 0) {
		for (int round = 0; round < 16; round++) {
			std::vector<int> longLines;
			int line = 0;
			size_t p = 0;
			while (p <= s.size()) {
				size_t q = s.find('\n', p);
				size_t len = (q == std::string::npos ? s.size() : q) - p;
				if (line >= fromLine && line <= to && (int)len > o.maxLineLength) longLines.push_back(line);
				if (q == std::string::npos) break;
				p = q + 1;
				line++;
			}
			bool any = false;
			int before = countLines(s);
			for (auto it = longLines.rbegin(); it != longLines.rend(); ++it) { // bottom-up: earlier line numbers stay valid
				bool changed = false;
				s = wrapLine(s, *it, changed);
				any |= changed;
			}
			if (!any) break;
			if (to != INT_MAX) to += countLines(s) - before;
			s = formatWhitespace(s, o, fromLine, to);
		}
	}
	return s;
}

} // namespace ymm
