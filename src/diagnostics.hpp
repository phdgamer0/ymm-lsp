// Run `ymm -c` on a buffer and turn its text output into diagnostics.
#pragma once
#include <string>
#include <vector>

namespace ymm {

struct Diag {
	int severity = 1; // LSP: 1 error, 2 warning
	std::string code, name, message; // code "E0041", name "ModuleNotFoundError" / "unused-variable"
	std::string file;                // file named in the "-->" line
	int line = 0, col = 0, length = 1; // 0-based line, 0-based byte column, caret count
	std::vector<std::string> notes;  // help / note / suggestion lines, "help: ..." etc.
	int fixLine = -1;                // the compiler's suggestion: line `fixLine` (0-based) becomes `fixText`; -1 when none
	std::string fixText;
};

// Parse compiler output. Blocks start with "error[E0041 Name]: msg" or "warning[W0001 name]: msg".
std::vector<Diag> parseDiagnostics(const std::string &output);

// Compile `text` with `compiler`. The buffer is written to a temporary directory; entries of `docDir`
// are linked there (symlinks; hard links and junctions on Windows) so relative imports work, and nothing lands in the user's tree.
// `baseName` is the file name shown in messages. Returns false if the compiler could not be run.
bool compileBuffer(const std::string &compiler, const std::string &docDir, const std::string &baseName, const std::string &text,
	std::string &output, const std::vector<std::string> &flags = {}, bool emitCpp = false);
// emitCpp: `ymm --emit-cpp` instead of `-c` (the native-only lints, W0050, come from that run); the C++ is discarded.

// `ymm explain CODE` output ("" if unavailable). Cached.
std::string explainCode(const std::string &compiler, const std::string &code);

// One argument of a Windows command line, quoted where needed.
std::string quoteArg(const std::string &a);

// Run a command, capture stdout+stderr, kill after timeoutMs. Returns false if it could not be started.
bool runCommand(const std::vector<std::string> &argv, const std::string &cwd, std::string &out, int timeoutMs);

} // namespace ymm
