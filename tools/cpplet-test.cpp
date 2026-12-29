// cpplet-test — the linked test harness (#906/#907; design decided in #901).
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
// PARALLELISM comes from several concurrent forks, never from threads: the
// parent must stay single-threaded, because fork-without-exec in a
// multi-threaded process inherits exactly one thread into a child whose
// locks may be held by threads that no longer exist.
//
// SPAWN MODE (fork + exec of a real binary) exists for what linking cannot
// reach. Today that is `rule_probe`, whose binary is `./rule-probe` and not
// cpplet at all. After `exec` the child's memory is replaced, so no verdict
// record can come back — the verdict is then rc plus streams, exactly what
// bash had. Extending it to pin main.cpp's own residue is #908.
//
// TARGETS (#2300 T7e stage 4). `--target=<triple>` runs every test for that
// target: `--target=<canonical>` is prepended to each cpplet invocation
// except the kinds whose `.args` is the whole invocation (`driver/`,
// `build/`) and `rule_probe/`. A test graded under a target uses its
// `<name>.<triple>.expected` / `<name>.<triple>.exit` override when one
// exists, and the summary counts those. An override is checked on every
// run, whatever the target: one identical to the default (absent golden ≡
// empty, absent exit ≡ 0), one whose suffix is not a canonical non-default
// triple, or one on a kind that takes no target FAILs its test. The bash
// runners implement the same protocol (tests/lib/target.sh, CPPLET_TARGET=);
// tests/run-harness-selftest.sh pins both.

#include "driver/command_line.h"
#include "driver/run.h"

#include "diagnostics/diagnostics.h"
#include "target/target.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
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
#include <map>
#include <set>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

using clock_type = std::chrono::steady_clock;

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
    NoExecution,    // a dump mode, or spawn mode — no program was supposed to run
};

const char* outcome_label(Outcome o) {
    switch (o) {
        case Outcome::NoRecord:      return "crash (no verdict record)";
        case Outcome::Timeout:       return "timeout";
        case Outcome::DidNotRun:     return "executed nothing";
        case Outcome::Rejected:      return "compilation rejected";
        case Outcome::Trapped:       return "interpreter trap";
        case Outcome::GuestReturned: return "guest returned";
        case Outcome::NoExecution:   return "no execution";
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
    // The kind runs under `--target=` and so may carry per-target
    // overrides: every kind but `driver`, `build` and `rule_probe`.
    bool takes_target = true;
    // The kind executes a program in this process: it runs under
    // `--backend=c` too.
    bool takes_backend = false;
    // Two kinds must fork AND exec rather than link:
    //   `rule_probe` runs ./rule-probe, which has its own main();
    //   `driver` pins what only the real ./cpplet binary has — argv
    //     handling, the top-level catch, the `& 0xff` clamp — i.e. exactly
    //     the surface linking BYPASSES (#908).
    // After `exec` the child's memory is replaced, so no verdict record
    // can come back: the verdict is rc + streams, with no liveness claim.
    bool needs_spawn = false;
    std::string spawn_binary;
    // Whole invocation, argv[0] included. `argv[1] == "build"` is how the
    // build subcommand is recognised, so this order matters.
    std::vector<std::string> argv;
    // A skipped test whose per-target files are broken: it is graded (FAIL,
    // with the problems) in its discovery position, but never run.
    bool do_not_run = false;
    // Set when the spec could not be built at all (unmapped kind). A test
    // the harness does not know how to run is a FAILURE, never a quiet
    // pass — the invariant `run-harness-selftest.sh` pins (#293).
    std::string spec_error;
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

std::string probe_binary() {
    if (const char* p = std::getenv("PROBE")) return p;
    return "./rule-probe";
}

std::string cpplet_binary() {
    if (const char* p = std::getenv("CPPLET")) return p;
    return "./cpplet";
}

// The selected target's canonical triple ("" = none selected: the
// default, with no flag) and the default target's, set once in main.
std::string g_target;
std::string g_default_triple;

// `--backend=c` (docs/design/codegen.md §8): every behavioural test runs as
// generated C and is graded against the same golden. What cannot agree is
// named, with its reason, in backend_file(); a construct the generator does not
// support yet is counted apart, and the number of passing tests of a suite
// may not fall below the one pinned there.
bool g_native = false;
const std::string& backend_file() {
    static const std::string f = [] {
        const char* e = std::getenv("CPPLET_BACKEND_LIST");   // run-harness-selftest.sh
        return std::string(e && *e ? e : "tests/backend-c.txt");
    }();
    return f;
}
struct BackendList {
    std::map<std::string, std::string> differs;       // test path -> reason
    std::set<std::string> this_target;                // listed for `--target` alone
    std::set<std::string> by_chance;                  // `<test>.in?`: may agree
    std::map<std::string, std::size_t> least_passed;  // suite directory -> count
};
const BackendList& backend_list() {
    static const BackendList list = [] {
        BackendList l;
        std::istringstream in(read_file(backend_file()));
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream words(line);
            std::string first, second;
            words >> first >> second;
            if (first == "@passed") {
                std::size_t n = 0;
                words >> n;
                const std::size_t at = second.find('@');   // `<suite>@<triple>`
                if ((at == std::string::npos ? "" : second.substr(at + 1)) == g_target)
                    l.least_passed[second.substr(0, at)] = n;
                continue;
            }
            std::string reason;
            std::getline(words, reason);
            reason = second + reason;
            if (const std::size_t at = first.rfind(".in@"); at != std::string::npos) {
                // `<test>.in@<triple>`: a difference of that target alone.
                const std::string triple = first.substr(at + 4);
                first.resize(at + 3);
                if (triple != g_target) {
                    if (!file_exists(first) || reason.empty()) die(backend_file() + ": '" + line + "': no such test, or no reason");
                    continue;
                }
                l.this_target.insert(first);
            } else if (first.size() > 4 && first.compare(first.size() - 4, 4, ".in?") == 0) {
                first.pop_back();
                l.by_chance.insert(first);
            }
            if (!file_exists(first) || reason.empty() || !l.differs.emplace(first, reason).second)
                die(backend_file() + ": '" + line + "': a line is `<test>.in <reason>`,"
                    " once per existing test");
        }
        return l;
    }();
    return list;
}

// The golden / exit file a test is graded against: the selected target's
// override when the kind takes one and it exists, else the default.
fs::path graded_file(const TestSpec& spec, const char* ext) {
    const fs::path def = fs::path(spec.input).replace_extension(ext);
    if (g_target.empty() || !spec.takes_target) return def;
    fs::path ov = fs::path(spec.input).replace_extension(
        "." + g_target + ext);
    return file_exists(ov) ? ov : def;
}

bool graded_by_override(const TestSpec& spec) {
    if (g_target.empty() || !spec.takes_target) return false;
    if (file_exists(fs::path(spec.input).replace_extension("." + g_target + ".expected")))
        return true;
    // An `.exit` override grades only a behavioural kind (N6: on a dump kind
    // it is a broken override, reported by `override_problems`).
    return !spec.is_dump
        && file_exists(fs::path(spec.input).replace_extension("." + g_target + ".exit"));
}

// N1 — the per-target files of every test in a directory, indexed ONCE per
// directory (a scan per test was 3421 x 7218 directory entries for
// tree_interp). Key: the test stem; value: the file names
// `<stem>.<suffix>.{expected,exit,skip}`. A file whose `<stem>.<suffix>`
// is itself a test (`<stem>.<suffix>.in`) belongs to that test, not to
// `<stem>` — a dotted test name is refused anyway (`dotted_name_problem`).
struct DirIndex {
    std::map<std::string, std::vector<std::string>> by_stem;
};

const DirIndex& dir_index(const fs::path& dir) {
    static std::map<std::string, DirIndex> cache;
    const std::string key = dir.empty() ? std::string(".") : dir.string();
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    DirIndex idx;
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& f : fs::directory_iterator(key, ec))
        names.push_back(f.path().filename().string());
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
        const auto last = name.rfind('.');
        const auto first = name.find('.');
        if (last == std::string::npos || first == last) continue;   // `<stem>.<ext>`
        const std::string ext = name.substr(last);
        if (ext != ".expected" && ext != ".exit" && ext != ".skip") continue;
        const std::string owner = name.substr(0, last);          // `<stem>.<suffix>`
        if (std::binary_search(names.begin(), names.end(), owner + ".in")) continue;
        idx.by_stem[name.substr(0, first)].push_back(name);
    }
    return cache.emplace(key, std::move(idx)).first->second;
}

// N4 — a test name with a '.' would be read as `<name>.<triple>` by the
// override protocol: refused, in both runners.
std::string dotted_name_problem(const TestSpec& spec) {
    const std::string stem = fs::path(spec.input).stem().string();
    if (stem.find('.') == std::string::npos) return {};
    return "test name '" + stem + "' contains a '.': it would collide with the"
           " per-target files `<name>.<triple>.expected/.exit/.skip`";
}

// An `.exit` file's value: decimal digits alone, surrounding ASCII
// whitespace (space, \t, \n, \r, \v, \f) trimmed, leading zeros allowed
// (`0042` is 42), at most 255 — the rule of tests/lib/target.sh's
// `exit_value_of`. Anything else (empty, `4 2`, `+42`, `42 # why`, `256`,
// a NUL byte, a non-ASCII space or digit) is -1, and `override_problems`
// FAILs the test before it is graded.
int parse_exit(const std::string& text) {
    auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v'
            || c == '\f';
    };
    std::size_t b = 0, e = text.size();
    while (b < e && ws(text[b])) ++b;
    while (e > b && ws(text[e - 1])) --e;
    if (b == e) return -1;
    for (std::size_t i = b; i < e; ++i)
        if (text[i] < '0' || text[i] > '9') return -1;   // NUL included
    while (e - b > 1 && text[b] == '0') ++b;
    if (e - b > 3) return -1;
    int v = 0;
    for (std::size_t i = b; i < e; ++i) v = v * 10 + (text[i] - '0');
    return v <= 255 ? v : -1;
}

// The `.exit` files of a test that hold no exit status: its default one and
// every `<name>.<suffix>.exit` override (the same files tests/lib/target.sh
// checks).
void malformed_exit_problems(const TestSpec& spec, std::vector<std::string>& out) {
    const fs::path def = fs::path(spec.input).replace_extension(".exit");
    std::vector<fs::path> files;
    if (file_exists(def)) files.push_back(def);
    const std::string stem = fs::path(spec.input).stem().string();
    const fs::path dir = spec.input.parent_path();
    const DirIndex& idx = dir_index(dir);
    if (auto it = idx.by_stem.find(stem); it != idx.by_stem.end())
        for (const std::string& name : it->second)
            if (fs::path(name).extension() == ".exit") files.push_back(dir / name);
    for (const fs::path& f : files) {
        const std::string text = read_file(f);
        if (parse_exit(text) >= 0) continue;
        std::string shown = text.substr(0, 40);
        for (char& c : shown) if (c == '\n' || c == '\0') c = ' ';
        out.push_back("malformed exit file " + f.string() + ": '" + shown
                      + "' — an exit status is decimal digits alone (0..255)");
    }
}

// #2559 — a test of a kind that takes the target may not name one in its
// `.args`: the suite's `--target=` is prepended and the `.args` appended, so
// the test's own would decide the target (or, since cpplet refuses a second
// `--target`, reject the run) while the verdict is counted for the suite's.
// Only the cpplet options count (the tokens `read_args` puts before the
// input); tests/lib/target.sh `test_file_problems` applies the same rule.
void args_target_problems(const TestSpec& spec, std::vector<std::string>& out) {
    if (!spec.takes_target) return;
    const fs::path args_file = fs::path(spec.input).replace_extension(".args");
    std::vector<std::string> extra, tail;
    read_args(args_file, extra, tail);
    for (const std::string& a : extra) {
        if (a == "--target" || a.rfind("--target=", 0) == 0)
            out.push_back(args_file.string() + " names a target ('" + a
                          + "'): the runner gives the test the suite's target,"
                            " so it may not pick its own (a per-target result is a"
                            " `<name>.<triple>.expected`/`.exit` override)");
    }
}

// Every problem with the test's per-target files, checked on every run
// whatever the target (the protocol in the header comment). Empty = clean.
std::vector<std::string> override_problems(const TestSpec& spec) {
    std::vector<std::string> out;
    if (std::string d = dotted_name_problem(spec); !d.empty()) out.push_back(d);
    args_target_problems(spec, out);
    malformed_exit_problems(spec, out);
    const std::string stem = fs::path(spec.input).stem().string();
    const fs::path dir = spec.input.parent_path();
    const DirIndex& idx = dir_index(dir);
    auto it = idx.by_stem.find(stem);
    if (it == idx.by_stem.end()) return out;
    for (const std::string& name : it->second) {
        const fs::path f = dir / name;
        const std::string ext = f.extension().string();   // .expected / .exit / .skip
        const std::string suffix =
            name.substr(stem.size() + 1, name.size() - stem.size() - 1 - ext.size());
        const char* what = ext == ".skip" ? "per-target skip " : "override ";
        if (!spec.takes_target) {
            out.push_back(std::string(what) + f.string() + ": the " + spec.kind
                          + " kind takes no target (its .args is the whole invocation)");
            continue;
        }
        if (suffix.empty()) {
            out.push_back(std::string(what) + f.string() + ": names no target triple"
                          " (an empty suffix)");
            continue;
        }
        const target::Target* t = target::lookup(suffix);
        if (!t || t->info.triple != suffix) {
            out.push_back(std::string(what) + f.string() + ": '" + suffix
                          + "' is not a canonical target triple"
                          + (t ? " (it names " + t->info.triple + ")" : std::string()));
            continue;
        }
        if (suffix == g_default_triple) {
            out.push_back(std::string(what) + f.string()
                          + ": names the default target, whose file is "
                          + fs::path(spec.input).replace_extension(ext).string());
            continue;
        }
        const fs::path def = fs::path(spec.input).replace_extension(ext);
        if (ext == ".skip") {
            if (file_exists(def))
                out.push_back("stale per-target skip " + f.string()
                              + ": the test is already skipped on every target ("
                              + def.string() + ")");
        } else if (ext == ".exit") {
            if (spec.is_dump) {
                out.push_back("override " + f.string() + ": a dump kind grades no"
                              " exit code, so this override asserts nothing");
                continue;
            }
            const int d = file_exists(def) ? parse_exit(read_file(def)) : 0;
            const int o = parse_exit(read_file(f));
            if (o < 0) continue;   // malformed: reported above
            if (o == d)
                out.push_back("stale override " + f.string()
                              + ": identical to the default exit code ("
                              + std::to_string(d) + ")");
        } else if (file_exists(def)) {
            if (read_file(f) == read_file(def))
                out.push_back("stale override " + f.string() + ": identical to "
                              + def.string());
        } else if (read_file(f).empty()) {
            out.push_back("stale override " + f.string()
                          + ": empty, as the absent default golden already asserts");
        }
    }
    return out;
}

TestSpec build_spec(const fs::path& input) {
    TestSpec s;
    s.input = input;
    s.kind = input.parent_path().filename().string();
    // std-ness is a property of WHERE the test lives, because that is what
    // selects `-I std`. Everything else is keyed on the kind alone, exactly
    // as run-unit.sh's `dump_flag_for` does — the enclosing directory is
    // NOT part of the key, or `run-harness-selftest.sh` could not point a
    // runner at its fixture tree (which is not under tests/unit by design,
    // so the suite cannot discover it).
    s.suite = input.parent_path().parent_path().filename().string();
    const bool is_std = s.suite == "std";

    std::vector<std::string> extra, tail;
    read_args(fs::path(input).replace_extension(".args"), extra, tail);

    // A kind that is not mapped is a hard failure, never a quiet pass
    // (#293 — that shape read 973/0 green with a test asserting nothing).
    std::string dump_flag;
    const std::string& kind = s.kind;
    if (is_std) {
        // --execute -I std
        s.takes_backend = true;
    } else if (kind == "tree_interp" || kind == "multi_input"
               || kind == "program" || kind == "build") {
        // --execute; extra inputs / flags come from .args
        s.takes_backend = kind != "build";
    } else if (kind == "rule_probe") {
        s.needs_spawn = true;
        s.spawn_binary = probe_binary();
        s.is_dump = true;
        s.takes_target = false;
    } else if (kind == "driver") {
        s.takes_target = false;
        // #908 — the kind that exists BECAUSE linking bypasses main.cpp.
        // Running it linked would defeat its whole purpose, so it always
        // spawns the real binary. Behavioural protocol; the whole
        // invocation lives in `.args`, like `build`.
        s.needs_spawn = true;
        s.spawn_binary = cpplet_binary();
    } else if (kind == "pp_lexer") {
        dump_flag = "--dump-pp-tokens";
    } else if (kind == "preprocessor") {
        dump_flag = "--dump-preprocessed-tokens";
    } else if (kind == "literal_escape_resolver") {
        dump_flag = "--dump-escape-resolved-tokens";
    } else if (kind == "string_literal_concatenator") {
        dump_flag = "--dump-concatenated-tokens";
    } else if (kind == "token_lexer") {
        dump_flag = "--dump-tokens";
    } else if (kind == "parser") {
        dump_flag = "--dump-ast";
    } else if (kind == "symbols") {
        dump_flag = "--dump-symbols";
    } else if (kind == "resolved_ast") {
        dump_flag = "--dump-resolved-ast";
    } else if (kind == "instantiations") {
        dump_flag = "--dump-instantiations";
    } else if (kind == "instance_symbols") {
        dump_flag = "--dump-instance-symbols";
    } else if (kind == "tree_ir") {
        dump_flag = "--dump-tree-ir";
    } else if (kind == "lir") {
        dump_flag = "--dump-lir";
    } else {
        s.spec_error = "unknown test kind '" + kind + "'";
        return s;
    }
    if (!dump_flag.empty()) s.is_dump = true;
    if (!is_std && kind == "build") s.takes_target = false;

    s.argv.push_back(s.needs_spawn ? s.spawn_binary : std::string("cpplet"));
    if (!g_target.empty() && s.takes_target) s.argv.push_back("--target=" + g_target);
    if (g_native && s.takes_backend) s.argv.push_back("--backend=c");
    for (const auto& a : extra) s.argv.push_back(a);
    if (kind == "build" || kind == "driver") {
        // The whole invocation lives in .args (for `build`, the subcommand
        // plus a fixture project dir); the .in is a placeholder the command
        // never reads unless .args names it explicitly.
    } else if (s.is_dump) {
        if (!dump_flag.empty()) s.argv.push_back(dump_flag);
        s.argv.push_back(input.string());
    } else if (is_std) {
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
// One job: fork, capture, verdict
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

    // What a test reads does not depend on the runner's own input: a suite that a script starts would take the
    // lines of that script, one in the background of a terminal would stop.
    if (const int nothing = open("/dev/null", O_RDONLY); nothing > STDIN_FILENO) {
        dup2(nothing, STDIN_FILENO);
        close(nothing);
    }

    std::vector<char*> argv;
    argv.reserve(spec.argv.size() + 1);
    for (const auto& a : spec.argv) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    if (spec.needs_spawn) {
        // Replaces this image, so the shared page can never be written —
        // the parent knows not to expect a record for a spawn job.
        execv(argv[0], argv.data());
        std::fprintf(stderr, "cpplet-test: cannot exec %s: %s\n", argv[0],
                     std::strerror(errno));
        std::fflush(nullptr);
        _exit(127);
    }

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
    // does not reach here yet. Carrying it is worth doing (the clamp is a
    // process-boundary artefact) but it means widening what
    // `Compiler::execute` reports; tracked with the rest of the record.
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

// Parent-side state for one in-flight test.
struct Job {
    TestSpec spec;
    std::size_t index = 0;          // position in the discovery order
    pid_t pid = -1;
    int fd = -1;                    // read end; -1 once drained
    Verdict* page = nullptr;
    clock_type::time_point deadline;
    RunResult result;
    bool timed_out = false;
    bool finished = false;
};

void start_job(Job& job, int timeout_seconds) {
    void* page = mmap(nullptr, sizeof(Verdict), PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) die("mmap for the verdict channel failed");
    job.page = static_cast<Verdict*>(page);
    std::memset(job.page, 0, sizeof(Verdict));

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
        run_child(job.spec, job.page, fds[1]);
    }
    close(fds[1]);
    // The parent also sets the group, so a deadline that fires before the
    // child reaches its own setpgid still has a group to kill.
    setpgid(pid, pid);

    job.pid = pid;
    job.fd = fds[0];
    job.deadline = clock_type::now() + std::chrono::seconds(timeout_seconds);
}

// Reap `job` once its pipe is drained (or its deadline has passed) and
// turn what we observed into a verdict.
void finish_job(Job& job) {
    if (job.timed_out) {
        // Kill the GROUP, not just the child: a test that spawned anything
        // must not outlive its deadline.
        kill(-job.pid, SIGKILL);
        kill(job.pid, SIGKILL);
        if (job.fd >= 0) {
            // Drain what is already buffered so a hung test still shows
            // what it managed to print. NON-blocking on purpose: a
            // blocking read would hang the harness itself if anything
            // still holds the write end, which is the very failure mode
            // the deadline exists to prevent.
            fcntl(job.fd, F_SETFL, fcntl(job.fd, F_GETFL, 0) | O_NONBLOCK);
            for (;;) {
                char buf[8192];
                const ssize_t n = read(job.fd, buf, sizeof(buf));
                if (n <= 0) break;
                job.result.output.append(buf, static_cast<std::size_t>(n));
            }
        }
    }
    if (job.fd >= 0) { close(job.fd); job.fd = -1; }

    int status = 0;
    while (waitpid(job.pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFSIGNALED(status)) job.result.signal = WTERMSIG(status);

    RunResult& r = job.result;
    if (job.timed_out) {
        r.outcome = Outcome::Timeout;
        r.exit_code = 124;
    } else if (job.spec.needs_spawn) {
        // After `exec` there is no record by construction; the verdict is
        // rc plus streams, exactly what the bash runner had.
        r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        r.outcome = WIFSIGNALED(status) ? Outcome::NoRecord
                                        : Outcome::NoExecution;
    } else if (job.page->magic != kVerdictMagic) {
        // Absence of a record IS the verdict: the child died before it
        // could describe what happened.
        r.outcome = Outcome::NoRecord;
        r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    } else {
        r.exit_code = job.page->exit_code;
        r.entered_main = job.page->entered_main != 0;
        r.transitions = job.page->transitions;
        r.message = job.page->message;
        const auto completion =
            static_cast<ExecutionLiveness::Completion>(job.page->completion);
        if (completion == ExecutionLiveness::Completion::Trapped) {
            r.outcome = Outcome::Trapped;
        } else if (completion == ExecutionLiveness::Completion::Returned) {
            // THE liveness rule (#901). The interpreter says it completed a
            // run; the step counter says nothing was stepped. A compiler
            // that executed nothing produces exactly "exit 0, no output" —
            // the shape most of the behavioural corpus asserts.
            r.outcome = r.entered_main ? Outcome::GuestReturned
                                       : Outcome::DidNotRun;
        } else if (job.page->had_errors) {
            r.outcome = Outcome::Rejected;
        } else {
            r.outcome = Outcome::NoExecution;
        }
    }

    // Self-test hook, and the ONLY reason it exists: a HEALTHY compiler can
    // never produce the `DidNotRun` observation, so `run-harness-selftest.sh`
    // would have no way to pin the liveness rule against rotting away.
    // Forcing the observation here tests the part that can actually rot —
    // the classification and the reporting. The switch deliberately lives
    // in the harness and NOT in cpplet: a "do not execute the program"
    // flag inside the compiler would be the exact failure this whole
    // mechanism exists to catch, one leaked environment variable away.
    if (const char* sim = std::getenv("CPPLET_TEST_SIMULATE_DEAD_RUN")) {
        if (job.spec.input.filename().string() == sim
            && r.outcome == Outcome::GuestReturned) {
            r.outcome = Outcome::DidNotRun;
            r.entered_main = false;
        }
    }

    munmap(job.page, sizeof(Verdict));
    job.page = nullptr;
    job.finished = true;
}

// Run every spec, at most `jobs` at a time. Results land in `out` at the
// spec's own index, so reporting order is the discovery order regardless
// of who finished first.
void run_all(const std::vector<TestSpec>& specs, int jobs, int timeout_seconds,
             std::vector<RunResult>& out, bool progress) {
    out.assign(specs.size(), RunResult{});
    std::vector<std::unique_ptr<Job>> active;
    std::size_t next = 0, done = 0;

    while (done < specs.size()) {
        while (static_cast<int>(active.size()) < jobs && next < specs.size()) {
            if (specs[next].do_not_run) {   // graded from its files alone
                out[next++] = RunResult{};
                ++done;
                continue;
            }
            auto job = std::make_unique<Job>();
            job->spec = specs[next];
            job->index = next++;
            start_job(*job, timeout_seconds);
            active.push_back(std::move(job));
        }
        if (active.empty()) break;

        std::vector<struct pollfd> pfds;
        std::vector<std::size_t> owners;
        auto soonest = clock_type::now() + std::chrono::hours(1);
        for (std::size_t i = 0; i < active.size(); ++i) {
            if (active[i]->fd >= 0) {
                pfds.push_back({active[i]->fd, POLLIN, 0});
                owners.push_back(i);
            }
            soonest = std::min(soonest, active[i]->deadline);
        }

        const auto now = clock_type::now();
        int wait_ms = 0;
        if (soonest > now)
            wait_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    soonest - now).count()) + 1;
        if (!pfds.empty()) {
            const int pr = poll(pfds.data(), pfds.size(),
                                wait_ms > 0 ? wait_ms : 0);
            if (pr < 0 && errno != EINTR) die("poll failed");
            if (pr > 0) {
                for (std::size_t k = 0; k < pfds.size(); ++k) {
                    if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR)))
                        continue;
                    Job& job = *active[owners[k]];
                    char buf[8192];
                    const ssize_t n = read(job.fd, buf, sizeof(buf));
                    if (n > 0) {
                        job.result.output.append(buf,
                                                 static_cast<std::size_t>(n));
                    } else if (n == 0) {
                        close(job.fd);   // EOF — the child is done writing
                        job.fd = -1;
                    } else if (errno != EINTR && errno != EAGAIN) {
                        close(job.fd);
                        job.fd = -1;
                    }
                }
            }
        }

        const auto after = clock_type::now();
        for (auto& job : active) {
            if (job->finished) continue;
            if (after >= job->deadline) job->timed_out = true;
            if (job->fd < 0 || job->timed_out) finish_job(*job);
        }

        for (auto it = active.begin(); it != active.end();) {
            if ((*it)->finished) {
                out[(*it)->index] = std::move((*it)->result);
                ++done;
                if (progress) {
                    std::fprintf(stderr, "\r  %zu/%zu", done, specs.size());
                    std::fflush(stderr);
                }
                it = active.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (progress) std::fprintf(stderr, "\r                    \r");
}

// ---------------------------------------------------------------------------
// Verdict reporting
// ---------------------------------------------------------------------------

void print_diff(const std::string& expected, const std::string& actual,
                std::ostream& out) {
    // Deliberately not a full diff algorithm: the harness prints the first
    // differing line, which is what a failing golden needs to be actionable.
    std::istringstream e(expected), a(actual);
    std::string el, al;
    std::size_t line = 1;
    while (true) {
        const bool he = static_cast<bool>(std::getline(e, el));
        const bool ha = static_cast<bool>(std::getline(a, al));
        if (!he && !ha) return;
        if (he != ha || el != al) {
            out << "  first difference at line " << line << ":\n";
            out << "    expected: " << (he ? el : "<end of file>") << '\n';
            out << "    actual:   " << (ha ? al : "<end of file>") << '\n';
            return;
        }
        ++line;
    }
}

enum class Grade { Pass, Fail, Skip, Unsupported, KnownDifference };

// Did both backends end the program at the same point of its output? The
// golden has the interpreter's words ("cpplet: cps-interp: …" and a
// backtrace), the generated program its own.
bool trap_agrees(const std::string& golden, const std::string& output) {
    const std::string mark = "cpplet: cps-interp: ";
    std::size_t at = golden.rfind(mark, 0) == 0 ? 0 : golden.find("\n" + mark);
    if (at == std::string::npos) return false;
    if (at != 0) ++at;
    const std::string own = "cpplet: ";
    return output.compare(0, at, golden, 0, at) == 0 && output.compare(at, own.size(), own) == 0
        && output.find("the generated program was ended by signal", at) == std::string::npos
        && output.find("cannot start the generated program", at) == std::string::npos;
}

// Grade one finished test and write the human-facing detail into `out`.
// Did the run ENTER main? The interpreter's `entered_main` latch, read
// after global initialisation (a trap or a hang in a static initializer,
// or constant evaluation of a rejected program, is not a run). The bash
// runners read the SAME latch as the `[enter-main]` line the runtime host
// writes to its liveness channel, CPPLET_LIVENESS_FD (#2560;
// tests/lib/target.sh `run_entered_main`).
bool program_entered_main(const RunResult& r) {
    return (r.outcome == Outcome::GuestReturned || r.outcome == Outcome::Trapped)
        && r.entered_main;
}

Grade grade(const TestSpec& spec, const RunResult& r, int timeout_seconds,
            std::ostream& out) {
    const fs::path expected_path = graded_file(spec, ".expected");
    const fs::path exit_path = graded_file(spec, ".exit");
    const std::string rel = spec.input.string();

    if (!spec.spec_error.empty()) {
        out << "FAIL " << rel << '\n';
        out << "  " << spec.spec_error << " — the harness does not know how"
               " to run it, so it asserts nothing (#293).\n";
        return Grade::Fail;
    }
    // A broken per-target override FAILs the test on every run, whatever
    // the target: a stale one would otherwise sit unnoticed until the day
    // the default golden moves without it.
    {
        const std::vector<std::string> problems = override_problems(spec);
        if (!problems.empty()) {
            out << "FAIL " << rel << '\n';
            for (const auto& p : problems) out << "  " << p << '\n';
            return Grade::Fail;
        }
    }
    if (r.outcome == Outcome::Timeout) {
        out << "FAIL " << rel << " (TIMEOUT after " << timeout_seconds
            << "s)\n";
        return Grade::Fail;
    }
    if (r.outcome == Outcome::NoRecord && !spec.needs_spawn) {
        out << "FAIL " << rel << '\n';
        out << "  the child died without writing a verdict";
        if (r.signal) out << " (signal " << r.signal << ")";
        out << " — this is a crash in cpplet, not a test failure\n";
        if (!r.output.empty()) out << r.output;
        return Grade::Fail;
    }

    std::ostringstream detail;
    bool fail = false;

    if (spec.is_dump) {
        // A missing golden asserts nothing, so it is a FAIL, never a quiet
        // pass (#294).
        if (!file_exists(expected_path)) {
            out << "FAIL " << rel << '\n';
            out << "  no golden: " << expected_path.string()
                << " is missing, so this dump test\n";
            out << "  asserts nothing — create it with --bless and READ the"
                   " diff.\n";
            return Grade::Fail;
        }
        const std::string expected = read_file(expected_path);
        if (expected != r.output) {
            detail << "  golden mismatch\n";
            print_diff(expected, r.output, detail);
            fail = true;
        }
        if (r.exit_code != 0)
            detail << "  note: cpplet exited " << r.exit_code << '\n';
    } else {
        int expected_exit = 0;
        if (file_exists(exit_path))
            expected_exit = parse_exit(read_file(exit_path));

        if (file_exists(expected_path)) {
            const std::string expected = read_file(expected_path);
            if (expected != r.output) {
                detail << "  golden mismatch\n";
                print_diff(expected, r.output, detail);
                fail = true;
            }
        } else if (!r.output.empty()) {
            detail << "  unexpected output (expected empty):\n";
            std::istringstream in(r.output);
            std::string line;
            while (std::getline(in, line)) detail << "    " << line << '\n';
            fail = true;
        }
        if (r.exit_code != expected_exit) {
            detail << "  exit: expected " << expected_exit << ", got "
                   << r.exit_code << '\n';
            fail = true;
        }
    }

    if (g_native && spec.takes_backend) {
        const std::string path = spec.input.lexically_normal().generic_string();
        if (r.output.find("the code generator does not support ") != std::string::npos) {
            out << "TODO " << rel << "  " << r.output.substr(0, r.output.find('\n')) << '\n';
            return Grade::Unsupported;
        }
        // A trap is worded by whoever traps: the interpreter's diagnosis is
        // matched by a program that ended itself, not by a signal.
        if (fail && r.outcome == Outcome::Trapped && file_exists(expected_path)
            && file_exists(exit_path) && r.exit_code == parse_exit(read_file(exit_path))
            && trap_agrees(read_file(expected_path), r.output)) {
            fail = false;
        }
        const auto known = backend_list().differs.find(path);
        if (known != backend_list().differs.end()
            && (fail || backend_list().by_chance.count(path) != 0) && r.outcome != Outcome::DidNotRun) {
            out << "DIFF " << rel << "  " << known->second << '\n';
            return Grade::KnownDifference;
        }
        // (another target may not have what makes it differ: padding, say)
        if (known != backend_list().differs.end()
            && (g_target.empty() || backend_list().this_target.count(path) != 0)) {
            detail << "  " << backend_file() << " lists this test as one that differs, and it agrees:"
                      " remove the line\n";
            fail = true;
        }
    }

    // The liveness rule outranks the golden. A test can only "pass" by
    // matching output and exit — both of which a compiler that ran nothing
    // reproduces exactly — so this is the check that has to be able to
    // overrule a green golden, not the other way round.
    if (r.outcome == Outcome::DidNotRun) {
        detail << "  liveness: the interpreter reported a completed run"
                  " having executed NOTHING\n";
        detail << "  (entered_main=false, transitions=" << r.transitions
               << " — all of them global initialisation). Whatever the\n";
        detail << "  golden says, this asserts nothing about execution."
                  " See #901.\n";
        fail = true;
    }

    if (!fail) {
        out << "PASS " << rel;
        if (r.outcome == Outcome::GuestReturned)
            out << "  [ran, " << r.transitions << " steps]";
        if (graded_by_override(spec)) out << "  [" << g_target << " override]";
        out << '\n';
        return Grade::Pass;
    }
    out << "FAIL " << rel << "  [" << outcome_label(r.outcome) << "]\n";
    out << detail.str();
    return Grade::Fail;
}

int bless(const TestSpec& spec, const RunResult& r) {
    fs::path expected_path =
        fs::path(spec.input).replace_extension(".expected");
    fs::path exit_path = fs::path(spec.input).replace_extension(".exit");
    // Under a target the kind takes, bless writes the OVERRIDES, and only
    // where the run differs from the default — an identical override is
    // stale by definition, so one the run matches is removed instead.
    const bool per_target = !g_target.empty() && spec.takes_target;
    const fs::path def_expected = expected_path, def_exit = exit_path;
    if (per_target) {
        expected_path = fs::path(spec.input).replace_extension("." + g_target + ".expected");
        exit_path = fs::path(spec.input).replace_extension("." + g_target + ".exit");
    }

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

    if (per_target) {
        const std::string def_out = file_exists(def_expected) ? read_file(def_expected) : "";
        if (r.output == def_out) {
            if (file_exists(expected_path)) {
                fs::remove(expected_path);
                std::cout << "removed " << expected_path.string() << " (matches the default)\n";
            } else {
                std::cout << "output matches the default golden — no " << g_target
                          << " override\n";
            }
        } else {
            std::ofstream(expected_path, std::ios::binary) << r.output;
            std::cout << "blessed " << expected_path.string() << '\n';
        }
        if (!spec.is_dump) {
            const int d = file_exists(def_exit) ? parse_exit(read_file(def_exit)) : 0;
            if (r.exit_code == d) {
                if (file_exists(exit_path)) {
                    fs::remove(exit_path);
                    std::cout << "removed " << exit_path.string() << " (matches the default)\n";
                }
            } else {
                std::ofstream(exit_path) << r.exit_code << '\n';
                std::cout << "blessed " << exit_path.string() << " = " << r.exit_code << '\n';
            }
        }
        return 0;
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

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

// `.skip` is the ONE sanctioned way for a test not to run, and its first
// line names the blocking issue. Reported apart from passes, never as one.
// N7 — under a target the kind takes, `<name>.<triple>.skip` skips the
// test for that target only (same rule: its first line names the blocking
// issue); it never touches a default run.
bool skipped(const TestSpec& spec, std::string& reason) {
    fs::path skip_path = fs::path(spec.input).replace_extension(".skip");
    std::string prefix;
    if (!file_exists(skip_path)) {
        if (g_target.empty() || !spec.takes_target) return false;
        skip_path = fs::path(spec.input).replace_extension("." + g_target + ".skip");
        if (!file_exists(skip_path)) return false;
        prefix = "[" + g_target + "] ";
    }
    reason = read_file(skip_path);
    const auto nl = reason.find('\n');
    if (nl != std::string::npos) reason.resize(nl);
    reason = prefix + reason;
    return true;
}

// A directory holding `.in` files directly is one test kind; otherwise
// every subdirectory is a kind. Both forms are accepted so a sweep can be
// scoped to `tests/unit` or to one kind.
// The entries of one directory, every one of them CHECKED: a `<name>.in`
// that is not a readable regular file (a dangling symlink, a symlink to
// itself, a directory) and a directory symlink that points back at the
// directory being walked or an ancestor of it (`self -> .`, `up -> ..`)
// FAIL the whole run, as the bash runners' `test_tree_problems` does —
// a test the walk cannot read must never just vanish from the count.
// Any filesystem error does the same instead of aborting the harness.
std::vector<fs::directory_entry> checked_entries(const fs::path& dir) {
    std::vector<fs::directory_entry> out;
    std::error_code ec;
    fs::directory_iterator it(dir, ec), end;
    for (; !ec && it != end; it.increment(ec)) out.push_back(*it);
    if (ec) die("FAIL: cannot read " + dir.string() + " (" + ec.message() + ")");
    const fs::path here = fs::weakly_canonical(dir, ec);
    for (const auto& e : out) {
        const fs::path& p = e.path();
        std::error_code ec2;
        if (p.extension() == ".in") {
            const bool reg = fs::is_regular_file(p, ec2);
            if (ec2 || !reg || !std::ifstream(p))
                die("FAIL: " + p.string() + " is not a readable test file ("
                    + (ec2 ? ec2.message()
                           : std::string("a dangling symlink, or not a regular file"))
                    + ")");
        }
        if (fs::is_symlink(p, ec2) && fs::is_directory(p, ec2)) {
            const fs::path target = fs::canonical(p, ec2);
            if (ec2) die("FAIL: cannot resolve " + p.string() + " (" + ec2.message() + ")");
            for (fs::path a = here; !a.empty(); a = a.parent_path()) {
                if (a == target)
                    die("FAIL: " + p.string() + " is a directory symlink loop (it"
                        " points at " + target.string() + ", which contains it)");
                if (a == a.parent_path()) break;
            }
        }
    }
    return out;
}

std::vector<fs::path> discover(const fs::path& root) {
    std::vector<fs::path> found;
    std::error_code ec;
    if (!fs::is_directory(root, ec)) die("not a directory: " + root.string());

    bool has_direct = false;
    const std::vector<fs::directory_entry> top = checked_entries(root);
    for (const auto& f : top) {
        if (f.path().extension() == ".in") {
            has_direct = true;
            found.push_back(f.path());
        }
    }
    std::vector<fs::path> nested;
    for (const auto& dir : top) {
        std::error_code ec2;
        if (!fs::is_directory(dir.path(), ec2)) continue;
        for (const auto& f : checked_entries(dir.path()))
            if (f.path().extension() == ".in") nested.push_back(f.path());
    }
    // Tests directly in the root AND in its subdirectories is neither
    // layout: running one half would hide the other (a PASSing stray beside
    // a FAILing directory read green). The bash runners refuse it too.
    if (has_direct && !nested.empty())
        die("FAIL: " + root.string() + " holds tests directly AND in"
            " subdirectories — a suite root holds kind directories, a kind"
            " directory holds <name>.in; move the stray " + found.front().string());
    if (!has_direct) found = std::move(nested);
    std::sort(found.begin(), found.end());
    return found;
}

int default_jobs() {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 4;
}

}  // namespace

// An explicit test list (`--list <file>`, #981): one path per line, `#`
// comments and blank lines ignored. This is what tools/affected-tests.py
// --run hands over -- a coverage-selected subset is neither a directory nor
// a single test, and re-running the whole suite to reach it would defeat
// the point. Semantics are suite mode's: progress, discovery-order report,
// per-verdict counts.
std::vector<fs::path> read_list(const fs::path& file) {
    std::ifstream in(file);
    if (!in) die("cannot read list file: " + file.string());
    std::vector<fs::path> found;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (!fs::exists(line)) die("no such test in --list: " + line);
        found.push_back(line);
    }
    std::sort(found.begin(), found.end());
    return found;
}

int main(int argc, char** argv) {
    std::string query;
    std::string suite_dir;
    std::string list_file;
    bool do_bless = false, do_cmd = false, do_force = false;
    // Self-test probe: run ONE test and print `entered_main=1|0` — the
    // liveness fact the bless refusal reads, so run-harness-selftest.sh
    // pins it against the bash runners' `run_entered_main`.
    bool do_entered_main = false;
    int jobs = 0;
    std::string target_spelled;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--bless") do_bless = true;
        else if (a == "--cmd") do_cmd = true;
        else if (a == "--force") do_force = true;
        else if (a == "--entered-main") do_entered_main = true;
        else if (a == "--suite" && i + 1 < argc) suite_dir = argv[++i];
        else if (a.rfind("--suite=", 0) == 0) suite_dir = a.substr(8);
        else if (a == "--list" && i + 1 < argc) list_file = argv[++i];
        else if (a.rfind("--list=", 0) == 0) list_file = a.substr(7);
        else if (a.rfind("--target=", 0) == 0) target_spelled = a.substr(9);
        else if (a == "--backend=c") g_native = true;
        else if (a == "--backend=interp") g_native = false;
        else if (a == "-j" && i + 1 < argc) jobs = std::atoi(argv[++i]);
        else if (a.rfind("-j", 0) == 0 && a.size() > 2) jobs = std::atoi(a.c_str() + 2);
        else if (a[0] == '-') die("unknown option " + a);
        else if (query.empty()) query = a;
        else die("unexpected argument " + a);
    }

    if (!suite_dir.empty() && !list_file.empty())
        die("--suite and --list are alternatives, not a pair");
    // A bare test name alongside --suite/--list used to be parsed into
    // `query` and then silently ignored, so `--list f x` ran f and never
    // said x had been dropped. Refuse instead: a test the caller believes
    // ran and did not is the whole failure mode this harness exists for.
    if (!query.empty() && !suite_dir.empty())
        die("--suite runs a directory; drop the extra argument '" + query + "'");
    if (!query.empty() && !list_file.empty())
        die("--list runs the tests named in the file; drop the extra argument '"
            + query + "'");

    if (query.empty() && suite_dir.empty() && list_file.empty()) {
        std::cerr <<
            "usage: cpplet-test <test> [--bless|--cmd]\n"
            "       cpplet-test --suite <dir> [-j N]\n"
            "       cpplet-test --list <file> [-j N]\n"
            "\n"
            "Runs cpplet tests in forked children, taking each verdict from\n"
            "interpreter state rather than from a process exit code (#906/#907;\n"
            "design in #901). <test> is a path to a .in file or a bare name;\n"
            "<dir> is a suite root (tests/unit) or one kind (tests/std/vector).\n"
            "\n"
            "  --list F  run the tests named in F (one path per line)\n"
            "  --target=T  run for target T (its <name>.<T>.expected/.exit\n"
            "            overrides; not the driver/build/rule_probe kinds)\n"
            "  --backend=c  run the behavioural tests as generated C, against the\n"
            "            same goldens (differences: tests/backend-c.txt); a suite\n"
            "            leaves the other kinds out\n"
            "  --bless   overwrite .expected/.exit from the actual run\n"
            "  --force   run a parked test (`.skip`, or the target's\n"
            "            `<name>.<T>.skip`) anyway (CPPLET_FORCE=1 does the same)\n"
            "  --cmd     print the command the test would run\n"
            "  -j N      concurrent tests (default: online CPUs)\n"
            "\n"
            "Timeout: 20s single / 60s suite; override with TIMEOUT=N.\n";
        return 2;
    }

    if (g_native) {
        // For the generated programs (tests/lib/backend.sh does the same):
        // memory from the allocator starts as garbage, and a test may leak.
        ::setenv("MALLOC_PERTURB_", "165", 0);
        ::setenv("ASAN_OPTIONS", "detect_leaks=0", 0);
    }
    g_default_triple = target::default_target().info.triple;
    if (!target_spelled.empty()) {
        const target::Target* t = target::lookup(target_spelled);
        if (!t) die("--target=" + target_spelled + ": cpplet knows no such target");
        g_target = t->info.triple;
        // The default target is a default run: its files are the default
        // ones (an override naming it is refused as broken), and `--bless`
        // writes them — tests/lib/target.sh does the same.
        if (g_target == g_default_triple) g_target.clear();
    }
    if (const char* f = std::getenv("CPPLET_FORCE")) {
        const std::string fv = f;
        if (fv == "1") do_force = true;
        else if (fv != "0" && !fv.empty()) die("CPPLET_FORCE=" + fv + ": 0 or 1");
    }

    if (g_native && do_bless) die("--bless takes the interpreter's run: a golden is not written for --backend=c");

    const bool suite_mode = !suite_dir.empty() || !list_file.empty();
    if (suite_mode && (do_bless || do_cmd || do_force || do_entered_main))
        die("--bless, --cmd, --force and --entered-main take a single test, not --suite/--list");

    int timeout_seconds = suite_mode ? 60 : 20;
    if (const char* t = std::getenv("TIMEOUT")) {
        const int v = std::atoi(t);
        if (v > 0) timeout_seconds = v;
    }
    if (jobs <= 0) jobs = suite_mode ? default_jobs() : 1;

    // ---- single test -------------------------------------------------------
    if (!suite_mode) {
        const fs::path input = resolve_test(query);
        const TestSpec spec = build_spec(input);
        if (!spec.spec_error.empty()) {
            // A verdict, as in a suite (an unmapped kind is the #293 shape;
            // a parked test there FAILs too: the kind is checked first).
            if (do_cmd) die(spec.spec_error + " for " + input.string());
            return grade(spec, RunResult{}, timeout_seconds, std::cout)
                           == Grade::Pass ? 0 : 1;
        }
        std::string reason;
        if (!do_force && skipped(spec, reason)) {
            const std::vector<std::string> problems = override_problems(spec);
            if (!problems.empty()) {
                std::cout << "FAIL " << input.string() << '\n';
                for (const auto& pr : problems) std::cout << "  " << pr << '\n';
                return 1;
            }
            std::cout << "SKIP " << input.string() << "  " << reason << '\n';
            return 0;
        }

        if (do_cmd) {
            for (std::size_t i = 0; i < spec.argv.size(); ++i)
                std::cout << (i ? " " : "") << spec.argv[i];
            std::cout << '\n';
            return 0;
        }

        std::vector<RunResult> results;
        run_all({spec}, 1, timeout_seconds, results, /*progress=*/false);
        if (do_entered_main) {
            std::cout << "entered_main=" << (program_entered_main(results[0]) ? 1 : 0)
                      << '\n';
            return 0;
        }
        // N3 — a per-target bless must not enshrine a run that executed
        // nothing: a behavioural run for the target that did not enter
        // main while the default run does would bless a PASS with no
        // "ran" claim (a target-only rejection, a static initializer that
        // traps for this target only).
        if (do_bless && !g_target.empty() && spec.takes_target && !spec.is_dump) {
            // An override is written or removed against the DEFAULT exit
            // code; a malformed one leaves nothing to compare with.
            const fs::path def_exit = fs::path(input).replace_extension(".exit");
            if (file_exists(def_exit) && parse_exit(read_file(def_exit)) < 0) {
                std::cerr << "cpplet-test: refusing to bless for " << g_target
                          << " — the default " << def_exit.string()
                          << " is malformed (an exit status is decimal digits"
                             " alone, 0..255); fix it first.\n";
                return 2;
            }
            const RunResult& tr = results[0];
            // Executed = main was ENTERED (`program_entered_main`, the
            // rule run-one.sh reads as `[enter-main]`).
            auto entered = [](const RunResult& r) { return program_entered_main(r); };
            if (!entered(tr)) {
                const std::string saved = g_target;
                g_target.clear();
                const TestSpec def_spec = build_spec(input);
                g_target = saved;
                std::vector<RunResult> def;
                run_all({def_spec}, 1, timeout_seconds, def, /*progress=*/false);
                if (entered(def[0])) {
                    std::cerr << "cpplet-test: refusing to bless for " << g_target
                              << " — the default run enters main and this run did"
                                 " not (" << outcome_label(tr.outcome)
                              << "): an override would pin a run that executed"
                                 " nothing.\n";
                    return 2;
                }
            }
        }
        if (do_bless) return bless(spec, results[0]);
        return grade(spec, results[0], timeout_seconds, std::cout)
                       == Grade::Pass ? 0 : 1;
    }

    // ---- suite -------------------------------------------------------------
    const std::vector<fs::path> inputs =
        list_file.empty() ? discover(suite_dir) : read_list(list_file);
    if (inputs.empty())
        die(list_file.empty() ? "no .in files under " + suite_dir
                              : "no tests listed in " + list_file);

    std::vector<TestSpec> specs;
    std::vector<fs::path> skipped_tests;
    std::vector<std::string> skip_reasons;
    for (const auto& in : inputs) {
        TestSpec spec = build_spec(in);
        if (g_native && spec.spec_error.empty() && !spec.takes_backend) continue;
        std::string reason;
        if (spec.spec_error.empty() && skipped(spec, reason)) {
            if (!override_problems(spec).empty()) {
                // Graded FAIL in place (grade() reports the problems), not run.
                spec.do_not_run = true;
                specs.push_back(std::move(spec));
                continue;
            }
            skipped_tests.push_back(in);
            skip_reasons.push_back(reason);
            continue;
        }
        specs.push_back(std::move(spec));
    }

    std::vector<RunResult> results;
    run_all(specs, jobs, timeout_seconds, results, /*progress=*/true);

    // Printed in DISCOVERY order, not completion order, so two runs of the
    // same corpus are diffable against each other and against the bash
    // runner's output.
    std::size_t passed = 0, failed = 0, overridden = 0, unsupported = 0, differing = 0;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        std::ostringstream line;
        const Grade g = grade(specs[i], results[i], timeout_seconds, line);
        ++(g == Grade::Pass ? passed : g == Grade::Unsupported ? unsupported
           : g == Grade::KnownDifference ? differing : failed);
        const std::string text = line.str();
        if (g == Grade::Pass && text.find(" override]") != std::string::npos)
            ++overridden;
        std::cout << text;
    }

    for (std::size_t i = 0; i < skipped_tests.size(); ++i)
        std::cout << "SKIP " << skipped_tests[i].string() << "  "
                  << skip_reasons[i] << '\n';

    std::cout << "\npassed: " << passed << ", failed: " << failed
              << ", skipped: " << skipped_tests.size() << '\n';
    if (!g_target.empty())
        std::cout << "target " << g_target << ": " << overridden
                  << " passed against a per-target override\n";
    if (g_native) {
        std::cout << "backend c: " << unsupported << " not supported yet, " << differing
                  << " known differences (" << backend_file() << ")\n";
        const auto& pins = backend_list().least_passed;
        const auto pin = pins.find(fs::path(suite_dir).lexically_normal().generic_string());
        if (pin != pins.end() && passed < pin->second) {
            std::cout << "FAIL: " << passed << " tests pass, " << backend_file() << " pins "
                      << pin->second << ": a test that passed no longer does\n";
            return 1;
        }
        if (specs.empty()) die("no behavioural test here");
    }
    return failed ? 1 : 0;
}
