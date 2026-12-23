#include "diagnostics.hpp"
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <fcntl.h>
#include <poll.h>
#include <regex>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace ymm {
namespace fs = std::filesystem;

static std::vector<std::string> splitLines(const std::string &s) {
	std::vector<std::string> v;
	std::stringstream ss(s);
	std::string l;
	while (std::getline(ss, l)) {
		if (!l.empty() && l.back() == '\r') l.pop_back();
		v.push_back(l);
	}
	return v;
}

std::vector<Diag> parseDiagnostics(const std::string &output) {
	static const std::regex head(R"(^(error|warning)\[(\w+)\s+([\w-]+)\]:\s*(.*)$)");
	static const std::regex headNoName(R"(^(error|warning)\[(\w+)\]:\s*(.*)$)");
	static const std::regex arrow(R"(^\s*-->\s*(.*):(\d+):(\d+))");
	static const std::regex note(R"(^\s*=\s*(\w+):\s*(.*)$)");
	static const std::regex fix(R"(^\s*(\d+) ~ (.*)$)");
	static const std::regex caret(R"(^\s*\|\s?(\s*)(\^+))");
	std::vector<Diag> out;
	Diag *cur = nullptr;
	int srcLine = -1; // line number shown in the snippet, to match the caret row
	for (auto &l : splitLines(output)) {
		std::smatch m;
		if (std::regex_match(l, m, head)) {
			out.emplace_back();
			cur = &out.back();
			cur->severity = m[1] == "error" ? 1 : 2;
			cur->code = m[2];
			cur->name = m[3];
			cur->message = m[4];
			srcLine = -1;
		} else if (std::regex_match(l, m, headNoName)) {
			out.emplace_back();
			cur = &out.back();
			cur->severity = m[1] == "error" ? 1 : 2;
			cur->code = m[2];
			cur->message = m[3];
			srcLine = -1;
		} else if (!cur) {
			continue;
		} else if (std::regex_search(l, m, arrow)) {
			cur->file = m[1];
			cur->line = std::max(0, std::atoi(m[2].str().c_str()) - 1);
			cur->col = std::max(0, std::atoi(m[3].str().c_str()) - 1);
			srcLine = cur->line + 1;
		} else if (std::regex_match(l, m, note)) {
			cur->notes.push_back(m[1].str() + ": " + m[2].str());
		} else if (std::regex_match(l, m, fix)) { // the line as `suggestion:` would have it
			if (cur->fixLine < 0 && !cur->notes.empty() && cur->notes.back().compare(0, 11, "suggestion:") == 0) {
				cur->fixLine = std::max(0, std::atoi(m[1].str().c_str()) - 1);
				cur->fixText = m[2];
			}
		} else if (std::regex_search(l, m, caret) && l.find('|') != std::string::npos && l.find_first_not_of(" \t") == l.find('|')) {
			cur->length = std::max<int>(1, (int)m[2].length());
			// a caret row sits under the source row; trust its column only if it agrees with the arrow
		} else if (l.empty() && cur) {
			// blank line ends the block
			cur = nullptr;
		}
		(void)srcLine;
	}
	return out;
}

bool runCommand(const std::vector<std::string> &argv, const std::string &cwd, std::string &out, int timeoutMs) {
	int fds[2];
	if (pipe(fds) != 0) return false;
	pid_t pid = fork();
	if (pid < 0) return false;
	if (pid == 0) {
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		close(fds[0]);
		close(fds[1]);
		int nul = open("/dev/null", O_RDONLY);
		if (nul >= 0) dup2(nul, 0);
		if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(126);
		std::vector<char *> a;
		for (auto &s : argv) a.push_back(const_cast<char *>(s.c_str()));
		a.push_back(nullptr);
		execvp(a[0], a.data());
		_exit(127);
	}
	close(fds[1]);
	auto start = std::chrono::steady_clock::now();
	char buf[4096];
	bool timedOut = false;
	for (;;) {
		auto left = timeoutMs - (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		if (left <= 0) { timedOut = true; break; }
		pollfd p{fds[0], POLLIN, 0};
		int r = poll(&p, 1, left);
		if (r < 0) break;
		if (r == 0) continue;
		ssize_t n = read(fds[0], buf, sizeof buf);
		if (n <= 0) break;
		out.append(buf, (size_t)n);
	}
	close(fds[0]);
	if (timedOut) kill(pid, SIGKILL);
	int status = 0;
	waitpid(pid, &status, 0);
	if (!timedOut && WIFEXITED(status) && WEXITSTATUS(status) == 127) return false; // exec failed
	return !timedOut;
}

bool compileBuffer(const std::string &compiler, const std::string &docDir, const std::string &baseName, const std::string &text,
	std::string &output, const std::vector<std::string> &flags, bool emitCpp) {
	std::error_code ec;
	std::string tmpl = (fs::temp_directory_path(ec) / "ymm-lsp-XXXXXX").string();
	std::vector<char> t(tmpl.begin(), tmpl.end());
	t.push_back(0);
	if (!mkdtemp(t.data())) return false;
	fs::path dir = t.data();
	std::string base = baseName.empty() ? "buffer.ymm" : baseName;
	{
		std::ofstream f(dir / base, std::ios::binary);
		f << text;
	}
	if (!docDir.empty() && fs::is_directory(docDir, ec)) {
		int count = 0;
		for (auto it = fs::directory_iterator(docDir, ec); !ec && it != fs::directory_iterator() && count < 500; it.increment(ec)) {
			auto name = it->path().filename();
			if (name == base || it->path().extension() == ".ymc") continue;
			fs::create_symlink(it->path(), dir / name, ec);
			count++;
		}
	}
	std::vector<std::string> argv{compiler, emitCpp ? "--emit-cpp" : "-c"};
	for (auto &f : flags) argv.push_back(f); // -D NAME, --release
	argv.push_back(base);
	if (emitCpp) { argv.push_back("-o"); argv.push_back("ymm-lsp-out.cpp"); }
	bool ok = runCommand(argv, dir.string(), output, 15000);
	fs::remove_all(dir, ec); // removes the symlinks, not their targets
	return ok;
}

std::string explainCode(const std::string &compiler, const std::string &code) {
	static std::map<std::string, std::string> cache;
	auto it = cache.find(code);
	if (it != cache.end()) return it->second;
	std::string out;
	if (!runCommand({compiler, "explain", code}, "", out, 5000)) out.clear();
	return cache[code] = out;
}

} // namespace ymm
