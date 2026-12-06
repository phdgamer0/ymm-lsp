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

std::string formatText(const std::string &src, const FormatOptions &o, int fromLine, int toLine) {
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

} // namespace ymm
