// Lightweight tokenizer for .ymm: enough for completion, hover and symbols (not a parser).
#pragma once
#include <string>
#include <vector>

namespace ymm {

enum class Tok { Ident, Number, String, FString, Comment, Punct };

struct Token {
	Tok kind;
	std::string text;   // source text (for strings and comments: including quotes / markers)
	int line, col;      // start, 0-based; col counts bytes
	int endLine, endCol; // one past the last byte
	int offset, end;    // byte range in the source
	bool is(const char *s) const { return (kind == Tok::Ident || kind == Tok::Punct) && text == s; }
};

std::vector<Token> tokenize(const std::string &src);

} // namespace ymm
