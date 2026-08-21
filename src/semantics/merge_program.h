#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "parser/ast.h"

class Diagnostics;

namespace semantics {

// #711 — the `--program` link step's cross-TU entity dedup. A header
// included by two TUs textually lands in both parse trees, so a shared
// class / inline function / template definition would otherwise read as
// a false ODR error (or a silent double). The merge contract
// (docs/build-system.md, "Multi-TU model"):
//
//   - a later TU's DEFINITION whose identity key matches one already
//     merged from a PREVIOUS TU is dropped when the two subtrees are
//     token-identical, and diagnosed (`redefinition of 'name'`, at the
//     later definition) then dropped when they differ;
//   - declarations (non-defining) never conflict and are never touched;
//   - TU-local entities (`static`, anonymous-namespace contents) never
//     participate — each TU keeps its own;
//   - named namespaces merge recursively: their MEMBERS are the
//     entities, the namespace node itself never conflicts;
//   - anything the classifier does not recognise passes through
//     untouched, appended in argv order exactly as before.
//
// Duplicates WITHIN one TU are deliberately not judged here — a TU's
// entities only start matching against the merged set once that TU's
// walk is over, so single-TU semantics (validate_redefinitions et al.)
// stay byte-identical.
class ProgramMerger {
public:
    explicit ProgramMerger(Diagnostics& diag) : diag_(diag) {}

    // Register the first TU's entities. Its tree is not modified.
    void seed(Node& first_root);

    // Dedup `tu_root`'s entities against every previous TU, then append
    // the surviving top-level children to `program_root`. `tu_path` is
    // the TU's input path; under `--diag-paths` (#481) the ODR
    // redefinition diagnostic carries it, so a multi-TU error names
    // WHICH TU redefined.
    void merge_into(Node& program_root, Node& tu_root,
                    std::string_view tu_path);

private:
    enum class Mode { Seed, Dedup };
    void walk_scope(Node& scope, const std::string& path, Mode mode);
    void flush_pending();

    Diagnostics& diag_;
    // Bucket A — keyed definitions (functions, classes, variables,
    // template-wrapped forms): identity key -> every subtree spelling a
    // previous TU registered under it. One TU can legitimately hold
    // SEVERAL differing definitions of one key — partial specializations
    // of one template share a key (std/'s function_ref specs, say) —
    // and single-TU semantics tolerate that, so the merge must too: a
    // later TU's copy is dropped when it matches ANY registered spelling
    // and diagnosed only when it matches none. (Before #799 std/ itself
    // supplied a non-specialization example, `unwrap_ref_decay` defined
    // differently in <type_traits> and <functional>; that one was a real
    // ODR violation and now has a single home.)
    std::unordered_map<std::string, std::vector<std::string>> defs_;
    // Bucket B — identical-only dedup (enums, aliases, typedefs,
    // concepts, whose decl-vs-def split the parse tree can't pin): the
    // key IS the full spelling, so a differing sibling never collides.
    std::unordered_set<std::string> opaque_;
    // The current TU's own registrations, applied after its walk so a
    // TU never dedups against itself.
    std::vector<std::pair<std::string, std::string>> pending_defs_;
    std::vector<std::string> pending_opaque_;
    // The merging TU's input path for diagnostic locations — set per
    // `merge_into` call, and only when the sink has `--diag-paths` on
    // (an empty file keeps the pinned `<unknown>` rendering).
    std::string tu_file_;
};

}  // namespace semantics
