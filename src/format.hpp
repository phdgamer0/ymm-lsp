// Formatter for .ymm: indentation by brackets and class sections, trailing whitespace, blank lines, comma spacing.
// Only whitespace changes; text inside strings and comments is never touched.
#pragma once
#include <climits>
#include <string>

namespace ymm {

struct FormatOptions {
	int indentSize = 4;
	bool useTabs = false;
	int maxBlankLines = 2;
	bool trimTrailingWhitespace = true;
	bool insertFinalNewline = true;
	bool spaceAfterComma = true;
	bool indentSections = true; // lines under #public: / #private: / #protected: one level deeper
	// The rest are off unless ymm.json sets them (-1 / 0: leave the code as it is)
	int typeParens = 0;         // 1: `x: int` -> `x: int()`, -1: `x: int()` -> `x: int` (empty parentheses only)
	int spaceBeforeColon = -1;  // block and type colons: 1 `if a : {` / `x : int`, 0 `if a: {` / `x: int`
	int spaceBeforeBrace = -1;  // 1 `if a: {`, 0 `if a:{`
	bool breakOneLineBlocks = false; // `if a: { b }` -> three lines
	int maxLineLength = 0;      // 0: no limit; else longer lines are wrapped at the commas of their outermost brackets
};

// Overrides o with the "format" object of the nearest ymm.json in dir or above. Returns the file used, or "".
std::string loadFormatOptions(const std::string &dir, FormatOptions &o);

// The formatted text. With a line range only those lines change.
std::string formatText(const std::string &src, const FormatOptions &o, int fromLine = 0, int toLine = INT_MAX);

} // namespace ymm
