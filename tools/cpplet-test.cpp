// cpplet-test — the linked test harness (#906; design decided in #901).
//
// Why this exists. Every signal a bash runner can read is a channel the
// subject under test also controls: `cpplet --execute` exits 1 for a
// guest's own `return 1`, for a rejected compilation and for an
// interpreter trap alike, and exit 0 with no output is also exactly what a
// compiler that executed NOTHING produces. #901 measured the second half
// of that with a mutant whose scheduler never runs — 845 of 1088
// tree_interp tests and 123 of 123 sampled std tests stayed green.
//
// So this binary links the compiler instead of spawning it, and takes its
// verdict from structured state rather than from a process exit code.
//
// Three properties hold it together:
//
//   * Each test runs in a `fork`ed child WITHOUT `exec`. A linked harness
//     shares its address space with an interpreter that can hang, blow the
//     stack or corrupt its own heap (the class `CPPLET_HEAP_POISON`
//     exists to catch); inspecting live objects in the harness's own
//     process would mean one bad test falsifying every later verdict.
//
//   * The verdict travels in a `MAP_SHARED | MAP_ANONYMOUS` page created
//     before the fork. Anonymous memory has no filesystem name and no
//     `RuntimeHost` intrinsic addresses raw host memory, so the guest
//     cannot name the channel — there is nothing to name. A private file
//     descriptor would NOT do: `DefaultRuntimeHost::file_open` is an
//     unrestricted `fopen`, so a test could open `/dev/fd/N` and write
//     into the channel; `env_get` rules out a shared secret in the
//     environment for the same reason.
//
//   * Absence of a record is itself a verdict. A child killed by a signal,
//     or SIGKILLed at the deadline, leaves the page's magic unset — which
//     is a different observation from "returned 1", not something to
//     disentangle afterwards.
//
// Guest output still goes through `dup2` of ONE pipe onto fd 1 and fd 2,
// byte-for-byte reproducing what `2>&1` gave the bash runners, so every
// existing golden compares unchanged. The test protocol is unchanged too:
// `.in` / `.expected` / `.exit` / `.args` / `.skip`, same kind mapping.
//
// Scope today is the `run-one.sh` equivalent — one test, `--bless`,
// `--cmd`. Suite mode is #907; spawn mode for the driver surface that only
// the real binary has (and for `rule_probe`, a different binary entirely)
// is #908.

#include "driver/command_line.h"
#include "driver/run.h"

#include "diagnostics/diagnostics.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------
// The verdict record
// ---------------------------------------------------------------------------

// POD by construction: it lives in a shared page, so it may hold no
// pointer into either process's heap. `magic` is written LAST, and only
// when the record is complete — the parent treats anything else as "the
// child never got here".
constexpr std::uint32_t kVerdictMagic = 0x63707456;  // "cptV"

struct Verdict {
    std::uint32_t magic;
    std::int32_t  exit_code;      // what the standalone binary would return
    std::int32_t  completion;     // ExecutionLiveness::Completion
    std::uint8_t  entered_main;
    std::uint8_t  had_errors;
    std::uint64_t transitions;
    char          message[512];   // exception text, truncated
};

// How the run ended, as the harness reports it. Derived from the record
// plus the child's wait status — never from the exit code alone.
enum class Outcome {
    NoRecord,       // child died before writing — signal, or SIGKILL at the deadline
    Timeout,
    DidNotRun,      // the interpreter reported a clean run having executed NOTHING
    Rejected,       // compilation produced errors; the program never started
    Trapped,        // ran, then left by exception
    GuestReturned,  // ran to completion; `exit_code` is the guest's own value
    NoExecution,    // a dump mode — no program was supposed to run
};

const char* outcome_label(Outcome o) {
    switch (o) {
        case Outcome::NoRecord:      return "crash (no verdict record)";
        case Outcome::Timeout:       return "timeout";
        case Outcome::DidNotRun:     return "executed nothing";
        case Outcome::Rejected:      return "compilation rejected";
        case Outcome::Trapped:       return "interpreter trap";
        case Outcome::GuestReturned: return "guest returned";
        case Outcome::NoExecution:   return "dump (no execution)";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// Test spec: the protocol, unchanged
// ---------------------------------------------------------------------------

struct TestSpec {
    fs::path input;
    std::string kind;    // parent directory name
    std::string suite;   // unit | std
    bool is_dump = false;
    // Whole invocation, argv[0] included. `argv[1] == "build"` is how the
    // build subcommand is recognised, so this order matters.
    std::vector<std::string> argv;
};

[[noreturn]] void die(const std::string& msg) {
    std::cerr << "cpplet-test: " << msg << '\n';
    std::exit(2);
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool file_exists(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

// `.args`: one token per line, `#` comments and blank lines skipped. The
// first bare `--` line splits cpplet options (which go before the input
// path) from the guest tail (which goes at the very end, because `--` is
// cpplet's guest-argument separator, #843). Mirrors run-unit.sh's
// `read_extra_args` exactly.
void read_args(const fs::path& args_file,
               std::vector<std::string>& extra,
               std::vector<std::string>& tail) {
    if (!file_exists(args_file)) return;
    std::ifstream in(args_file);
    std::string line;
    bool past_sep = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (!past_sep && line == "--") past_sep = true;
        if (past_sep) tail.push_back(line);
        else extra.push_back(line);
    }
}

fs::path resolve_test(const std::string& query) {
    if (file_exists(query)) return query;
    if (file_exists(query + ".in")) return query + ".in";

    std::vector<fs::path> matches;
    for (const char* root : {"tests/unit", "tests/std"}) {
        std::error_code ec;
        if (!fs::is_directory(root, ec)) continue;
        for (const auto& dir : fs::directory_iterator(root, ec)) {
            if (!dir.is_directory()) continue;
            std::error_code ec2;
            for (const auto& f : fs::directory_iterator(dir.path(), ec2)) {
                if (f.path().extension() != ".in") continue;
                if (f.path().filename().string().find(query) != std::string::npos)
                    matches.push_back(f.path());
            }
        }
    }
    if (matches.empty())
        die("no test matching '" + query + "' under tests/unit or tests/std");
    if (matches.size() > 1) {
        // An exact basename match wins over substring matches.
        std::vector<fs::path> exact;
        for (const auto& m : matches)
            if (m.filename().string() == query + ".in") exact.push_back(m);
        if (exact.size() == 1) return exact[0];
        std::sort(matches.begin(), matches.end());
        std::cerr << "cpplet-test: '" << query << "' is ambiguous:\n";
        for (const auto& m : matches) std::cerr << "  " << m.string() << '\n';
        std::exit(2);
    }
    return matches[0];
}

TestSpec build_spec(const fs::path& input) {
    TestSpec s;
    s.input = input;
    s.kind = input.parent_path().filename().string();
    s.suite = input.parent_path().parent_path().filename().string();

    std::vector<std::string> extra, tail;
    read_args(fs::path(input).replace_extension(".args"), extra, tail);

    // Same table as run-one.sh / run-unit.sh. A kind that is not mapped is
    // a hard error, never a quiet pass (#293).
    std::string dump_flag;
    const std::string key = s.suite + "/" + s.kind;
    if (s.suite == "std") {
        // --execute -I std
    } else if (key == "unit/tree_interp" || key == "unit/multi_input"
               || key == "unit/program" || key == "unit/build") {
        // --execute; extra inputs / flags come from .args
    } else if (key == "unit/rule_probe") {
        // The one kind whose binary is NOT cpplet (#322). Linked mode
        // cannot run it — `rule-probe` has its own main(). It moves to
        // spawn mode in #908; until then say so instead of pretending.
        die("kind 'unit/rule_probe' runs a different binary and needs spawn "
            "mode (#908); use tests/run-one.sh for it");
    } else if (key == "unit/pp_lexer") {
        dump_flag = "--dump-pp-tokens";
    } else if (key == "unit/preprocessor") {
        dump_flag = "--dump-preprocessed-tokens";
    } else if (key == "unit/literal_escape_resolver") {
        dump_flag = "--dump-escape-resolved-tokens";
    } else if (key == "unit/string_literal_concatenator") {
        dump_flag = "--dump-concatenated-tokens";
    } else if (key == "unit/token_lexer") {
        dump_flag = "--dump-tokens";
    } else if (key == "unit/parser") {
        dump_flag = "--dump-ast";
    } else if (key == "unit/symbols") {
        dump_flag = "--dump-symbols";
    } else if (key == "unit/resolved_ast") {
        dump_flag = "--dump-resolved-ast";
    } else if (key == "unit/instantiations") {
        dump_flag = "--dump-instantiations";
    } else if (key == "unit/instance_symbols") {
        dump_flag = "--dump-instance-symbols";
    } else if (key == "unit/tree_ir") {
        dump_flag = "--dump-tree-ir";
    } else {
        die("unknown test kind '" + key + "' for " + input.string());
    }
    s.is_dump = !dump_flag.empty();

    s.argv.push_back("cpplet");
    for (const auto& a : extra) s.argv.push_back(a);
    if (s.is_dump) {
        s.argv.push_back(dump_flag);
        s.argv.push_back(input.string());
    } else if (key == "unit/build") {
        // The whole invocation lives in .args (`build` + a fixture project
        // dir); the .in is a placeholder the command never reads.
    } else if (s.suite == "std") {
        s.argv.push_back("--execute");
        s.argv.push_back("-I");
        s.argv.push_back("std");
        s.argv.push_back(input.string());
    } else {
        s.argv.push_back("--execute");
        s.argv.push_back(input.string());
    }
    for (const auto& a : tail) s.argv.push_back(a);
    return s;
}

// ---------------------------------------------------------------------------
// Running one test: fork, capture, verdict
// ---------------------------------------------------------------------------

struct RunResult {
    Outcome outcome = Outcome::NoRecord;
    int exit_code = 0;
    std::string output;      // stdout and stderr, interleaved as `2>&1` gave them
    std::string message;     // exception text, when there is one
    bool entered_main = false;
    std::uint64_t transitions = 0;
    int signal = 0;          // nonzero when the child died by signal
};

// The child half. Never returns.
[[noreturn]] void run_child(const TestSpec& spec, Verdict* verdict, int pipe_w) {
    // Its own process group, so the deadline can kill the whole tree and a
    // spawned grandchild cannot outlive the test (the #465 contract the
    // bash wrapper already carried).
    setpgid(0, 0);

    // ONE pipe onto both descriptors: that is what makes the capture
    // byte-identical to the `2>&1` the goldens were blessed against.
    dup2(pipe_w, STDOUT_FILENO);
    dup2(pipe_w, STDERR_FILENO);
    if (pipe_w > STDERR_FILENO) close(pipe_w);

    std::vector<char*> argv;
    argv.reserve(spec.argv.size() + 1);
    for (const auto& a : spec.argv) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    int rc = 1;
    driver::RunReport report;
    std::string message;
    bool trapped_by_host = false;

    try {
        driver::CommandLine cmd;
        int exit_code = 0;
        if (!driver::parse_command_line(static_cast<int>(spec.argv.size()),
                                        argv.data(), cmd, exit_code)) {
            rc = exit_code;
        } else {
            rc = driver::run(std::move(cmd), &report);
        }
    } catch (const std::exception& e) {
        // Mirrors main.cpp, including the empty-`what()` terminate
        // convention (C2 / P2900 `__cpplet_terminate`): an empty message
        // means the diagnostic was already printed, so do not add a
        // second "cpplet:" line.
        const char* what = e.what();
        if (what && *what) Diagnostics::emit_tool_error(std::cerr, what);
        message = what ? what : "";
        trapped_by_host = true;
        rc = 1;
    } catch (...) {
        Diagnostics::emit_tool_error(std::cerr,
                                     "internal error (unknown exception)");
        message = "internal error (unknown exception)";
        trapped_by_host = true;
        rc = 1;
    }

    verdict->exit_code = rc;
    verdict->completion = static_cast<std::int32_t>(
        trapped_by_host ? ExecutionLiveness::Completion::Trapped
                        : report.liveness.completion);
    verdict->entered_main = report.liveness.entered_main ? 1 : 0;
    verdict->had_errors = report.had_errors ? 1 : 0;
    verdict->transitions = report.liveness.transitions;
    // NOTE: `exit_code` is the CLAMPED value — `Compiler` applies `& 0xff`
    // before returning it (compiler.cpp), so the guest's unclamped `int64`
    // does not reach here yet. Carrying it is worth doing (it is free on
    // this path and the clamp is a process-boundary artefact) but it means
    // widening what `Compiler::execute` reports, which belongs with the
    // rest of the verdict record in #907.
    std::snprintf(verdict->message, sizeof(verdict->message), "%s",
                  message.c_str());

    // Everything the guest wrote must reach the pipe before the process
    // goes away: `_exit` deliberately skips the stdio flush that `exit`
    // would do, because running destructors over a possibly corrupted
    // interpreter heap is exactly the hazard the fork exists to contain.
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);

    // Written last: the parent reads `magic` as "the child got all the way
    // here", so a partial record is indistinguishable from none.
    verdict->magic = kVerdictMagic;
    _exit(rc);
}

RunResult run_test(const TestSpec& spec, int timeout_seconds) {
    RunResult result;

    void* page = mmap(nullptr, sizeof(Verdict), PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) die("mmap for the verdict channel failed");
    auto* verdict = static_cast<Verdict*>(page);
    std::memset(verdict, 0, sizeof(Verdict));

    int fds[2];
    if (pipe(fds) != 0) die("pipe failed");

    // Anything this process has buffered would otherwise be duplicated
    // into the child's copy and land in the captured output.
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);

    const pid_t pid = fork();
    if (pid < 0) die("fork failed");
    if (pid == 0) {
        close(fds[0]);
        run_child(spec, verdict, fds[1]);
    }
    close(fds[1]);
    // The parent also sets the group, so a deadline that fires before the
    // child reaches its own setpgid still has a group to kill.
    setpgid(pid, pid);

    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::seconds(timeout_seconds);
    bool timed_out = false;

    for (;;) {
        const auto now = clock::now();
        if (now >= deadline) { timed_out = true; break; }
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        struct pollfd pfd { fds[0], POLLIN, 0 };
        const int pr = poll(&pfd, 1, static_cast<int>(left.count()));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) { timed_out = true; break; }
        char buf[8192];
        const ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;   // EOF — the child is done writing
        result.output.append(buf, static_cast<std::size_t>(n));
    }

    if (timed_out) {
        // Kill the GROUP, not just the child: a test that spawned
        // anything must not outlive its deadline.
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        // Drain whatever is already buffered so a hung test still shows
        // what it managed to print. NON-blocking on purpose: a blocking
        // read here would hang the harness itself if anything still holds
        // the write end, which is precisely the failure mode the deadline
        // exists to prevent.
        fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
        for (;;) {
            char buf[8192];
            const ssize_t n = read(fds[0], buf, sizeof(buf));
            if (n <= 0) break;
            result.output.append(buf, static_cast<std::size_t>(n));
        }
    }
    close(fds[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    if (WIFSIGNALED(status)) result.signal = WTERMSIG(status);

    if (timed_out) {
        result.outcome = Outcome::Timeout;
        result.exit_code = 124;
    } else if (verdict->magic != kVerdictMagic) {
        // Absence of a record IS the verdict: the child died before it
        // could describe what happened.
        result.outcome = Outcome::NoRecord;
        result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    } else {
        result.exit_code = verdict->exit_code;
        result.entered_main = verdict->entered_main != 0;
        result.transitions = verdict->transitions;
        result.message = verdict->message;
        const auto completion =
            static_cast<ExecutionLiveness::Completion>(verdict->completion);
        if (completion == ExecutionLiveness::Completion::Trapped) {
            result.outcome = Outcome::Trapped;
        } else if (completion == ExecutionLiveness::Completion::Returned) {
            // THE liveness rule (#901). The interpreter says it completed a
            // run; the step counter says nothing was stepped. A compiler
            // that executed nothing produces exactly "exit 0, no output" —
            // the shape 845/1088 tree_interp and 123/123 sampled std tests
            // assert. Whatever the golden says, this is not a pass.
            result.outcome = result.entered_main ? Outcome::GuestReturned
                                                 : Outcome::DidNotRun;
        } else if (verdict->had_errors) {
            result.outcome = Outcome::Rejected;
        } else {
            result.outcome = Outcome::NoExecution;
        }
    }

    munmap(page, sizeof(Verdict));
    return result;
}

// ---------------------------------------------------------------------------
// Verdict reporting
// ---------------------------------------------------------------------------

void print_diff(const std::string& expected, const std::string& actual) {
    // Deliberately not a full diff algorithm: the harness prints both
    // sides and the first differing line, which is what a failing golden
    // needs. Suite mode (#907) can grow a real diff.
    std::istringstream e(expected), a(actual);
    std::string el, al;
    std::size_t line = 1;
    while (true) {
        const bool he = static_cast<bool>(std::getline(e, el));
        const bool ha = static_cast<bool>(std::getline(a, al));
        if (!he && !ha) break;
        if (he != ha || el != al) {
            std::cout << "  first difference at line " << line << ":\n";
            std::cout << "    expected: " << (he ? el : "<end of file>") << '\n';
            std::cout << "    actual:   " << (ha ? al : "<end of file>") << '\n';
            return;
        }
        ++line;
    }
}

int report(const TestSpec& spec, const RunResult& r, int timeout_seconds) {
    const fs::path expected_path = fs::path(spec.input).replace_extension(".expected");
    const fs::path exit_path = fs::path(spec.input).replace_extension(".exit");
    const std::string rel = spec.input.string();

    if (r.outcome == Outcome::Timeout) {
        std::cout << "FAIL " << rel << " (TIMEOUT after " << timeout_seconds
                  << "s)\n";
        return 124;
    }
    if (r.outcome == Outcome::NoRecord) {
        std::cout << "FAIL " << rel << '\n';
        std::cout << "  the child died without writing a verdict";
        if (r.signal) std::cout << " (signal " << r.signal << ")";
        std::cout << " — this is a crash in cpplet, not a test failure\n";
        if (!r.output.empty()) std::cout << r.output;
        return 1;
    }

    bool fail = false;

    if (spec.is_dump) {
        // A missing golden asserts nothing, so it is a FAIL, never a quiet
        // pass (#294) — the single-test half of the same rule the suite
        // runners carry.
        if (!file_exists(expected_path)) {
            std::cout << "FAIL " << rel << '\n';
            std::cout << "  no golden: " << expected_path.string()
                      << " is missing, so this dump test\n";
            std::cout << "  asserts nothing — create it with --bless and READ"
                         " the diff.\n";
            return 1;
        }
        const std::string expected = read_file(expected_path);
        if (expected != r.output) {
            std::cout << "  golden mismatch\n";
            print_diff(expected, r.output);
            fail = true;
        }
        if (r.exit_code != 0)
            std::cout << "  note: cpplet exited " << r.exit_code << '\n';
    } else {
        int expected_exit = 0;
        if (file_exists(exit_path)) expected_exit = std::atoi(read_file(exit_path).c_str());

        if (file_exists(expected_path)) {
            const std::string expected = read_file(expected_path);
            if (expected != r.output) {
                std::cout << "  golden mismatch\n";
                print_diff(expected, r.output);
                fail = true;
            }
        } else if (!r.output.empty()) {
            std::cout << "  unexpected output (expected empty):\n";
            std::istringstream in(r.output);
            std::string line;
            while (std::getline(in, line)) std::cout << "    " << line << '\n';
            fail = true;
        }
        if (r.exit_code != expected_exit) {
            std::cout << "  exit: expected " << expected_exit << ", got "
                      << r.exit_code << '\n';
            fail = true;
        }
    }

    // The liveness rule outranks the golden. A test can only "pass" by
    // matching output and exit — both of which a compiler that ran nothing
    // reproduces exactly — so this is the check that has to be able to
    // overrule a green golden, not the other way round.
    if (r.outcome == Outcome::DidNotRun) {
        std::cout << "  liveness: the interpreter reported a completed run"
                     " having executed NOTHING\n";
        std::cout << "  (entered_main=false, transitions=" << r.transitions
                  << " — all of them global initialisation). Whatever the\n";
        std::cout << "  golden says, this asserts nothing about execution."
                     " See #901.\n";
        fail = true;
    }

    if (!fail) {
        std::cout << "PASS " << rel;
        if (r.outcome == Outcome::GuestReturned)
            std::cout << "  [ran, " << r.transitions << " steps]";
        std::cout << '\n';
        return 0;
    }
    std::cout << "FAIL " << rel << "  [" << outcome_label(r.outcome) << "]\n";
    return 1;
}

int bless(const TestSpec& spec, const RunResult& r) {
    const fs::path expected_path = fs::path(spec.input).replace_extension(".expected");
    const fs::path exit_path = fs::path(spec.input).replace_extension(".exit");

    // Refuse to bless a run that proves nothing. Blessing the golden of a
    // compiler that executed nothing manufactures exactly the green test
    // #901 is about.
    if (r.outcome == Outcome::DidNotRun) {
        std::cerr << "cpplet-test: refusing to bless — the run executed"
                     " NOTHING (entered_main=false).\n";
        return 2;
    }
    if (r.outcome == Outcome::Timeout || r.outcome == Outcome::NoRecord) {
        std::cerr << "cpplet-test: refusing to bless — the run did not"
                     " complete (" << outcome_label(r.outcome) << ").\n";
        return 2;
    }

    if (spec.is_dump) {
        std::ofstream(expected_path, std::ios::binary) << r.output;
        std::cout << "blessed " << expected_path.string() << '\n';
        return 0;
    }
    if (!r.output.empty()) {
        std::ofstream(expected_path, std::ios::binary) << r.output;
        std::cout << "blessed " << expected_path.string() << '\n';
    } else if (file_exists(expected_path)) {
        fs::remove(expected_path);
        std::cout << "removed " << expected_path.string()
                  << " (output now empty)\n";
    } else {
        std::cout << "output empty — no .expected needed\n";
    }
    if (r.exit_code != 0) {
        std::ofstream(exit_path) << r.exit_code << '\n';
        std::cout << "blessed " << exit_path.string() << " = " << r.exit_code
                  << '\n';
    } else if (file_exists(exit_path)) {
        fs::remove(exit_path);
        std::cout << "removed " << exit_path.string() << " (exit now 0)\n";
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr <<
            "usage: cpplet-test <test> [--bless|--cmd]\n"
            "\n"
            "Runs ONE cpplet test in a forked child, taking its verdict from\n"
            "interpreter state rather than from a process exit code (#906;\n"
            "design in #901). <test> is a path to a .in file or a bare name.\n"
            "\n"
            "  --bless   overwrite .expected/.exit from the actual run\n"
            "  --cmd     print the command the test would run\n"
            "\n"
            "Timeout: 20s by default; override with TIMEOUT=N.\n";
        return 2;
    }

    const std::string query = argv[1];
    bool do_bless = false, do_cmd = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--bless") do_bless = true;
        else if (a == "--cmd") do_cmd = true;
        else die("unknown option " + a);
    }

    int timeout_seconds = 20;
    if (const char* t = std::getenv("TIMEOUT")) {
        const int v = std::atoi(t);
        if (v > 0) timeout_seconds = v;
    }

    const fs::path input = resolve_test(query);

    // `.skip` is the ONE sanctioned way for a test not to run, and its
    // first line names the blocking issue. Reported apart from passes,
    // never as one.
    const fs::path skip_path = fs::path(input).replace_extension(".skip");
    if (file_exists(skip_path)) {
        std::string reason = read_file(skip_path);
        const auto nl = reason.find('\n');
        if (nl != std::string::npos) reason.resize(nl);
        std::cout << "SKIP " << input.string() << "  " << reason << '\n';
        return 0;
    }

    const TestSpec spec = build_spec(input);

    if (do_cmd) {
        for (std::size_t i = 0; i < spec.argv.size(); ++i)
            std::cout << (i ? " " : "") << spec.argv[i];
        std::cout << '\n';
        return 0;
    }

    const RunResult r = run_test(spec, timeout_seconds);
    if (do_bless) return bless(spec, r);
    return report(spec, r, timeout_seconds);
}
