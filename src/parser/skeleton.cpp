#include "parser/skeleton.h"

#include "parser/skeleton_internal.h"
#include "parser/rule_helpers.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace rules;

// ===========================================================================
// Run-scope counters
// ===========================================================================
//
// Reset at the start of each run_skeleton_pass; printed when
// CPPLET_PARSER_STATS=1. Defined here, declared extern in
// skeleton_internal.h, mutated from try_apply_at (g_canon) and
// commit_match (g_matches) and walk_decl_scope_impl (g_positions).
namespace skel {
std::size_t g_matches = 0;
std::size_t g_positions = 0;
std::size_t g_canon = 0;
int g_trace_level = 0;

// ===========================================================================
// Trace helpers
// ===========================================================================
//
// All trace_* helpers early-return when g_trace_level == 0 (the hot
// default). The check is one int compare + branch; the rest only
// runs when CPPLET_SKEL_TRACE is explicitly set.

void trace_walk_enter(const Node& parent) {
    if (g_trace_level == 0) return;
    std::fprintf(stderr, "[skel] walk %.*s children=%zu\n",
                  static_cast<int>(node_kind_name(parent.kind).size()),
                  node_kind_name(parent.kind).data(),
                  parent.children.size());
}

void trace_apply_fire(const char* rule_name, const Node& parent,
                       std::size_t i, const Node* produced) {
    if (g_trace_level == 0) return;
    std::fprintf(stderr,
                  "[skel] fire %s at %.*s[%zu] -> %.*s\n",
                  rule_name,
                  static_cast<int>(node_kind_name(parent.kind).size()),
                  node_kind_name(parent.kind).data(),
                  i,
                  produced
                      ? static_cast<int>(node_kind_name(produced->kind).size())
                      : 0,
                  produced ? node_kind_name(produced->kind).data() : "");
}

void trace_apply_skip(const char* rule_name, const Node& parent,
                       std::size_t i, const char* reason) {
    if (g_trace_level < 2) return;
    std::fprintf(stderr,
                  "[skel] skip %s at %.*s[%zu] reason=%s\n",
                  rule_name,
                  static_cast<int>(node_kind_name(parent.kind).size()),
                  node_kind_name(parent.kind).data(),
                  i, reason);
}

void trace_logic_fire(const char* logic_name, const Node& parent,
                       std::size_t i, const Node* produced) {
    if (g_trace_level == 0) return;
    std::fprintf(stderr,
                  "[skel] *_logic fire %s at %.*s[%zu] -> %.*s\n",
                  logic_name,
                  static_cast<int>(node_kind_name(parent.kind).size()),
                  node_kind_name(parent.kind).data(),
                  i,
                  produced
                      ? static_cast<int>(node_kind_name(produced->kind).size())
                      : 0,
                  produced ? node_kind_name(produced->kind).data() : "");
}

void trace_decl_attempt(const Node& parent, std::size_t i, bool matched) {
    if (g_trace_level < 2) return;
    const Node* c = (i < parent.children.size())
        ? parent.children[i].get() : nullptr;
    std::fprintf(stderr,
                  "[skel] try_decl_at %.*s[%zu] first=%.*s -> %s\n",
                  static_cast<int>(node_kind_name(parent.kind).size()),
                  node_kind_name(parent.kind).data(),
                  i,
                  c ? static_cast<int>(node_kind_name(c->kind).size()) : 0,
                  c ? node_kind_name(c->kind).data() : "",
                  matched ? "matched" : "no match");
}

}  // namespace skel

namespace skel {

// ===========================================================================
// Rule dispatch helper
// ===========================================================================

void commit_trailing(Node& parent, std::size_t i, std::size_t consumed,
                      NodePtr trailing) {
    if (!trailing) return;
    if (consumed >= 2 && i + 1 < parent.children.size()
        && !parent.children[i + 1]) {
        // Reuse the first tombstone the commit just opened.
        parent.children[i + 1] = std::move(trailing);
        parent.children.refresh_kind(i + 1);
        return;
    }
    parent.children.insert(parent.children.begin() + i + 1,
                            std::move(trailing));
}

bool try_apply_at(const Rule& rule, Node& parent, std::size_t i) {
    // Pre-filter via accepts_* virtuals before paying for the full
    // rule.apply() call. Mirrors the rule-engine dispatcher's
    // RuleDispatch::kind_accept short-circuit (driver.cpp), but
    // without the pre-computed bitmaps — even calling the virtuals
    // directly saves ~10x per failed match because rule.apply() is
    // larger than these accepts_* queries.
    const Node* c = parent.children[i].get();
    if (!c) return false;
    if (!rule.accepts_first_kind(c->kind)) return false;
    if (c->kind == NodeKind::TokenKw
        && !rule.accepts_first_keyword_id(c->keyword_id)) return false;
    if (c->kind == NodeKind::TokenPunct
        && !rule.accepts_first_punct_id(c->punct_id)) return false;
    if (!rule.accepts_parent_kind(parent.kind)) return false;

    RuleResult r = rule.apply(parent, i);
    if (!r.replacement) return false;
    parent.children[i] = std::move(r.replacement);
    parent.children.refresh_kind(i);
    if (r.consumed > 1) {
        parent.children.erase_tomb_range(i + 1, i + r.consumed);
    }
    // Trailing handling mirrors what TreeRewriter does inside the
    // dispatcher (see driver.cpp ~line 600). template-id-typed
    // splits a `>>` digraph into the closing `>` (consumed) plus a
    // trailing `>` that must be returned to the parent so an outer
    // template-id can close on it.
    const bool had_trailing = static_cast<bool>(r.trailing);
    commit_trailing(parent, i, r.consumed, std::move(r.trailing));
    if (!r.trailing_extra.empty()) {
        std::size_t insert_pos = i + (had_trailing ? 2 : 1);
        for (auto& extra : r.trailing_extra) {
            if (!extra) continue;
            parent.children.insert(parent.children.begin() + insert_pos,
                                    std::move(extra));
            ++insert_pos;
        }
    }
    ++g_canon;
    if (g_trace_level > 0) {
        // `rule.name()` returns string_view; fprintf wants char*.
        // Use the trace helper which handles the conversion.
        const std::string_view rn = rule.name();
        // Copy to a stack buffer for null-termination.
        char nbuf[64];
        const std::size_t nlen = rn.size() < sizeof(nbuf) - 1
                                    ? rn.size() : sizeof(nbuf) - 1;
        std::memcpy(nbuf, rn.data(), nlen);
        nbuf[nlen] = '\0';
        trace_apply_fire(nbuf, parent, i, parent.children[i].get());
    }
    return true;
}

// ===========================================================================
// Decl-scope walk
// ===========================================================================

namespace {

// Forward decl — walk_decl_scope_impl recurses into folded decls.
void walk_recursive(Node& parent);

// True when this position is the start of a fresh decl: previous
// slot is `;`, a complete declaration node, or doesn't exist
// (start-of-scope). Without this guard, the skeleton would fold
// every NameRef it encounters — including identifiers in the
// middle of `typename T::type declval()`, where `type` is part of
// a qualified return-type, not a fresh func name.
//
// Note on decl-modifier keywords (static/inline/constexpr/…): they
// sit BEFORE a decl and conceptually should preserve fresh-ness
// for the next slot. We tried marking them fresh-preserving but
// broke `namespace v1::inline v2 {…}` (C++20 nested-inline form)
// where `inline` is a marker inside a qualified namespace path,
// not a modifier. Modifier kws are left as NOT preserving fresh-
// ness; the main rule fixpoint's decl-modifier rule wraps the
// resulting [modifier, FoldedDecl] pair after skeleton finishes.
//
// A still-unfolded `Block` also terminates: at decl scope a brace
// group is a definition body (or an `extern "C"` / init-list tail),
// and the decl it closes is over. Without this, ONE decl the
// skeleton cannot fold turns `fresh` off for the WHOLE REST of the
// scope — nothing after it is decl-folded here, so a following
// `namespace ns { … }` never becomes a NamespaceDecl before the main
// fixpoint runs. Its body then reaches the rule engine as a raw
// Block, where the parent-kind gates diverge: `mem-init-list` only
// fires under Root / NamespaceBody / ClassBody, while `func-call`
// happily fires under Block — so a nested out-of-line constructor's
// `: h(a)` is eaten as a call and the whole definition is lost
// (#557). The trigger was an out-of-line constructor at the enclosing
// scope, which the skeleton's decl dispatch does not recognise.
bool is_decl_terminator(const Node* c) {
    if (!c) return true;
    if (c->kind == NodeKind::TokenPunct
        && c->punct_id == PunctuatorId::Semicolon) return true;
    switch (c->kind) {
        case NodeKind::Block:
        case NodeKind::NamespaceDecl:
        case NodeKind::ClassDecl:
        case NodeKind::EnumDecl:
        case NodeKind::FuncDecl:
        case NodeKind::FuncDef:
        case NodeKind::CtorDecl:
        case NodeKind::CtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::TemplateDecl:
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl:
        case NodeKind::UsingDirective:
        case NodeKind::ConceptDecl:
        case NodeKind::StaticAssertDecl:
        case NodeKind::AccessSpec:
        case NodeKind::VarDecl:
        case NodeKind::DeclModifierList:
            return true;
        default:
            return false;
    }
}

// Iterate decl-scope children L→R, trying a fold at every "fresh"
// (start-of-decl) position. The container's children were already
// recursed into during walk_recursive's bottom-up phase; the
// produced decl's own children (moved in by the fold) are walked
// here via walk_recursive on the new node.
void walk_decl_scope_impl(Node& parent, bool is_class_scope) {
    bool fresh = true;
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        auto& slot = parent.children[i];
        if (!slot) continue;
        ++g_positions;
        if (fresh) {
            const bool matched = is_class_scope
                ? try_class_member_at(parent, i)
                : try_decl_at(parent, i);
            trace_decl_attempt(parent, i, matched);
            if (matched) {
                // The decl-folding rule moved raw tokens into the
                // new decl's children. Those children weren't part
                // of `parent` during the bottom-up recursion, so
                // canon them now.
                walk_recursive(*parent.children[i]);
                fresh = true;
                continue;
            }
        }
        fresh = is_decl_terminator(parent.children[i].get());
    }
}

// ===========================================================================
// Recursive walker (skeleton's main loop)
// ===========================================================================
//
// Visits every node in the tree, canonicalising leaves at every
// container level and running decl-folding at decl-scope (Root /
// NamespaceBody / ClassBody).
//
// **Bottom-up walk order** matches the rule-engine dispatcher
// (driver.cpp's step() recurses into children before running rules
// at the current level): recurse into ALL children FIRST, then
// run composers + decl-folding at THIS level. This matters because
// guards in composer rules (notably pointer-type's "prev is
// ParenGroup{single BuiltinType}" cast-defer) inspect the CHILDREN
// of sibling nodes. Top-down ordering would see raw TokenKw inside
// a ParenGroup before it's canonicalised to BuiltinType, and the
// guard wouldn't match, causing pointer-type to fire incorrectly
// on `(double) n * y` style casts.
void walk_recursive(Node& parent) {
    if (parent.children.empty()) return;
    trace_walk_enter(parent);

    // Re-walk case: namespace_decl_logic produces a fresh wrapper
    // (NamespaceDecl > NamespaceBody) whose children were moved from
    // an already-walked Block. walk_decl_scope_impl invokes
    // walk_recursive on the new wrapper to canon those children — but
    // each child's `skel_walked` is already set, so it falls through
    // here and skips its own bottom-up pass. We still run decl-fold
    // at the wrapper's level (that's the only NEW work).
    if (!parent.skel_walked) {
        // Step 1: recurse into ALL children first (bottom-up).
        for (auto& c : parent.children) {
            if (c) walk_recursive(*c);
        }

        // Step 2: canon leaves at this container level.
        compose_leaves_at_scope(parent);
        // Step 3: compose types. Composer rules' internal guards keep
        // them from mis-firing in expression contexts, so safe to run
        // at every container (Block, ParenGroup, ArgList, …) not just
        // type-context ones — `sizeof(vector<int>)`, `is_same_v<T,U>`
        // in static_assert, and template-args inside function calls
        // all benefit.
        compose_types_at_scope(parent);
    }

    // Step 4: at decl-scope, fold decls. Block is NOT included —
    // the `T x(y)` shape inside function bodies is ambiguous (var-
    // decl with paren-init vs func-decl with type-param), and
    // skeleton's try_decl_at can't reproduce the dispatcher's
    // priority-first resolution. Block-scope decls stay in main
    // fixpoint where the ambiguity machinery handles them.
    const bool is_decl_scope =
        parent.kind == NodeKind::Root
        || parent.kind == NodeKind::NamespaceBody;
    const bool is_class_scope = parent.kind == NodeKind::ClassBody;
    if (is_decl_scope || is_class_scope) {
        // Composer pass tombstoned consumed slots — some downstream
        // rules (using_directive, …) use raw indexing instead of
        // alive-offset peeks and trip on tombstones. Compact before
        // walk_decl_scope_impl so those rules see contiguous
        // children.
        parent.children.compact();
        walk_decl_scope_impl(parent, is_class_scope);
    }

    parent.skel_walked = true;
}

}  // anonymous namespace
}  // namespace skel

// ===========================================================================
// Public entry point
// ===========================================================================

void run_skeleton_pass(Node& root) {
    skel::g_matches = 0;
    skel::g_positions = 0;
    skel::g_canon = 0;
    // CPPLET_SKEL_TRACE=1 → trace successful fires + walk entries.
    // CPPLET_SKEL_TRACE=2 → also trace failed try_decl_at attempts
    //                       and try_apply_at skips (very noisy).
    skel::g_trace_level = 0;
    if (const char* t = std::getenv("CPPLET_SKEL_TRACE"); t && t[0] >= '1' && t[0] <= '9') {
        skel::g_trace_level = t[0] - '0';
    }
    skel::walk_recursive(root);
    if (const char* s = std::getenv("CPPLET_PARSER_STATS"); s && s[0] == '1') {
        std::fprintf(stderr,
                     "[skeleton-stats] matches=%zu positions_walked=%zu "
                     "leaves_canon=%zu\n",
                     skel::g_matches, skel::g_positions, skel::g_canon);
    }
}
