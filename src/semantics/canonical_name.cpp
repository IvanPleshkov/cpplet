#include "semantics/canonical_name.h"

#include "semantics/declaration.h"
#include "semantics/fold_constants.h"
#include "semantics/scope.h"

#include <cstdint>
#include <vector>

namespace canonical {

bool spell_owner_class_prefix(const ::Declaration& d, std::string& out,
                              bool with_namespace) {
    // Collect enclosing classes innermost-first, then emit reversed.
    // DELIBERATELY narrow: the prefix applies only when the whole
    // owner chain is concrete NON-TEMPLATE classes (the
    // `Task::promise_type` shape #657 is about). A template PRIMARY
    // or a materialised INSTANCE as the owner is excluded — spelling
    // those produced dependent-looking keys
    // (`span<T, N>::element_type`) that the instantiation fixpoint
    // re-requested each round, self-nesting without bound
    // (`span<span<…>::element_type, …>`, the span-suite timeout).
    // Instance-nested types keep their historical bare spelling.
    std::vector<std::string_view> owners;
    const Scope* s = d.owning_scope;
    while (s && s->kind == ScopeKind::Class) {
        const ::Declaration* oc = s->owning_decl;
        if (!oc || oc->name.empty()) return false;
        if (oc->template_decl_node) return false;   // template primary
        if (oc->name.find('<') != std::string_view::npos) {
            return false;                            // instance name
        }
        owners.push_back(oc->name);
        s = oc->owning_scope;
    }
    // #989 — continue up the enclosing NAMESPACE chain. Without it a
    // class's key is its BARE name, so `driver::Token` and `::Token` —
    // two different classes in two TUs of one `--program` build —
    // spell the same `Token`, and a `Vec<Token>` written inside
    // `namespace driver` reuses the instance the other TU registered
    // for the global `Token`. Every member access through the result
    // then misses and lowers to `Placeholder "member is not a data
    // field"`. It lives HERE, in the one prefix helper the three
    // spellers share (canonical::spell, overload.cpp's
    // `spell_tid_canonical`, deduce.cpp's `spell_instance_key`), and
    // ALL THREE ask for it, in ARG positions only. That is the whole
    // round-2 correction: with only the engine qualifying, the
    // registry filed `vector<drv::Tok, allocator<drv::Tok>>` while
    // the two scope-walk spellers still spelled the qualifier of
    // `allocator_traits<Allocator>::construct` bare, so the member
    // template never resolved and a plain `namespace drv {
    // std::vector<Tok> }` trapped. The `with_namespace` parameter
    // stays, because the two contracts still differ on ALIASES (the
    // #405 / cb105 landmine): a class-scope alias keeps its bare
    // name in a scope-walk key. Namespaces are not an alias axis —
    // the walk below fires only for a real ClassDecl / EnumDecl —
    // so this half is safe to share, and MUST be shared: a key and
    // the walk that reaches it have to spell the same string.
    //
    // Three deliberate exclusions:
    //   * the head of a TemplateId and every non-first component of a
    //     QualifiedName. The engine no longer decides that per caller:
    //     `Pos` does (#1049 A1 — `pos_takes_ns_prefix` is "is this an
    //     ARG?"), and overload.cpp / deduce.cpp still pass
    //     `with_namespace=false` by hand at those positions until A2 /
    //     A3 move them onto the same recursion.
    //
    // and, inside the walk itself:
    //   * `std` and every namespace nested in it. Nothing in cpplet's
    //     own std/ headers is a same-name-different-namespace
    //     collision, so the exclusion costs no type identity today,
    //     and it is a SCOPE LIMIT, not a calibration hiding a drift:
    //     with the three spellers in sync (round 2 below) lifting it
    //     leaves exactly THREE unit failures instead of round 1's 41 —
    //     `tree_ir/coroutine_template_promise` (a pure golden move,
    //     `coroutine_handle<noop_coroutine_promise>` ->
    //     `<std::noop_coroutine_promise>`) and the two
    //     `std::chrono::seconds::zero()` tests
    //     (`tree_interp/cb_t45_chrono_seconds_zero`,
    //     `cb110_auto_chrono_static_chain`), where the instance
    //     registry is byte-identical on both sides — verified by
    //     diffing `--dump-instance-symbols` — so a FOURTH owner
    //     spelling on the qualified-static-call path still says
    //     `duration<...>` where the walk now wants the `std::`-carrying
    //     form. Lifting the exclusion means finding that one first.
    //   * transparent namespaces: an unnamed namespace has no name to
    //     spell (and NO cross-TU separation reaches the key yet:
    //     two TUs' `namespace { struct Tok; }` still share one
    //     instance under --program — #1026)
    //     and an inline namespace's members are visible in the parent
    //     as if declared there ([namespace.def]/8), so folding one in
    //     would make `std::__1::x` and `std::x` — one entity — mint
    //     two keys.
    const bool is_class_or_enum =
        with_namespace
        && d.ast_node
        && (d.ast_node->kind == NodeKind::ClassDecl
            || d.ast_node->kind == NodeKind::EnumDecl);
    std::vector<std::string_view> ns;
    if (is_class_or_enum) {
        for (const Scope* p = s; p && p->kind == ScopeKind::Namespace;
             p = p->parent) {
            if (p->is_unnamed_namespace || p->is_inline_namespace) continue;
            if (p->name.empty() || p->name == "std") { ns.clear(); break; }
            ns.push_back(p->name);
        }
    }
    // Namespaces outermost-first, then the enclosing classes.
    for (auto it = ns.rbegin(); it != ns.rend(); ++it) {
        out.append(it->data(), it->size());
        out += "::";
    }
    for (auto it = owners.rbegin(); it != owners.rend(); ++it) {
        out.append(it->data(), it->size());
        out += "::";
    }
    return !owners.empty() || !ns.empty();
}

namespace {

bool subtree_has_unbound_template_param(const Node& n);

// True when ANY NameRef leaf in `subtree` either
//   - carries the cached `is_dependent=true` flag (resolver set at
//     template-DEFINITION scope for names that bind to template
//     parameters), or
//   - resolves directly to a `TemplateParam` Declaration.
//
// Used to gate alias-peeling: peeling an alias whose body still
// references an unbound parameter would expose that parameter and
// corrupt the canonical key (e.g.
// `template<class T> using decay_t = typename decay<T>::type;` —
// peel would spell `decay_t<int>` as `decay<T>::type<int>`).
bool subtree_has_unbound_template_param(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        if (n.is_dependent) return true;
        if (n.resolved_decl
            && n.resolved_decl->kind == DeclKind::TemplateParam) {
            return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && subtree_has_unbound_template_param(*c)) return true;
    }
    return false;
}

}  // namespace

// Walk a NameRef through the `using` / `typedef` chain looking for
// a target this canonicaliser knows how to spell. Returns the
// chain's terminal target (a non-NameRef shape) when the chain
// finds one that is non-dependent — peel through using-alias /
// typedef hops as long as they stay non-dependent, otherwise the
// caller spells the literal leaf name.
//
// Aborts when the next-hop target carries an unbound template
// parameter — peeling further would expose names that aren't
// bound in this context (template-alias heads like
// `decay_t<T>::type`, member aliases inside an unsubstituted
// class-template body like `using value_type = T`).
//
// Non-static since #862: overload.cpp's `spell_tid_canonical` — the
// OTHER spelling contract — consults the same predicate so the two
// agree on which aliases vanish from a key. See canonical_name.h.
const Node* peel_alias_target(const Node& head) {
    int peel = 0;
    const Node* cur = &head;
    while (peel < 4 && cur && cur->kind == NodeKind::NameRef
           && cur->resolved_decl
           && cur->resolved_decl->ast_node) {
        const Node& ad = *cur->resolved_decl->ast_node;
        const Node* tgt = nullptr;
        if (ad.kind == NodeKind::UsingAliasDecl
            && ad.children.size() >= 2) {
            tgt = ad.children[1].get();
        } else if (ad.kind == NodeKind::TypedefDecl
                   && ad.children.size() >= 2) {
            tgt = ad.children[0].get();
        }
        if (!tgt) return nullptr;
        if (subtree_has_unbound_template_param(*tgt)) return nullptr;
        if (tgt->kind != NodeKind::NameRef) return tgt;
        cur = tgt;
        ++peel;
    }
    return nullptr;
}

namespace {

bool spell_builtin_type(const Node& n, std::string& out) {
    // Delegate to `keyword_spelling` (parser/ast.cpp) so the
    // canonical key covers the full set of builtin keywords —
    // `wchar_t`, `char8_t`, `char16_t`, `char32_t`, plus the
    // arithmetic primitives. The earlier 9-entry switch in the
    // duplicate spell helpers silently mis-keyed instances whose
    // template arg used `wchar_t`-family types.
    const std::string_view kw = keyword_spelling(n.keyword_id);
    if (kw.empty()) return false;
    const std::uint8_t m = n.type_modifiers;
    if (m == 0) {
        out.append(kw.data(), kw.size());
        return true;
    }
    bool first = true;
    auto emit = [&](std::string_view s) {
        if (!first) out += ' ';
        out.append(s.data(), s.size());
        first = false;
    };
    if (m & kTypeModUnsigned) emit("unsigned");
    else if (m & kTypeModSigned) emit("signed");
    if (m & kTypeModShort) emit("short");
    if (m & kTypeModLongLong) emit("long long");
    else if (m & kTypeModLong) emit("long");
    emit(kw);
    return true;
}

}  // namespace

namespace {
// #1049 A — the ONE recursion. `pos` says WHERE the node sits (see
// `Pos` in the header); the two qualification questions are answered
// from it, so no leg can quietly hand a child the unqualified default
// the way the #1040 `QualifiedType` leg and the #1043 alias-peel leg
// did. `c` carries the axes the three spelling contracts differ on.
bool spell_impl(const Node& n, std::string& out, const Contract& c, Pos pos);

// #657 — a class-NESTED type takes its enclosing-class qualification
// everywhere except the non-first components of a QualifiedName,
// where the preceding components already spell it (`Task::
// promise_type` must not become `Task::Task::promise_type`).
bool pos_takes_owner_prefix(Pos pos) { return pos != Pos::PathRest; }

// #989 — only an ARG position takes the enclosing-NAMESPACE prefix.
// A TemplateId head and every QualifiedName component stay bare: the
// registry buckets instances under the bare leaf name (and
// `Lowerer::canonicalize_template_id` rebuilds that head by hand), so
// qualifying there would split every key in two.
bool pos_takes_ns_prefix(Pos pos) { return pos == Pos::Arg; }

// #405 / A3 — does a QualifiedName at this position spell its full
// `a::b::c` path, or only its leaf? See `Contract::Path`.
bool path_spells_full(const Contract& c, Pos pos) {
    switch (c.path) {
        case Contract::Path::Full:     return true;
        case Contract::Path::LeafHead: return pos != Pos::Head;
        case Contract::Path::Leaf:     return false;
    }
    return true;
}

// #946 — the as-registered contract prefixes only a REAL class or
// enum declaration; every alias keeps the bare name the registry
// filed. The peeling contracts prefix any `DeclKind::Type`, which is
// the pre-A3 engine behaviour and is pinned byte-for-byte by A1.
bool decl_takes_owner_prefix(const ::Declaration& d, const Contract& c) {
    if (d.kind != DeclKind::Type) return false;
    if (!c.prefix_real_class_only) return true;
    return d.ast_node
        && (d.ast_node->kind == NodeKind::ClassDecl
            || d.ast_node->kind == NodeKind::EnumDecl);
}
}  // namespace

Contract registry_key(const PreSpellHook* reduce) {
    Contract c;
    c.alias = Contract::Alias::PeelAny;
    c.defaults = Contract::Defaults::AsWritten;
    c.qualify_owner_class = true;
    c.qualify_namespace = true;
    c.reduce = reduce;
    return c;
}

Contract scope_walk_path() {
    Contract c = registry_key();
    // cb105 / a09d620: a class-scope alias keeps its literal name in a
    // scope-walk path component. Wired by A2 (#1049): overload.cpp's
    // `spell_tid_canonical` runs the engine under this preset.
    c.alias = Contract::Alias::PeelNamespaceScope;
    return c;
}

Contract as_registered(Contract::Path path, bool strip_defaults) {
    Contract c = registry_key();
    // #405: the key must reproduce the string the registry filed,
    // alias names included — so nothing is peeled, and (#946) an
    // alias takes no enclosing-class prefix either. Wired by A3
    // (#1049): deduce.cpp's receiver-key probes run the engine under
    // this preset, and its two parameters are the ladder they walk.
    c.alias = Contract::Alias::PeelNone;
    c.prefix_real_class_only = true;
    c.path = path;
    c.defaults = strip_defaults ? Contract::Defaults::Strip
                                : Contract::Defaults::AsWritten;
    return c;
}

bool spell(const Node& n, const Contract& c, std::string& out, Pos pos) {
    // A4 has not moved the default-arg FILL pass into the engine yet;
    // it still runs in the callers (overload.cpp's
    // `spell_receiver_key_fill_defaults`, lookup.cpp, lower_type.cpp).
    // Refuse rather than spell as-written under a contract that asked
    // for something else — a silently wrong key is exactly the failure
    // mode this wave is about. `Strip` landed with A3.
    if (c.defaults == Contract::Defaults::Fill) return false;
    return spell_impl(n, out, c, pos);
}

bool spell(const Node& n, std::string& out) {
    return spell_impl(n, out, registry_key(), Pos::Arg);
}

bool spell(const Node& n, std::string& out, const PreSpellHook& pre_arg) {
    return spell_impl(n, out, registry_key(pre_arg ? &pre_arg : nullptr),
                      Pos::Arg);
}

namespace {
bool spell_impl(const Node& n, std::string& out, const Contract& c, Pos pos);

// The alias peel, gated by the contract. `PeelNone` peels nothing;
// `PeelNamespaceScope` peels only an alias declared at namespace or
// global scope, because a CLASS-scope alias names a member of the
// instance the scope walk is about to enter and its member keys use
// the alias spelling (cb105 — the owning-scope test is the whole
// gate, see the LANDMINE comment in overload.cpp).
const Node* peel_under(const Node& head, const Contract& c) {
    if (c.alias == Contract::Alias::PeelNone) return nullptr;
    if (c.alias == Contract::Alias::PeelNamespaceScope) {
        const ::Declaration* d = head.resolved_decl;
        if (!d || !d->ast_node || !d->owning_scope) return nullptr;
        if (d->owning_scope->kind != ScopeKind::Namespace
            && d->owning_scope->kind != ScopeKind::Global) {
            return nullptr;
        }
    }
    return peel_alias_target(head);
}

// Spell a single template-arg, consulting the contract's CB-212
// reduce hook first.
// Returning the reduced shape's spelling on a successful
// reduction; otherwise spells the verbatim arg. The reduced shape
// is recursively passed through the same hook so a chain of
// alias-template reductions inside one arg (`vector<remove_
// cvref_t<int>>` inside `ref_view<remove_cvref_t<…>>`) keeps
// reducing.
bool spell_arg_via_hook(const Node& a, std::string& out,
                        const Contract& c) {
    if (c.reduce && *c.reduce) {
        if (NodePtr reduced = (*c.reduce)(a)) {
            // The hook returned a replacement. Spell the
            // replacement THROUGH the same hook so nested arg
            // positions keep reducing.
            const std::size_t pre = out.size();
            if (spell_impl(*reduced, out, c, Pos::Arg) && out.size() > pre) {
                return true;
            }
            out.resize(pre);
            // Reduction unspellable — fall through to verbatim
            // spelling so the caller still gets a stable key.
        }
    }
    return spell_impl(a, out, c, Pos::Arg);
}
}  // namespace

namespace {

// Apply the integral conversion a cast in an NTTP argument performs
// (#791). The canonical key must spell the value the interpreter would
// compute, so `static_cast<char>(300)` has to narrow the same way the
// runtime does. `bool` is the one target that is a truth test rather
// than a truncation, so it gets its own flag.
//
// Returns false for any target that is not an integral / bool builtin:
// a floating or class target is not a value this speller reduces, and
// falling back to the "<expr>" placeholder is the safe answer there.
// Widths come from the SAME table `sizeof` uses so key and runtime
// value agree, exactly as the sizeof leg below does.
struct NttpCastTarget {
    int bytes = 0;
    bool is_signed = true;
    bool is_bool = false;
};

bool nttp_cast_target(const Node& t, NttpCastTarget& out) {
    const Node* b = &t;
    // `const int` / `volatile int` as a cast target: peel to the
    // builtin, matching the QualifiedType leg of the spellers.
    while (b->kind == NodeKind::QualifiedType && b->children.size() == 1
           && b->children[0]) {
        b = b->children[0].get();
    }
    if (b->kind != NodeKind::BuiltinType) return false;
    switch (b->keyword_id) {
        case KeywordId::Bool:
        case KeywordId::Char:
        case KeywordId::Char8T:
        case KeywordId::Char16T:
        case KeywordId::Char32T:
        case KeywordId::WCharT:
        case KeywordId::Short:
        case KeywordId::Int:
        case KeywordId::Long:
            break;
        default:
            return false;   // float/double/void/anything unmodelled
    }
    const std::int64_t sz = semantics::sizeof_of_type_ast(*b);
    if (sz <= 0 || sz > 8) return false;
    out.bytes = static_cast<int>(sz);
    out.is_bool = (b->keyword_id == KeywordId::Bool);
    // `unsigned` is the only modifier that flips signedness; the
    // char-family's implementation-defined signs follow the same
    // convention the IR's lowering uses (plain `char` signed, the
    // charN_t family unsigned).
    if ((b->type_modifiers & kTypeModUnsigned) != 0) {
        out.is_signed = false;
    } else {
        switch (b->keyword_id) {
            case KeywordId::Bool:
            case KeywordId::Char8T:
            case KeywordId::Char16T:
            case KeywordId::Char32T:
                out.is_signed = false;
                break;
            default:
                out.is_signed = true;
                break;
        }
    }
    return true;
}

std::int64_t nttp_narrow(std::int64_t v, const NttpCastTarget& t) {
    if (t.is_bool) return v != 0 ? 1 : 0;
    if (t.bytes >= 8) return v;
    const unsigned bits = static_cast<unsigned>(t.bytes) * 8;
    const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
    std::uint64_t raw = static_cast<std::uint64_t>(v) & mask;
    if (t.is_signed && (raw & (std::uint64_t{1} << (bits - 1))) != 0) {
        raw |= ~mask;
    }
    return static_cast<std::int64_t>(raw);
}

// Fold a constant integer-valued NTTP expression (IntegerLit / BoolLit
// leaves combined by the usual arithmetic / bitwise / logical / relational
// operators) to its value. After substitution a dependent arithmetic NTTP
// arg like `I - 1` becomes `4 - 1`; without folding it here the canonical
// name spells the operator tree as a failure ("<expr>") and every
// recursive instance (`Sum<I-1>` → `Sum<3>`, `Sum<2>`, …) collapses to one
// key. Returns false for anything not a pure integer constant (e.g. an
// unsubstituted NameRef) — the caller then falls back to its prior
// behaviour.
bool eval_const_nttp(const Node& n, std::int64_t& out) {
    switch (n.kind) {
        case NodeKind::IntegerLit:
            out = n.int_value;
            return true;
        case NodeKind::BoolLit:
            out = (n.keyword_id == KeywordId::True || n.int_value != 0) ? 1 : 0;
            return true;
        case NodeKind::ParenExpr:
            if (n.children.size() != 1 || !n.children[0]) return false;
            return eval_const_nttp(*n.children[0], out);
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr: {
            // `sizeof(int)` / `alignof(int)` as an NTTP argument, and
            // the post-substitution `sizeof(T)` → `sizeof(int)` form
            // (which parses as SizeofExpr because `(T)` folds to a
            // ParenGroup with a NameRef inside). Without this the
            // canonical key degrades to `<expr>` and the class
            // instance registered by instantiate.cpp is never found
            // again by lower_type.cpp, so the variable's type lowers
            // to nothing. Uses the SAME width table the IR uses for
            // `sizeof` so key and runtime value agree.
            if (n.children.size() != 1 || !n.children[0]) return false;
            const std::int64_t sz =
                semantics::sizeof_of_type_ast(*n.children[0]);
            if (sz < 0) return false;
            out = sz;
            return true;
        }
        case NodeKind::CallExpr: {
            // A value-initialising functional cast as an NTTP argument:
            // `int()` written directly, or the post-substitution form of
            // a defaulted parameter (`template <class T, T V = T()>` →
            // `int()`, `T{}` → `int{}`). Both parse as a CallExpr over a
            // type-shape callee with an empty ArgList / InitList, so
            // without this the canonical key degrades to `<expr>` — the
            // instance instantiate.cpp registers under that placeholder
            // is never found again by lower_type.cpp and the variable
            // lowers with no type at all. Value-initialising any builtin
            // yields 0, which is what the interpreter computes for the
            // same expression.
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]) {
                return false;
            }
            const Node& callee = *n.children[0];
            const Node& args = *n.children[1];
            if (callee.kind != NodeKind::BuiltinType) return false;
            if (args.kind != NodeKind::ArgList
                && args.kind != NodeKind::InitList) return false;
            if (!args.children.empty()) return false;
            // Rejects `void()` (and anything else with no width), which
            // is not a value an NTTP can hold.
            if (semantics::sizeof_of_type_ast(callee) < 0) return false;
            out = 0;
            return true;
        }
        case NodeKind::CastExpr:
        case NodeKind::NamedCast: {
            // `(int)sizeof(T)` / `static_cast<int>(sizeof(T))` as an
            // NTTP argument — the shape #791 is about, and the one the
            // sizeof/alignof leg above misses because the cast wraps
            // it. Both node kinds carry (Type, Expr); NamedCast also
            // records WHICH cast in `keyword_id`, and only
            // `static_cast` is a value-producing arithmetic conversion
            // we may reduce (a const_cast/reinterpret_cast to an
            // integer is not a constant expression anyway, and
            // dynamic_cast never yields one).
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]) {
                return false;
            }
            if (n.kind == NodeKind::NamedCast
                && n.keyword_id != KeywordId::StaticCast) {
                return false;
            }
            NttpCastTarget tgt;
            if (!nttp_cast_target(*n.children[0], tgt)) return false;
            std::int64_t v;
            if (!eval_const_nttp(*n.children[1], v)) return false;
            out = nttp_narrow(v, tgt);
            return true;
        }
        case NodeKind::UnaryOp: {
            if (n.children.size() != 1 || !n.children[0]) return false;
            std::int64_t v;
            if (!eval_const_nttp(*n.children[0], v)) return false;
            switch (n.punct_id) {
                case PunctuatorId::Minus:      out = -v;  return true;
                case PunctuatorId::Plus:       out =  v;  return true;
                case PunctuatorId::Tilde:      out = ~v;  return true;
                case PunctuatorId::LogicalNot: out = !v;  return true;
                default: return false;
            }
        }
        case NodeKind::BinaryOp: {
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]) {
                return false;
            }
            std::int64_t a, b;
            if (!eval_const_nttp(*n.children[0], a)
                || !eval_const_nttp(*n.children[1], b)) return false;
            switch (n.punct_id) {
                case PunctuatorId::Plus:         out = a + b;  return true;
                case PunctuatorId::Minus:        out = a - b;  return true;
                case PunctuatorId::Star:         out = a * b;  return true;
                case PunctuatorId::Slash:        if (b == 0) return false;
                                                 out = a / b;  return true;
                case PunctuatorId::Percent:      if (b == 0) return false;
                                                 out = a % b;  return true;
                case PunctuatorId::LeftShift:    out = a << b; return true;
                case PunctuatorId::RightShift:   out = a >> b; return true;
                case PunctuatorId::Amp:          out = a & b;  return true;
                case PunctuatorId::Pipe:         out = a | b;  return true;
                case PunctuatorId::Caret:        out = a ^ b;  return true;
                case PunctuatorId::Less:         out = a < b;  return true;
                case PunctuatorId::Greater:      out = a > b;  return true;
                case PunctuatorId::LessEqual:    out = a <= b; return true;
                case PunctuatorId::GreaterEqual: out = a >= b; return true;
                case PunctuatorId::Equal:        out = a == b; return true;
                case PunctuatorId::NotEqual:     out = a != b; return true;
                case PunctuatorId::LogicalAnd:   out = a && b; return true;
                case PunctuatorId::LogicalOr:    out = a || b; return true;
                default: return false;
            }
        }
        default:
            return false;
    }
}

bool spell_impl(const Node& n, std::string& out, const Contract& c,
                Pos pos) {
    // Declarator wrappers and the alias peel are TRANSPARENT: they
    // spell their child at `pos`, the position the wrapper itself
    // occupies. That is the #1040 / #1043 fix expressed as a shape
    // rather than as a flag each leg has to remember to pass on.
    switch (n.kind) {
        case NodeKind::BuiltinType:
            return spell_builtin_type(n, out);
        case NodeKind::NameRef: {
            // Attempt-and-rollback: if peeling produces a target
            // shape the canonicaliser can't spell (e.g.
            // `using size_t = decltype(sizeof(0));` — DecltypeExpr
            // isn't a recognised arg shape), fall back to the
            // literal alias name. This keeps the canonical key
            // stable when the underlying type isn't yet expressible
            // by this helper, instead of leaking `<expr>` markers.
            if (const Node* tgt = peel_under(n, c)) {
                std::string scratch;
                if (spell_impl(*tgt, scratch, c, pos)) {
                    out += scratch;
                    return true;
                }
            }
            // #657 — a class-NESTED Type spells with its enclosing-
            // class qualification: `Task::promise_type` and
            // `Gen::promise_type` are distinct identities and must
            // mint distinct registry keys. Restricted to plain Type
            // declarations — a class-scope ALIAS keeps its bare name
            // (the cb105 contract: instance member keys use the
            // alias spelling).
            // #946 — the as-registered contract narrows this to a
            // REAL class/enum declaration (`prefix_real_class_only`):
            // with no alias peel every alias reaches here, and its
            // key must stay the bare name the registry filed.
            if (c.qualify_owner_class && pos_takes_owner_prefix(pos)
                && n.resolved_decl
                && decl_takes_owner_prefix(*n.resolved_decl, c)) {
                spell_owner_class_prefix(
                    *n.resolved_decl, out,
                    /*with_namespace=*/c.qualify_namespace
                                       && pos_takes_ns_prefix(pos));
            }
            out.append(n.text.data(), n.text.size());
            return true;
        }
        case NodeKind::QualifiedName: {
            // Try peeling the LEAF: if the qualified chain
            // ultimately resolves to a `using` / `typedef` alias
            // (`std::chrono::seconds`, `std::vector<int>::iterator`),
            // canonicalise to the alias's underlying type — that
            // way the canonical key matches the one produced for
            // the unqualified-via-`using namespace` spelling.
            // Without this peel, `vector<seconds>` and
            // `vector<std::chrono::seconds>` would key against
            // different ir::Classes despite naming the same type.
            //
            // Attempt-and-rollback: when the peeled target is a
            // shape this canonicaliser can't fully spell (e.g.
            // `using size_t = decltype(sizeof(0));` — DecltypeExpr
            // isn't a recognised arg shape) we fall back to the
            // verbatim qualified spelling.
            if (!n.children.empty()
                && n.children.back()
                && n.children.back()->kind == NodeKind::NameRef) {
                if (const Node* tgt = peel_under(*n.children.back(), c)) {
                    std::string scratch;
                    if (spell_impl(*tgt, scratch, c, pos)) {
                        out += scratch;
                        return true;
                    }
                }
            }
            // #405 / A3 — a contract that says the registry filed
            // this instance under the LEAF name (`Contract::Path`)
            // truncates here. The leaf goes out VERBATIM: the
            // components being dropped WERE the qualification, so
            // re-deriving one from `resolved_decl` would put back a
            // different spelling than the one the registry holds.
            if (!path_spells_full(c, pos)) {
                if (n.children.empty() || !n.children.back()
                    || n.children.back()->kind != NodeKind::NameRef) {
                    return false;
                }
                const Node& leaf = *n.children.back();
                out.append(leaf.text.data(), leaf.text.size());
                return true;
            }
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                // Non-first components: qualification already spelled
                // by the preceding path — suppress the #657 prefix.
                if (!n.children[i]
                    || !spell_impl(*n.children[i], out, c,
                                   i == 0 ? Pos::PathFirst : Pos::PathRest)) {
                    return false;
                }
                if (i + 1 < n.children.size()) out += "::";
            }
            return true;
        }
        case NodeKind::TemplateId: {
            // #989 — the HEAD keeps its historical spelling: the
            // instance registry buckets instances under the bare leaf
            // name and `Lowerer::canonicalize_template_id` rebuilds
            // that head by hand, so a namespace prefix here would
            // split every key in two. Only ARG positions qualify,
            // which is where the same-name-different-namespace
            // collision lives.
            //
            // A3 — `Pos::Head` names the head of THE key. A
            // TemplateId reached from an ARG is a component of the
            // enclosing key, so ITS head is `Pos::PathFirst`: the
            // same two qualification answers (owner class yes,
            // namespace no), and the distinction
            // `Contract::Path::LeafHead` needs so that
            // `Holder<std::vector<int>>` truncates only its own head.
            // Under the two peeling contracts the two positions are
            // behaviourally identical, which is why A1's keys do not
            // move.
            if (n.children.empty()
                || !spell_impl(*n.children[0], out, c,
                               pos == Pos::Head ? Pos::Head
                                                : Pos::PathFirst)) {
                return false;
            }
            out += '<';
            if (n.children.size() >= 2) {
                const Node& args = *n.children[1];
                bool need_comma = false;
                for (std::size_t i = 0; i < args.children.size(); ++i) {
                    if (!args.children[i]) return false;
                    // A3 — `Defaults::Strip`: the args `build_mapping`
                    // appended after the registry keyed the
                    // user-written shape are skipped (CB-203/CB-205).
                    // Applies at EVERY depth, as deduce's copy did.
                    if (c.defaults == Contract::Defaults::Strip
                        && args.children[i]->is_default_filled_arg) {
                        continue;
                    }
                    if (need_comma) out += ", ";
                    // CB-212: arg positions route through the hook
                    // so alias-template TIDs collapse to their
                    // underlying type identity.
                    if (!spell_arg_via_hook(*args.children[i], out, c)) {
                        return false;
                    }
                    need_comma = true;
                }
            }
            out += '>';
            return true;
        }
        case NodeKind::PointerType:
            if (n.children.empty()) return false;
            if (!spell_impl(*n.children[0], out, c, pos)) return false;
            out += '*';
            return true;
        case NodeKind::ReferenceType:
            if (n.children.empty()) return false;
            if (!spell_impl(*n.children[0], out, c, pos)) return false;
            out += '&';
            return true;
        case NodeKind::MemberPointerType: {
            // `T C::*` — children = (pointee type, class qualifier);
            // see ast.h. Spelled postfix like every other declarator
            // wrapper above, so `Box<int (S::*)()>` keys as
            // `Box<int()S::*>` instead of degrading to `Box<<expr>>`
            // (#828 gap 3). Both flavours share the spelling: the
            // pointee is a `FunctionType` for a member-function
            // pointer and an ordinary type for a data-member one, and
            // `spell_impl` already distinguishes those.
            if (n.children.size() < 2 || !n.children[0] || !n.children[1]) {
                return false;
            }
            if (!spell_impl(*n.children[0], out, c, pos)) return false;
            if (!spell_impl(*n.children[1], out, c, pos)) return false;
            out += "::*";
            return true;
        }
        case NodeKind::ArrayType: {
            // `T[]` (unbounded) or `T[N]` (sized). Required as a
            // canonical arg shape for partial specs like
            // `unique_ptr<T[], Deleter>` — without it the spelled
            // canonical leaks `<expr>` and the instance registry
            // can't be keyed on the user's `unique_ptr<int[]>`.
            // CB-130.
            if (n.children.empty()) return false;
            if (!spell_impl(*n.children[0], out, c, pos)) return false;
            out += '[';
            if (n.children.size() >= 2 && n.children[1]) {
                if (!spell_impl(*n.children[1], out, c, pos)) return false;
            }
            out += ']';
            return true;
        }
        case NodeKind::FunctionType: {
            // `R(Args...)` — always wrapped in a Pointer/Reference at
            // the use site (`R(*)(Args)` / `R(&)(Args)`). Spell the
            // return type, then the parenthesised param-type list
            // so canonicalisation matches across instance lookups
            // for function-pointer template args (`Holder<int(*)(int)>`
            // keys against `Holder<int(int)*>` consistently).
            // CB-129.
            if (n.children.empty()) return false;
            if (!spell_impl(*n.children[0], out, c, pos)) return false;
            out += '(';
            if (n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::ParamList) {
                const Node& params = *n.children[1];
                bool first = true;
                for (const auto& pc : params.children) {
                    if (!pc) continue;
                    if (pc->kind != NodeKind::ParamDecl) continue;
                    if (pc->children.empty() || !pc->children[0]) continue;
                    if (!first) out += ", ";
                    first = false;
                    if (!spell_impl(*pc->children[0], out, c, pos)) {
                        return false;
                    }
                }
            }
            out += ')';
            return true;
        }
        case NodeKind::DecltypeExpr: {
            // CB-189(b) — `decltype(name)` in a canonical context
            // (template-arg of a fn-template instance, or NewExpr
            // type slot). Peel to the underlying declared type of
            // `name` via the resolved_decl's ast_node when possible.
            // Otherwise fall through to default (false) — callers
            // upstream tolerate spell failure for shapes they can't
            // canonicalise.
            if (n.children.empty() || !n.children[0]) return false;
            const Node& inner = *n.children[0];
            if (inner.kind == NodeKind::NameRef
                && inner.resolved_decl
                && inner.resolved_decl->kind == DeclKind::Variable
                && inner.resolved_decl->ast_node) {
                const Node& dn = *inner.resolved_decl->ast_node;
                if ((dn.kind == NodeKind::VarDecl
                     || dn.kind == NodeKind::ParamDecl
                     || dn.kind == NodeKind::FieldDecl)
                    && !dn.children.empty()
                    && dn.children[0]) {
                    return spell_impl(*dn.children[0], out, c, pos);
                }
            }
            return false;
        }
        case NodeKind::QualifiedType: {
            // `const T` / `volatile T` etc. The keyword is the
            // qualifier; the type proper is in children[0].
            out += keyword_spelling(n.keyword_id);
            out += ' ';
            if (n.children.empty()) return false;
            return spell_impl(*n.children[0], out, c, pos);
        }
        case NodeKind::IntegerLit:
            out += std::to_string(n.int_value);
            return true;
        case NodeKind::BoolLit:
            // BoolLit uses `keyword_id` (True/False) for the value
            // in instantiate.cpp's spell helper but `int_value` in
            // lookup.cpp's; both encode the same bit. Prefer
            // `keyword_id` since that's what the resolver sets
            // directly for `true` / `false` literals.
            out += (n.keyword_id == KeywordId::True
                    || n.int_value != 0) ? "true" : "false";
            return true;
        case NodeKind::UnaryOp:
        case NodeKind::BinaryOp:
        case NodeKind::ParenExpr:
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr:
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
        case NodeKind::CallExpr: {
            // A constant arithmetic NTTP arg (post-substitution `I - 1`
            // → `4 - 1`). Fold to its value so recursive instances get
            // distinct canonical keys (`Sum<3>`, `Sum<2>`, …) instead of
            // collapsing under a shared `<expr>`.
            std::int64_t v;
            if (eval_const_nttp(n, v)) {
                out += std::to_string(v);
                return true;
            }
            return false;
        }
        default:
            return false;
    }
}
}  // namespace

// ---------------------------------------------------------------
// #1049 A5 — the one "bare head + `<` + args + `>`" frame.
// See the header for why it takes its spellers as callables rather
// than a `Contract`: three of the five sites it replaces are on the
// registry-key contract and two are on the scope-walk one, and
// merging those is A2.

bool spell_head_verbatim(const Node& n, std::string& out) {
    out.append(n.text.data(), n.text.size());
    return true;
}

const Node& template_id_head_leaf(const Node& head) {
    if (head.kind == NodeKind::QualifiedName
        && !head.children.empty()
        && head.children.back()) {
        return *head.children.back();
    }
    return head;
}

bool spell_template_id(const Node& head_leaf,
                       const std::vector<const Node*>& args,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out) {
    if (!spell_head(head_leaf, out)) return false;
    out += '<';
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i) out += ", ";
        if (!args[i] || !spell_arg(*args[i], out)) return false;
    }
    out += '>';
    return true;
}

bool spell_template_id(const Node& head_leaf, const Node* arg_list,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out) {
    std::vector<const Node*> args;
    if (arg_list) {
        args.reserve(arg_list->children.size());
        for (const auto& c : arg_list->children) args.push_back(c.get());
    }
    return spell_template_id(head_leaf, args, spell_head, spell_arg, out);
}

}  // namespace canonical
