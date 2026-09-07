#pragma once

#include "semantics/declaration.h"

#include <string_view>
#include <vector>

class SymbolTable;
struct Scope;

// Variants of name lookup. Step 6 implements `Ordinary` (and uses
// `is_type_only()` / `is_value_only()` on the result to drive Ambiguous
// resolution). The other entries are slots — naming them up front means
// future code adds a `case` branch rather than reshaping the API.
enum class LookupKind {
    Ordinary,         // value, type, namespace, all together
    TypeOnly,         // after `typename`, in elaborated-type-specifier
    NamespaceOnly,    // after `namespace foo = ...`
    // Reserved.
    TagOnly,          // after `class`/`struct`/`enum` tag
    MemberAccess,     // after `.` / `->`; starts in a class scope
    ADL,              // argument-dependent lookup
};

struct LookupRequest {
    std::vector<std::string_view> path;   // 1 entry = unqualified
    Scope* from_scope = nullptr;
    LookupKind kind = LookupKind::Ordinary;
    // #798 — which translation unit is asking (`NodePayload::tu_index`
    // of the node being resolved), so that TU-local names (unnamed
    // namespace members, file-scope `static`, namespace aliases) merged
    // from OTHER TUs under `--program` stay invisible. Leave 0 and the
    // starting scope answers instead (`Scope::tu_index`); 0 on both
    // sides means "no TU distinction" and nothing is filtered, which is
    // exactly what every single-TU run gets.
    std::uint32_t tu = 0;
};

struct LookupResult {
    std::vector<const Declaration*> candidates;
    bool is_ambiguous = false;

    bool found_any() const { return !candidates.empty(); }
    // Predicates the Ambiguous-resolver uses to pick an interpretation.
    // "Type-only" means every candidate names a type (or type alias).
    // "Value-only" means every candidate names a variable, function, or
    // enumerator. A mixed result is, well, mixed — no resolution.
    bool is_type_only() const;
    bool is_value_only() const;
    bool is_namespace_only() const;
};

// The single entry point. All semantic phases query lookup through this
// — module visibility, ADL, and dependent-name handling will become
// internal details rather than caller surface.
LookupResult lookup(const SymbolTable& st, const LookupRequest& req);

// The inherited half of [class.member.lookup], for a caller that has
// already resolved the class `Declaration` itself (so the scope-chain
// walk `lookup()` performs would be redundant) but must still see
// members contributed by the transitive public bases. Appends to `out`
// in declaration order, dedupes across a diamond, and sets `ambiguous`
// when two distinct base paths contribute different declarations.
//
// A class's OWN members hide inherited ones, so this is a fallback:
// call it only after `class_scope->find_direct(name)` has missed.
void collect_class_base_members(const Declaration* cls,
                                std::string_view name,
                                std::vector<Declaration*>& out,
                                bool& ambiguous);

// #1242 — [basic.lookup.qual]/1: a name introduced by a LEADING `::`
// is looked up in the GLOBAL namespace and nowhere else. The parser's
// `global-qualifier` rule strips the token and stamps
// `NodePayload::is_global_qualified` on the surviving name instead, so
// this is the one place that turns that flag into a lookup start
// point: re-root `req.from_scope` at the global scope, which has no
// parent, so `walk_chain` can neither reach the enclosing class nor a
// block scope. It also PINS `req.tu = name_node.tu_index` — the use
// site's TU, kept, not cleared: `req.tu = 0` switched OFF #798's
// TU-local filtering, so under `--program` a `::f` could bind to
// ANOTHER TU's file-static `f` (round 2; pinned by
// tests/unit/program/global_qualified_static_other_tu).
// Callers pass the NAME node (the one the rule stamped); a node
// without the flag is left completely alone, so the call is safe to
// place unconditionally at every request-building site.
// #1242 — does this name node ask for the GLOBAL namespace? True for the
// stamped NameRef / QualifiedName and for a TemplateId whose HEAD is
// stamped (`::tmpl<int>`): the parser marks the name the `::` introduced,
// the composer wraps it later. Every consumer asks THIS, never the bit.
bool is_global_qualified_name(const Node& n);
void apply_global_qualifier(const SymbolTable& st, const Node& name_node,
                            LookupRequest& req);
