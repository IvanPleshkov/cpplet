#include "backends/native_runner.h"

#include "backends/code_generator.h"
#include "ir/ir.h"
#include "lir/builder.h"
#include "runtime/runtime_host.h"
#include "target/target.h"

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>

// Starting a compiler needs processes. cpplet's own std/ has none, so a
// cpplet compiled by itself refuses (`run` below).
#if defined(__has_include)
#if __has_include(<sys/wait.h>) && __has_include(<unistd.h>)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define CPPLET_NATIVE_POSIX 1
#endif
#endif

#ifdef CPPLET_NATIVE_POSIX
namespace {

namespace fs = std::filesystem;

// Removes the build directory on every way out.
struct Scratch {
    fs::path dir;
    ~Scratch() {
        std::error_code ec;
        if (!dir.empty()) fs::remove_all(dir, ec);
    }
};

// Starts `program` with `args`, its name included; -1 when it cannot.
// `env` (NAME=value, may be empty) is added to its environment; `reads` is a
// descriptor the child must not keep.
pid_t start(const std::string& program, const std::vector<std::string>& args, const std::string& env, int closed_in_child) {
    std::vector<char*> raw;
    for (const std::string& a : args) raw.push_back(const_cast<char*>(a.c_str()));
    raw.push_back(nullptr);
    std::cout.flush();
    std::cerr.flush();
    const pid_t pid = ::fork();
    if (pid != 0) return pid;
    if (closed_in_child >= 0) ::close(closed_in_child);
    if (!env.empty()) ::putenv(const_cast<char*>(env.c_str()));
    ::execvp(program.c_str(), raw.data());
    ::_exit(127);
}
int wait_for(pid_t pid) {
    int status = -1;
    if (pid < 0) return -1;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return status;
}

std::vector<std::string> words(const std::string& s) {
    std::istringstream in(s);
    std::vector<std::string> out;
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

// How to compile for a target on this machine, and how to run the result.
struct Toolchain {
    std::string compiler;
    std::vector<std::string> flags;
    std::string emulator;
};
Toolchain toolchain_for(const target::TargetInfo& ti) {
    Toolchain t;
    t.compiler = "cc -O1";
    if (ti.arch == target::Arch::X86) {
        // SSE2: LIR says where the x87 format applies.
        t.flags = {"-m32", "-msse2", "-mfpmath=sse"};
    } else if (ti.arch == target::Arch::AArch64) {
        t.compiler = "aarch64-linux-gnu-gcc -O1";
        t.flags = {"-static"};
        t.emulator = "qemu-aarch64";
    }
    if (const char* cc = std::getenv("CPPLET_CC")) t.compiler = cc;
    return t;
}

}  // namespace
#endif

RunResult NativeRunner::run(const ir::Module& m, const std::vector<std::string>& argv,
                            RuntimeHost& host) {
    RunResult out;
    std::vector<lir::Problem> problems;
    const std::unique_ptr<lir::Module> program = lir::build(m, evaluator_, problems);
    if (!program) {
        for (const lir::Problem& p : problems) {
            if (!out.failure.empty()) out.failure += '\n';
            if (p.line != 0) out.failure += std::to_string(p.line) + ":" + std::to_string(p.column) + ": ";
            out.failure += p.what;
        }
        return out;
    }
#ifdef CPPLET_NATIVE_POSIX
    std::error_code ec;
    std::string pattern = (fs::temp_directory_path(ec) / "cpplet-XXXXXX").string();
    if (!::mkdtemp(pattern.data())) {
        out.failure = "cannot create a directory for the generated program";
        return out;
    }
    const Scratch scratch{pattern};
    const fs::path source = scratch.dir / "program.c", binary = scratch.dir / "program";
    {
        std::ofstream file(source, std::ios::binary);
        if (!generator_.generate(*program, file, out.failure)) return out;
        file.flush();
        if (!file) { out.failure = "cannot write the generated program"; return out; }
    }
    if (const char* keep = std::getenv("CPPLET_KEEP_C"))
        fs::copy_file(source, fs::path(keep) / "program.c", fs::copy_options::overwrite_existing, ec);

    const Toolchain tc = toolchain_for(m.target.info);
    const fs::path library = fs::path(runtime_dir_) / "rt" / m.target.info.triple / "libcpplet_rt.a";
    if (!fs::is_regular_file(library, ec)) {
        out.failure = "no runtime library for " + m.target.info.triple + " (" + library.string() + "); see `make rt`";
        return out;
    }
    std::vector<std::string> cc = words(tc.compiler);
    cc.insert(cc.end(), tc.flags.begin(), tc.flags.end());
    for (const char* a : {"-std=c11", "-w", "-ffp-contract=off", "-o"}) cc.push_back(a);
    cc.push_back(binary.string());
    cc.push_back(source.string());
    cc.push_back(library.string());
    cc.push_back("-lstdc++");
    cc.push_back("-lm");
    cc.push_back("-pthread");
    if (const int status = wait_for(start(cc[0], cc, "", -1)); status != 0) {
        out.failure = "the C compiler failed on the generated program (" + cc[0] + ")";
        return out;
    }

    // The program reports through a pipe that it entered `main`, and why it
    // was ended if it was: an exit code cannot say either.
    int fds[2];
    if (::pipe(fds) != 0) { out.failure = "cannot create a pipe"; return out; }
    // The program's name is the one the interpreter gives it.
    const std::string name = argv.empty() ? binary.string() : argv[0];
    std::string file = binary.string();
    std::vector<std::string> args{name};
    if (!tc.emulator.empty()) {
        args = {tc.emulator, "-0", name, file};
        file = tc.emulator;
    }
    for (std::size_t i = 1; i < argv.size(); ++i) args.push_back(argv[i]);
    const pid_t pid = start(file, args, "CPPLET_REPORT_FD=" + std::to_string(fds[1]), fds[0]);
    ::close(fds[1]);
    std::string report;
    char buffer[512];
    for (ssize_t n; (n = ::read(fds[0], buffer, sizeof buffer)) > 0;)
        report.append(buffer, static_cast<std::size_t>(n));
    ::close(fds[0]);
    const int status = wait_for(pid);

    if (report.compare(0, 5, "main\n") == 0) {
        out.liveness.entered_main = true;
        out.liveness.transitions = 1;
        report.erase(0, 5);
        host.report_entered_main();
    }
    out.liveness.completion = ExecutionLiveness::Completion::Trapped;
    if (report.compare(0, 5, "trap ") == 0) {
        out.failure = report.substr(5);
    } else if (status == -1) {
        out.failure = "cannot start the generated program";
    } else if (WIFSIGNALED(status)) {
        out.failure = "the generated program was ended by signal " + std::to_string(WTERMSIG(status));
    } else {
        out.exit_code = WEXITSTATUS(status);
        out.liveness.completion = ExecutionLiveness::Completion::Returned;
    }
#else
    (void)argv;
    (void)host;
    out.failure = "this build of cpplet cannot start a C compiler";
#endif
    return out;
}
