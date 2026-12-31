#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "parser/ast.h"
#include "semantics/scope.h"

class Diagnostics;

namespace semantics {

// #711 — the `--program` link step's cross-TU entity dedup. A header
// included by two TUs textually lands in both parse trees, so a shared
// class / inline function / template definition would otherwise read as
// a false ODR error (or a silent double). The merge contract
// (docs/build-system.md, "Multi-TU model"):
//
//   - a later TU's DEFINITION whose identity key was already contributed
//     by a PREVIOUS TU is dropped from the merged tree;
//   - a key whose participating TUs do NOT all spell the same SET of
//     definitions is one `redefinition of 'name'` diagnostic — once for
//     the key, whatever the argv order (#800);
//   - declarations (non-defining) never conflict and are never touched;
//   - TU-local entities (`static`, anonymous-namespace contents) never
//     participate — each TU keeps its own;
//   - named namespaces merge recursively: their MEMBERS are the
//     entities, the namespace node itself never conflicts;
//   - anything the classifier does not recognise passes through
//     untouched, appended in argv order exactly as before.
//
// Duplicates WITHIN one TU are deliberately not judged here — a single
// TU is one "participant" contributing a SET of spellings, so a TU that
// holds two differing definitions of one key is not itself a conflict
// (single-TU semantics, `validate_redefinitions` et al., stay
// byte-identical and keep owning that case).
//
// Use is three-phase (#800), STREAMED per TU since mem3: TUs are
// `observe`d in argv order, each non-first TU is `merge_into` the first
// TU's tree right after its own `observe` (so its tree can be freed
// before the next TU is parsed), and `diagnose_conflicts` judges the
// whole picture ONCE, after the last TU. The interleaving is exact: a
// merge drops an entity when its key's FIRST observing TU is earlier,
// and that first TU is already fixed once TUs 0..i are observed; the
// verdict reads only the records (`defs_`), never a tree. What must not
// happen is judging while merging — that is what used to make the
// verdict depend on argv order.
class ProgramMerger {
public:
    explicit ProgramMerger(Diagnostics& diag) : diag_(diag) {}

    // Phase 1 — register one TU's entities. Call once per TU, in argv
    // order, before that TU's own `merge_into`. Reads only this TU's
    // tree, and does not modify it.
    // `tu_path` is the TU's input path; under `--diag-paths` (#481) the
    // ODR diagnostic carries it, so a multi-TU error names WHICH TU.
    void observe(Node& tu_root, std::string_view tu_path);

    // Phase 2 — one diagnostic per conflicting key, in (TU, line,
    // column) order. Call after the last `observe`; reads only the
    // records, so the TU trees may already be merged and freed.
    void diagnose_conflicts();

    // Phase 3 — drop the entities an EARLIER TU already contributed,
    // then append the surviving top-level children to `program_root`.
    // Call once per non-first TU, in the same order they were observed,
    // after that TU's `observe` (TU 0's tree IS `program_root` and is
    // never merged into itself). Every surviving child is MOVED into
    // `program_root` and the dropped ones are freed here, so `tu_root`
    // is left an empty Root the caller may release.
    void merge_into(Node& program_root, Node& tu_root);

    // #1779 / #1759 — what the drops erased: a definition dropped from
    // TU k because an earlier TU holds its key is STILL declared by TU k,
    // and name lookup from TU k must find the kept copy
    // (SymbolTable::begin_tu_name_tracking). Two records, because a
    // Declaration can come from the kept node itself or from a node a
    // pre-scope pass wrapped around it:
    //   - `shared_nodes`: the kept node and its declaring descendants
    //     (wrappers, declarator, enumerators — not bodies) of every key
    //     some later TU dropped, each mapped to the TUs whose copy was
    //     dropped; a name registered from one of them is declared by the
    //     kept node's TU and by those TUs — and by no other TU;
    //   - `dropped_names`: `<namespace path>::<name>` -> the dropped
    //     TUs' `tu_index` values (1-based, as `stamp_tu_index` writes).
    // Both are complete after the last `merge_into`; the caller moves
    // them out.
    SharedNodeTus shared_nodes;
    std::unordered_map<std::string, std::vector<std::uint32_t>> dropped_names;

private:
    enum class Mode { Observe, Merge };
    void note_drop(const Node* kept, const std::string& path,
                   std::string_view name);
    void walk_scope(Node& scope, const std::string& path, Mode mode);
    // #2879 — the namespace-scope type names THIS TU declared so far,
    // `<namespace path><name>` -> the `ast_helpers::linkage_cv_bits` of
    // the alias the name declares, 0 for any other declaration of it
    // (which hides an outer alias of the name). Reset per TU.
    unsigned alias_cv_at(const std::string& path, std::string_view name) const;
    std::unordered_map<std::string, unsigned> tu_type_names_;
    // Is `name` written in what the running merge has kept of this unit? `unread_` was not looked through yet.
    bool used_before(std::string_view name);
    std::vector<const Node*> unread_;
    std::unordered_set<std::string_view> used_names_;
    bool tu_saw_using_directive_ = false;

    // One observation of a keyed definition: which TU held it, which of
    // the key's distinct spellings it was, and where to point a
    // diagnostic. Deliberately POD-sized — there is one of these per
    // top-level definition per TU.
    struct Occurrence {
        std::uint32_t tu = 0;
        std::uint32_t spelling = 0;  // index into KeyRecord::spellings
        std::uint32_t line = 0;
        std::uint32_t column = 0;
    };
    // Bucket A — keyed definitions (functions, classes, variables,
    // template-wrapped forms). The distinct full-subtree spellings seen
    // under this key across ALL TUs, plus every occurrence in TU order.
    // Header-shared entities spell identically in every TU, so
    // `spellings` normally holds exactly one string however many TUs
    // include the header — that is what keeps the table one TU wide.
    // One TU can legitimately contribute SEVERAL spellings for one key
    // (partial specializations of one template share a key — std/'s
    // function_ref specs, say); the verdict compares per-TU SETS, so
    // that is not by itself a conflict.
    struct KeyRecord {
        std::vector<std::string> spellings;   // distinct, first-seen order
        std::vector<Occurrence> occurrences;  // TU-ascending
        std::string name;                     // for the diagnostic
        const Node* first_node = nullptr;     // the kept definition
    };
    std::unordered_map<std::string, KeyRecord> defs_;
    // Bucket B — identical-only dedup (enums, aliases, typedefs,
    // concepts, whose decl-vs-def split the parse tree can't pin): the
    // key IS the full spelling, so a differing sibling never collides
    // and nothing here ever diagnoses. Value = first observing TU.
    struct OpaqueRec {
        std::uint32_t tu = 0;
        const Node* first_node = nullptr;  // the kept declaration
    };
    std::unordered_map<std::string, OpaqueRec> opaque_;
    // D7 (C-5, docs/design/consolidation/dups.md item 7) — aliases and
    // typedefs left bucket B's spelling key: two TUs spelling the SAME
    // type differently (`using P = Cell*;` vs `using P = ::Cell *;`)
    // keyed differently and BOTH survived the merge, leaving the
    // within-TU #1024 dedup to clean up what it could and an ambiguous
    // name where it could not. They now key on scope+NAME and dedup on
    // the ONE structural predicate `alias_decls_equivalent`
    // (deduce.h) — the same one scope_builder's #1024 check uses.
    // The Node is the FIRST observing TU's declaration and outlives the
    // merge: a node is only ever dropped when an EARLIER TU holds the
    // key, i.e. never the representative itself, so the representative
    // is MOVED (same address) into the program root by its own TU's
    // `merge_into` and survives the release of that TU's tree.
    //
    // One record per DISTINCT alias of the key, not only the first: a
    // typedef-name has no linkage, so TU 1's own `typedef struct {…} P;`
    // and a header's different `P` included by TUs 2 and 3 are both
    // valid, and the header's two copies must still fold into one —
    // keeping only TU 1's record compared each header copy against it
    // alone and kept both.
    struct AliasRec {
        std::uint32_t tu = 0;
        const Node* decl = nullptr;
        const Node* first_node = nullptr;  // the kept top-level child
    };
    std::unordered_map<std::string, std::vector<AliasRec>> opaque_alias_;

    Diagnostics& diag_;
    std::vector<std::string> tu_paths_;  // observation order = argv order
    std::uint32_t cur_tu_ = 0;           // TU the running walk belongs to
    std::uint32_t next_merge_tu_ = 1;    // TU 0 is the program root itself
};

}  // namespace semantics
