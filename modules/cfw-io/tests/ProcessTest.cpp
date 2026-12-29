// Running programs: output on both streams, exit codes, arguments passed
// exactly (spaces, quotes, backslashes, no shell), the working directory, a
// timeout, a program that does not exist, and that a program gets nothing but
// its own streams.

#include "cfw/io/Process.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <poll.h>
#include <unistd.h>
#endif

#include "cfw/io/FileSystem.h"
#include "cfw/io/TemporaryDirectory.h"
#include "cfw/test/Check.h"

using namespace cfw;
using cfw::test::check;
using cfw::test::checkEqual;

namespace {

// An inheritable pipe, as another thread has one while it starts a program.
// Once ended() closes our writing end the pipe is over at once, unless a
// program that was started meanwhile got hold of it.
class OpenPipe {
public:
#ifdef _WIN32
    OpenPipe() {
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        check(CreatePipe(&m_read, &m_write, &inherit, 0), "a pipe");
    }
    bool ended() {
        CloseHandle(m_write);
        DWORD waiting = 0;
        const bool over = !PeekNamedPipe(m_read, nullptr, 0, nullptr, &waiting, nullptr);
        CloseHandle(m_read);
        return over;
    }

private:
    HANDLE m_read = nullptr, m_write = nullptr;
#else
    OpenPipe() { check(::pipe(m_fds) == 0, "a pipe"); }
    bool ended() {
        ::close(m_fds[1]);
        pollfd p{m_fds[0], POLLIN, 0};
        const bool over = ::poll(&p, 1, 0) == 1 && (p.revents & POLLHUP);
        ::close(m_fds[0]);
        return over;
    }

private:
    int m_fds[2] = {-1, -1};
#endif
};

void nothingElseIsInherited(const Path &self) {
    OpenPipe pipe;
    ProcessOptions options;
    options.arguments = {"--run-a-while"};
    std::thread running([&] {
        const auto result = runProcess(self, options);
        check(result && result.value().exitCode == 0, "a program that runs for a while");
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1000)); // by now it has started
    check(pipe.ended(), "does not hold on to a pipe that is not its own");
    running.join();
}

#ifdef _WIN32

void windows() {
    const std::optional<Path> cmd = findExecutable("cmd");
    check(cmd.has_value(), "cmd.exe is on PATH (found through PATHEXT)");
    if (!cmd) {
        return;
    }
    // cmd.exe parses its own command line, so each command is plain tokens.
    auto exitCode = runProcess(*cmd, {{"/c", "exit", "4"}});
    check(bool(exitCode), "cmd runs");
    if (exitCode) {
        checkEqual(exitCode.value().exitCode, 4, "its exit code");
    }
    auto output = runProcess(*cmd, {{"/c", "echo", "out"}});
    check(output && output.value().standardOutput.find("out") != String::npos, "its output");
    auto error = runProcess(*cmd, {{"/c", "echo", "err", "1>&2"}});
    check(error && error.value().standardError.find("err") != String::npos, "its error output");
    check(!runProcess(Path("C:\\no\\such\\program.exe")), "a missing program fails to start");
}

#else

void outputAndExitCode() {
    const std::optional<Path> sh = findExecutable("sh");
    check(sh.has_value(), "sh is on PATH");
    if (!sh) {
        return;
    }
    auto result = runProcess(*sh, {{"-c", "echo out; echo err 1>&2; exit 3"}});
    check(bool(result), "sh runs");
    checkEqual(result.value().standardOutput, String("out\n"), "standard output");
    checkEqual(result.value().standardError, String("err\n"), "standard error");
    checkEqual(result.value().exitCode, 3, "the exit code");
    check(!result.value().timedOut, "in time");
}

void argumentsPassExactly() {
    const std::optional<Path> printf = findExecutable("printf");
    check(printf.has_value(), "printf is on PATH");
    if (!printf) {
        return;
    }
    auto result = runProcess(*printf, {{"%s|", "a b", "\"quoted\"", "back\\slash", "$HOME", ""}});
    checkEqual(result.value().standardOutput, String("a b|\"quoted\"|back\\slash|$HOME||"),
               "no shell: every argument arrives as it was");
}

void workingDirectory() {
    auto dir = TemporaryDirectory::create();
    check(bool(dir), "a temporary directory");
    const std::optional<Path> pwd = findExecutable("pwd");
    if (!dir || !pwd) {
        return;
    }
    ProcessOptions options;
    options.workingDirectory = dir.value().path();
    auto result = runProcess(*pwd, options);
    const String printed = result.value().standardOutput;
    check(printed.find(dir.value().path().fileName()) != String::npos, "runs in the given directory");
}

void timeouts() {
    const std::optional<Path> sleep = findExecutable("sleep");
    if (!sleep) {
        return;
    }
    ProcessOptions options;
    options.arguments = {"10"};
    options.timeout = std::chrono::milliseconds(200);
    const TimePoint start = Clock::now();
    auto result = runProcess(*sleep, options);
    check(result.value().timedOut, "a program past its timeout is stopped");
    check(Clock::now() - start < std::chrono::seconds(5), "promptly");
}

void failures() {
    check(!runProcess(Path("/no/such/program")), "a missing program fails to start");
    check(!findExecutable("no-such-program-cfw").has_value(), "and is not found on PATH");
}

#endif

} // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "--run-a-while") == 0) {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        return 0;
    }
    nothingElseIsInherited(Path(argv[0]));
#ifdef _WIN32
    windows();
#else
    outputAndExitCode();
    argumentsPassExactly();
    workingDirectory();
    timeouts();
    failures();
#endif
    return cfw::test::finish("ProcessTest");
}
