// The language server: LSP message handling on top of Doc / Resolver / Library / compiler diagnostics.
#pragma once
#include "analysis.hpp"
#include "diagnostics.hpp"
#include "library.hpp"
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace ymm {
using json = nlohmann::json;

struct Settings {
	std::string path;
	std::vector<std::string> libraryPaths;
	bool onType = true;
	std::vector<std::string> defines; // NAME or NAME=value, passed as -D (for <<if>> and <<ifdef>>)
	bool release = false;              // --release: warnings are errors
};

#ifdef _WIN32
inline constexpr bool kWindows = true;
#else
inline constexpr bool kWindows = false;
#endif
// `windows` is a parameter so that the unit test checks both spellings on every system
std::string uriToPath(const std::string &uri, bool windows = kWindows);
std::string pathToUri(const std::string &path, bool windows = kWindows);
std::string findCompiler(const std::string &configured); // "" when none

class Server {
public:
	using Sender = std::function<void(const json &)>;
	explicit Server(Sender send) : send_(std::move(send)) {}
	// Handle one incoming message (request or notification).
	void handle(const json &msg);
	// Run diagnostics whose debounce time has passed. Returns the time of the next due run, or max().
	std::chrono::steady_clock::time_point runDue();
	bool shouldExit() const { return exit_; }
	int exitCode() const { return shutdown_ ? 0 : 1; }

	// exposed for tests
	json completion(const Doc &d, int line, int col);
	json hover(const Doc &d, int line, int col);
	json completionItems(const Doc &d, int line, int col);
	json signatureHelp(const Doc &d, int line, int col);
	json codeActions(const Doc &d, const json &context);
	json inlayHints(const Doc &d, int fromLine, int toLine);
	json semanticTokens(const Doc &d);
	json foldingRanges(const Doc &d);
	json formatting(const Doc &d, const json &options, int fromLine, int toLine);
	json definition(const Doc &d, int line, int col);
	json documentSymbols(const Doc &d);
	json references(const Doc &d, int line, int col);
	Library &library() { return lib_; }
	void setCompiler(const std::string &c) { compiler_ = c; }
	void scanLibraries();

private:
	void applySettings(const json &s);
	void scheduleDiagnostics(const std::string &uri, bool immediately);
	void publishDiagnostics(Doc &d);
	json typeDiagnostics(const Doc &d);
	json toLspDiag(const Doc &d, const Diag &g) const;
	json workspaceSymbols(const std::string &query);
	std::vector<const Doc *> workspaceDocs();
	json loc(const Doc &d, int line, int byteCol, int endCol, const std::string &uri) const;
	json range(const Doc &d, int line, int byteCol, int endLine, int endByteCol) const;
	void reply(const json &id, const json &result);
	void replyError(const json &id, int code, const std::string &msg);
	void notify(const std::string &method, const json &params);
	Doc *doc(const std::string &uri);
	std::string explainFor(const Doc &d, int line, int col) const;
	// where `import "rel"` finds the file: next to the importing file, the workspace, then the installed y-- libraries
	std::string resolveImportFile(const Doc &d, const std::string &rel) const;
	const Doc *loadFile(const std::string &path);
	bool isTypeContext(const Doc &d, int prevIdx) const;

	Sender send_;
	Library lib_;
	Settings settings_;
	std::string compiler_;
	std::vector<std::string> folders_;
	std::map<std::string, std::unique_ptr<Doc>> docs_;
	std::map<std::string, std::vector<Diag>> diags_;
	std::map<std::string, std::chrono::steady_clock::time_point> due_;
	struct Cached { long long mtime; std::shared_ptr<Doc> doc; };
	std::map<std::string, Cached> fileCache_;
	std::chrono::steady_clock::time_point lastScan_{};
	std::set<std::string> scannedDirs_;
	bool shutdown_ = false, exit_ = false, warnedNoCompiler_ = false;
};

} // namespace ymm
