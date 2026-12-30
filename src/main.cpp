// ymm-lsp: y-- language server over stdio (Content-Length framed JSON-RPC).
#include "server.hpp"
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define strncasecmp _strnicmp
#else
#include <strings.h>
#include <unistd.h>
#endif

#ifndef YMM_LSP_VERSION
#define YMM_LSP_VERSION "0.1.0"
#endif

using namespace ymm;

static std::mutex outMutex;
static void sendMessage(const json &j) {
	std::string body = j.dump(-1, ' ', false, json::error_handler_t::replace);
	std::lock_guard<std::mutex> lock(outMutex);
	std::fprintf(stdout, "Content-Length: %zu\r\n\r\n", body.size());
	std::fwrite(body.data(), 1, body.size(), stdout);
	std::fflush(stdout);
}

// reads framed messages; returns false at EOF
static bool readMessage(json &out) {
	for (;;) {
		long len = -1;
		std::string line;
		int c;
		bool any = false;
		for (;;) { // headers
			line.clear();
			while ((c = std::getchar()) != EOF && c != '\n') line += (char)c;
			if (c == EOF && line.empty() && !any) return false;
			any = true;
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.empty()) break;
			if (strncasecmp(line.c_str(), "Content-Length:", 15) == 0) len = std::atol(line.c_str() + 15);
			if (c == EOF) return false;
		}
		if (len < 0) continue;
		std::string body((size_t)len, '\0');
		if (std::fread(&body[0], 1, (size_t)len, stdin) != (size_t)len) return false;
		out = json::parse(body, nullptr, false);
		if (out.is_discarded()) continue; // ignore garbage
		return true;
	}
}

// _exit: the reader thread may sit in a blocking read of stdin, and a normal exit would wait on its lock
[[noreturn]] static void quit(int code) {
	std::fflush(stdout);
	_exit(code);
}

int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++)
		if (!std::strcmp(argv[i], "--version") || !std::strcmp(argv[i], "-v")) {
			std::printf("ymm-lsp %s\n", YMM_LSP_VERSION);
			return 0;
		}

#ifdef _WIN32
	// Content-Length counts bytes: text mode would turn every \n into \r\n (and stop at Ctrl-Z)
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	std::mutex m;
	std::condition_variable cv;
	std::deque<json> queue;
	bool eof = false;
	std::thread reader([&] {
		json msg;
		while (readMessage(msg)) {
			{
				std::lock_guard<std::mutex> l(m);
				queue.push_back(std::move(msg));
			}
			cv.notify_one();
		}
		{
			std::lock_guard<std::mutex> l(m);
			eof = true;
		}
		cv.notify_one();
	});
	reader.detach();

	Server server(sendMessage);
	auto next = std::chrono::steady_clock::time_point::max();
	for (;;) {
		std::deque<json> batch;
		bool done = false;
		{
			std::unique_lock<std::mutex> l(m);
			if (queue.empty() && !eof) {
				if (next == std::chrono::steady_clock::time_point::max()) cv.wait(l, [&] { return !queue.empty() || eof; });
				else cv.wait_until(l, next, [&] { return !queue.empty() || eof; });
			}
			batch.swap(queue);
			done = eof && batch.empty();
		}
		for (auto &msg : batch) {
			server.handle(msg);
			if (server.shouldExit()) quit(server.exitCode());
		}
		next = server.runDue();
		if (done) quit(server.exitCode());
	}
}
