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
};

// Overrides o with the "format" object of the nearest ymm.json in dir or above. Returns the file used, or "".
std::string loadFormatOptions(const std::string &dir, FormatOptions &o);

// The formatted text. With a line range only those lines are re-indented and trimmed (line count unchanged).
std::string formatText(const std::string &src, const FormatOptions &o, int fromLine = 0, int toLine = INT_MAX);

} // namespace ymm
