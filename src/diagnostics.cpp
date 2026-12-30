#include "diagnostics.hpp"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <regex>
#include <sstream>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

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

// one argument as CommandLineToArgvW and the C runtime read it back: backslashes only count before a quote
std::string quoteArg(const std::string &a) {
	if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) return a;
	std::string q = "\"";
	size_t slashes = 0;
	for (char c : a) {
		if (c == '"') q.append(slashes + 1, '\\');
		slashes = c == '\\' ? slashes + 1 : 0;
		q += c;
	}
	return q.append(slashes, '\\') + "\"";
}

#ifdef _WIN32
static std::wstring widen(const std::string &s) {
	if (s.empty()) return L"";
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	std::wstring w((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
	return w;
}

// a junction: a link to a folder that needs no privilege
static bool makeJunction(const fs::path &target, const fs::path &link) {
	std::error_code ec;
	if (!fs::create_directory(link, ec)) return false;
	HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	bool ok = false;
	if (h != INVALID_HANDLE_VALUE) {
		const std::wstring shown = fs::absolute(target, ec).make_preferred().wstring(), real = L"\\??\\" + shown;
		const WORD realLen = (WORD)(real.size() * 2), shownLen = (WORD)(shown.size() * 2);
		// REPARSE_DATA_BUFFER of a mount point (its header belongs to the driver kit): tag, length, 0, then offset and length of both names, then the names
		const WORD head[8] = {(WORD)(IO_REPARSE_TAG_MOUNT_POINT & 0xFFFF), (WORD)(IO_REPARSE_TAG_MOUNT_POINT >> 16), (WORD)(realLen + shownLen + 12), 0, 0, realLen, (WORD)(realLen + 2), shownLen};
		std::string data((const char *)head, sizeof head);
		data.append((const char *)real.c_str(), realLen + 2u).append((const char *)shown.c_str(), shownLen + 2u);
		DWORD n = 0;
		ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &data[0], (DWORD)data.size(), nullptr, 0, &n, nullptr) != 0;
		CloseHandle(h);
	}
	if (!ok) RemoveDirectoryW(link.c_str());
	return ok;
}

bool runCommand(const std::vector<std::string> &argv, const std::string &cwd, std::string &out, int timeoutMs) {
	if (argv.empty()) return false;
	std::string line;
	for (auto &a : argv) line += (line.empty() ? "" : " ") + quoteArg(a);
	std::wstring cl = widen(line);
	// both pipe ends are made here; only the write end and NUL are handed to the child, and the read end stays ours
	SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
	HANDLE rd = nullptr, wr = nullptr;
	if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
	SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
	HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
	HANDLE inherit[2] = {wr, nul};
	STARTUPINFOEXW si{};
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = nul;
	si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wr;
	SIZE_T attrSize = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
	std::vector<char> attrBuf(attrSize);
	si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
	const bool attrs = InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize);
	const bool attrOk = attrs && nul != INVALID_HANDLE_VALUE &&
		UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
	// a job object kills the child and everything it started at the time limit (and when we go away)
	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job) {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
		li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
	}
	PROCESS_INFORMATION pi{};
	std::wstring wcwd = widen(cwd);
	BOOL created = attrOk && CreateProcessW(nullptr, &cl[0], nullptr, nullptr, TRUE,
		CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
	if (attrs) DeleteProcThreadAttributeList(si.lpAttributeList);
	CloseHandle(wr);
	if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
	auto cleanup = [&] {
		CloseHandle(rd);
		if (job) CloseHandle(job); // KILL_ON_JOB_CLOSE: nothing of the child outlives the call
	};
	if (!created) { cleanup(); return false; }
	if (job) AssignProcessToJobObject(job, pi.hProcess); // fails only inside an old job without nesting: then TerminateProcess below
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	auto start = std::chrono::steady_clock::now();
	char buf[4096];
	bool timedOut = false;
	for (;;) {
		if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() >= timeoutMs) { timedOut = true; break; }
		DWORD avail = 0;
		if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break; // broken pipe: every writer is gone
		if (avail > 0) {
			DWORD n = 0;
			if (!ReadFile(rd, buf, (DWORD)std::min<size_t>(sizeof buf, avail), &n, nullptr) || n == 0) break;
			out.append(buf, n);
			continue;
		}
		if (WaitForSingleObject(pi.hProcess, 10) == WAIT_OBJECT_0) { // exited: whatever it wrote is in the pipe already
			DWORD more = 0;
			if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &more, nullptr) || more == 0) break;
		}
	}
	if (timedOut) {
		if (job) TerminateJobObject(job, 1);
		TerminateProcess(pi.hProcess, 1);
	}
	WaitForSingleObject(pi.hProcess, 2000);
	CloseHandle(pi.hProcess);
	cleanup();
	return !timedOut;
}
#else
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
#endif

bool compileBuffer(const std::string &compiler, const std::string &docDir, const std::string &baseName, const std::string &text,
	std::string &output, const std::vector<std::string> &flags, bool emitCpp) {
	std::error_code ec;
	fs::path dir;
	const fs::path tempRoot = fs::temp_directory_path(ec);
	if (ec) return false;
#ifdef _WIN32
	// no mkdtemp: a random name in the user's temp folder; create_directory says false when the name is taken
	static std::mt19937_64 rng{std::random_device{}()};
	for (int tries = 0;; tries++) {
		dir = tempRoot / ("ymm-lsp-" + std::to_string(rng() % 1000000000ULL));
		if (fs::create_directory(dir, ec)) break;
		if (tries > 20) return false;
	}
#else
	std::string tmpl = (tempRoot / "ymm-lsp-XXXXXX").string();
	std::vector<char> t(tmpl.begin(), tmpl.end());
	t.push_back(0);
	if (!mkdtemp(t.data())) return false;
	dir = t.data();
#endif
	std::string base = baseName.empty() ? "buffer.ymm" : baseName;
	{
		std::ofstream f(dir / base, std::ios::binary);
		f << text;
	}
	std::vector<fs::path> links; // links to folders
	if (!docDir.empty() && fs::is_directory(docDir, ec)) {
		int count = 0;
#ifdef _WIN32
		uintmax_t copied = 0;
#endif
		for (auto it = fs::directory_iterator(docDir, ec); !ec && it != fs::directory_iterator() && count < 500; it.increment(ec)) {
			auto name = it->path().filename();
			if (name == base || it->path().extension() == ".ymc") continue;
			std::error_code le;
#ifdef _WIN32
			// symlinks need a privilege on Windows, junctions and hard links do not
			if (it->is_directory(le)) {
				if (makeJunction(it->path(), dir / name)) links.push_back(dir / name);
			} else {
				fs::create_hard_link(it->path(), dir / name, le);
				const uintmax_t size = le ? it->file_size(le) : 0;
				// a hard link stays on one drive. shortcut: 1 MiB a file and 16 MiB in all are copied for each check, run the compiler in the document's folder when that is too little
				if (!le && size > 0 && size <= 1u << 20 && (copied += size) <= 16u << 20) fs::copy_file(it->path(), dir / name, le);
			}
#else
			fs::create_symlink(it->path(), dir / name, le);
#endif
			count++;
		}
	}
	std::vector<std::string> argv{compiler, emitCpp ? "--emit-cpp" : "-c"};
	for (auto &f : flags) argv.push_back(f); // -D NAME, --release
	argv.push_back(base);
	if (emitCpp) { argv.push_back("-o"); argv.push_back("ymm-lsp-out.cpp"); }
	bool ok = runCommand(argv, dir.string(), output, 15000);
#ifdef _WIN32
	for (const auto &l : links)
		if (!RemoveDirectoryW(l.c_str())) return ok; // takes the junction away, never what it leads to; should that fail, the temporary folder stays rather than the user's files go
#endif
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
