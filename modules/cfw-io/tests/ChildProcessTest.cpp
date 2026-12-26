// ChildProcess: collected and streamed output, input, passed descriptors,
// interrupting and stopping. POSIX shells drive it; on Windows the test
// checks starting and stopping only.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

#include "cfw/io/ChildProcess.h"
#include "cfw/io/Process.h"
#include "cfw/test/Check.h"

#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#endif

using namespace cfw;
using cfw::test::check;
using cfw::test::checkEqual;

namespace {

// Waits until the program has written "ready".
bool waitReady(ChildProcess &p) {
    String out;
    for (int i = 0; i < 500; ++i) {
        out += p.takeStandardOutput();
        if (out.find("ready") != String::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// Destroys `p` while a program that it started holds its output open for
// kHoldSeconds; that must not hold up the destructor.
constexpr int kHoldSeconds = 8;
void checkDestroyedInTime(std::unique_ptr<ChildProcess> p) {
    const TimePoint start = Clock::now();
    p.reset();
    check(Clock::now() - start < std::chrono::seconds(4), "destroying it does not wait for what it started");
}

} // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "--hold-output") == 0) {
        std::puts("ready");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::seconds(kHoldSeconds));
        return 0;
    }
#ifdef _WIN32
    const auto cmd = findExecutable("cmd");
    check(cmd.has_value(), "cmd.exe is found");
    if (cmd) {
        ChildProcessOptions o;
        o.arguments = {"/c", "echo hello"};
        auto p = ChildProcess::start(*cmd, o);
        check(bool(p), "a program starts");
        if (p) {
            check(p.value()->wait(std::chrono::seconds(10)), "and ends");
            checkEqual(p.value()->exitCode().value_or(-1), 0, "with exit code 0");
        }
        // cmd runs this test again, which keeps cmd's output open after cmd
        // is stopped.
        o.arguments = {"/c", argv[0], "--hold-output"};
        auto holder = ChildProcess::start(*cmd, o);
        check(bool(holder), "cmd starts another program");
        if (holder) {
            check(waitReady(*holder.value()), "which runs");
            checkDestroyedInTime(std::move(holder).value());
        }
    }
#else
    const auto sh = findExecutable("sh");
    check(sh.has_value(), "sh is found");
    if (!sh) {
        return cfw::test::finish("ChildProcessTest");
    }
    {
        // Input in, collected output out.
        ChildProcessOptions o;
        o.arguments = {"-c", "echo start; cat; echo oops >&2; exit 3"};
        o.writableInput = true;
        auto p = std::move(ChildProcess::start(*sh, o)).value();
        check(p->write("one\ntwo\n"), "writing to its input");
        p->closeInput();
        check(p->wait(std::chrono::seconds(5)), "it ends when its input does");
        checkEqual(p->exitCode().value_or(-1), 3, "with its exit code");
        // The collectors may finish a moment after the exit.
        String out, err;
        for (int i = 0; i < 100 && (out.size() < 14 || err.empty()); ++i) {
            out += p->takeStandardOutput();
            err += p->takeStandardError();
            usleep(10000);
        }
        checkEqual(out, String("start\none\ntwo\n"), "its output is collected");
        checkEqual(err, String("oops\n"), "and its errors");
    }
    {
        // Streamed binary output, read in exact pieces.
        ChildProcessOptions o;
        o.arguments = {"-c", "printf 'abcdefgh'"};
        o.standardOutput = ChildProcessOptions::Output::Stream;
        auto p = std::move(ChildProcess::start(*sh, o)).value();
        std::byte buf[4];
        check(p->readExactly(buf), "the first four bytes");
        check(char(buf[0]) == 'a' && char(buf[3]) == 'd', "are abcd");
        check(p->readExactly(buf) && char(buf[0]) == 'e', "then efgh");
        check(!p->readExactly(buf), "then the end");
    }
    {
        // A descriptor passed as 3.
        int pipeFds[2];
        check(::pipe(pipeFds) == 0, "a pipe");
        ChildProcessOptions o;
        o.arguments = {"-c", "echo via-three >&3"};
        o.passDescriptors = {pipeFds[1]};
        auto p = std::move(ChildProcess::start(*sh, o)).value();
        ::close(pipeFds[1]);
        char text[32] = {};
        const ssize_t n = ::read(pipeFds[0], text, sizeof text - 1);
        ::close(pipeFds[0]);
        checkEqual(String(text, n > 0 ? std::size_t(n) : 0), String("via-three\n"), "the child writes to descriptor 3");
        p->wait(std::chrono::seconds(5));
    }
    {
        // Interrupt: SIGINT, which this test run again dies of. Not a shell
        // running sleep: dash holds the signal back until sleep has ended.
        ChildProcessOptions o;
        o.arguments = {"--hold-output"};
        auto p = std::move(ChildProcess::start(argv[0], o)).value();
        check(waitReady(*p) && p->running(), "a long program runs");
        p->interrupt();
        check(p->wait(std::chrono::seconds(5)), "interrupt stops it");
        checkEqual(p->exitCode().value_or(-1), 128 + 2, "by SIGINT");
    }
    {
        // Destroying a running one stops it.
        ChildProcessOptions o;
        o.arguments = {"-c", "trap '' TERM; echo ready; sleep " + std::to_string(kHoldSeconds) + "; exit 0"};
        auto p = std::move(ChildProcess::start(*sh, o)).value();
        const pid_t pid = pid_t(p->processId());
        check(waitReady(*p), "a program that ignores TERM runs");
        checkDestroyedInTime(std::move(p)); // its sleep still holds the output
        check(::kill(pid, 0) != 0, "destroying it ends the program (killed when it ignores TERM)");
    }
    check(!ChildProcess::start(Path("/nonexistent/program"), {}), "a missing program fails to start");
#endif
    return cfw::test::finish("ChildProcessTest");
}
