#include "tokenizer.hpp"
#include <cctype>

namespace ymm {

static bool identStart(unsigned char c) { return std::isalpha(c) || c == '_'; }
static bool identPart(unsigned char c) { return std::isalnum(c) || c == '_'; }

std::vector<Token> tokenize(const std::string &s) {
	std::vector<Token> out;
	size_t i = 0, n = s.size();
	int line = 0, lineStart = 0; // lineStart: offset of the current line's first byte

	auto push = [&](Tok k, size_t from, size_t to, int l0, int c0) {
		out.push_back({k, s.substr(from, to - from), l0, c0, line, (int)to - lineStart, (int)from, (int)to});
	};
	// advance i to `to`, counting newlines
	auto advanceTo = [&](size_t to) {
		for (; i < to; i++)
			if (s[i] == '\n') {
				line++;
				lineStart = (int)i + 1;
			}
	};

	while (i < n) {
		unsigned char c = s[i];
		if (c == '\n') {
			advanceTo(i + 1);
			continue;
		}
		if (std::isspace(c)) {
			i++;
			continue;
		}
		size_t from = i;
		int l0 = line, c0 = (int)i - lineStart;
		if (c == '~') { // line comment
			while (i < n && s[i] != '\n') i++;
			push(Tok::Comment, from, i, l0, c0);
		} else if (c == '`') { // block comment, no nesting
			size_t e = s.find('`', i + 1);
			advanceTo(e == std::string::npos ? n : e + 1);
			i = e == std::string::npos ? n : e + 1;
			push(Tok::Comment, from, i, l0, c0);
		} else if (c == '"' || c == '\'' || ((c == 'f' || c == 'F' || c == 'b') && i + 1 < n && (s[i + 1] == '"' || s[i + 1] == '\''))) {
			bool isF = c == 'f' || c == 'F';
			if (isF || c == 'b') i++; // b"..." is a bytes literal: a plain string token that keeps its prefix
			char q = s[i++];
			int depth = 0;
			while (i < n && !(s[i] == q && depth == 0)) {
				if (s[i] == '\\') { // an escape takes the next byte too
					i += 2;
					continue;
				}
				if (isF) {
					if (depth == 0 && (s[i] == '{' || s[i] == '}') && i + 1 < n && s[i + 1] == s[i]) { i += 2; continue; }
					if (s[i] == '{') depth++;
					else if (s[i] == '}' && depth > 0) depth--;
					else if (depth > 0 && (s[i] == '"' || s[i] == '\'')) { // string literal inside {...}
						char iq = s[i++];
						while (i < n && s[i] != iq) i += (s[i] == '\\') ? 2 : 1;
					}
				}
				i++;
			}
			if (i > n) i = n;
			if (i < n) i++; // closing quote
			// count newlines inside, then record the token
			size_t to = i;
			i = from;
			advanceTo(to);
			i = to;
			push(isF ? Tok::FString : Tok::String, from, to, l0, c0);
		} else if (std::isdigit(c)) {
			while (i < n) {
				unsigned char d = s[i];
				if (identPart(d)) {
					i++;
					if ((d == 'e' || d == 'E') && i < n && (s[i] == '+' || s[i] == '-') && i + 1 < n && std::isdigit((unsigned char)s[i + 1])) i++;
				} else if (d == '.' && i + 1 < n && std::isdigit((unsigned char)s[i + 1])) i++;
				else break;
			}
			push(Tok::Number, from, i, l0, c0);
		} else if (identStart(c)) {
			while (i < n && identPart(s[i])) i++;
			push(Tok::Ident, from, i, l0, c0);
		} else {
			// operators of several characters are one token (longest first)
			static const char *ops[] = {"===", "!==", "<<=", ">>=", "**=", "//=", "&&=", "||=", "^^=", "!!=", "...", "->", "==", "!=",
			                            "<=", ">=", "&&", "||", "^^", "!!", "<<", ">>", "**", "//", "+=", "-=", "*=", "/=", "%=", "++",
			                            "--", "..", ":="};
			size_t len = 1;
			for (const char *op : ops) {
				size_t l = std::char_traits<char>::length(op);
				if (s.compare(i, l, op) == 0) { len = l; break; }
			}
			i += len;
			push(Tok::Punct, from, i, l0, c0);
		}
	}
	return out;
}

} // namespace ymm
