#include "semantics/value_category.h"
#include "semantics/canonical_name.h"
#include "parser/literal_value.h"

#include "semantics/key_id.h"

#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/declaration.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "text_format.h"

#include <cctype>
#include <algorithm>
#include <array>
#include <iostream>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <optional>
#include <string>
#include <cstdlib>
#include <unordered_map>
#include <vector>

namespace canonical {

namespace {
// The enclosing names `spell_owner_class_prefix` collects innermost-first
// and spells outermost-first. Every class argument of a key passes
// through there, so its scratch lists were a heap allocation per spelled
// class ; up to eight names now live on the stack, and a deeper
// chain spills to a vector — same entries, same order.
class OwnerNames {
public:
    void push_back(std::string_view s) {
        if (n_ < kInline) inl_[n_] = s;
        else more_.push_back(s);
        ++n_;
    }
    void clear() {
        n_ = 0;
        more_.clear();
    }
    bool empty() const { return n_ == 0; }
    // Outermost first, each followed by `::`.
    void append_reversed(std::string& out) const {
        for (std::size_t i = n_; i-- > 0;) {
            const std::string_view s = i < kInline ? inl_[i] : more_[i - kInline];
            out.append(s.data(), s.size());
            out += "::";
        }
    }
private:
    static constexpr std::size_t kInline = 8;
    std::array<std::string_view, kInline> inl_;
    std::vector<std::string_view> more_;
    std::size_t n_ = 0;
};
}  // namespace

// #1026 round 2 — the TU ordinal a key must carry for `d`, or 0 for
// "not TU-local". `Declaration::tu_local_index` is #798's stamp and
// covers every entity declared inside an unnamed namespace, however
// deeply nested the NAMESPACES are (symbol_table.cpp walks the chain).
// It stops at a class boundary on purpose, so a class NESTED in a
// TU-local class (`namespace { struct Outer { struct Tok; }; }`) is
// untagged: its Declaration lives in `Outer`'s own per-TU class scope,
// where the visibility filter has nothing to separate. The KEY still
// has to say which TU — otherwise two TUs' `Vec<Outer::Tok>` collapse
// into one instance — so the enclosing CLASS chain is walked here for
// the innermost ordinal.
static std::uint32_t tu_local_ordinal(const ::Declaration& d) {
    if (d.tu_local_index != 0) return d.tu_local_index;
    const Scope* s = d.owning_scope;
    while (s && s->kind == ScopeKind::Class) {
        const ::Declaration* oc = s->owning_decl;
        if (!oc) return 0;
        if (oc->tu_local_index != 0) return oc->tu_local_index;
        s = oc->owning_scope;
    }
    return 0;
}

void spell_member_template_owner_prefix(const ::Declaration* primary,
                                        const ::Declaration* outer_instance,
                                        std::string& out) {
    if (outer_instance && !outer_instance->name.empty()) {
        std::string prefix(outer_instance->name);
        prefix += "::";
        for (const Scope* sc = outer_instance->owning_scope;
             sc && sc->kind == ScopeKind::Class; ) {
            const ::Declaration* up = sc->owning_decl;
            if (!up || up->name.empty() || !up->is_specialization
                || up->name.find('<') == std::string_view::npos) break;
            prefix.insert(0, "::");
            prefix.insert(0, std::string(up->name));
            sc = up->owning_scope;
        }
        out += prefix;
        return;
    }
    OwnerNames owners;
    for (const Scope* s = primary ? primary->owning_scope : nullptr;
         s && s->kind == ScopeKind::Class; ) {
        const ::Declaration* owner = s->owning_decl;
        if (!owner || owner->name.empty()) break;
        owners.push_back(owner->name);
        s = owner->owning_scope;
    }
    owners.append_reversed(out);
}

// Two types local to functions of one spelling are two types: `f(int)` and
// `f(long)` each with an `E`, and one function with an `E` in each of two
// blocks. The first of them is spelled as if it were the only one; a later
// one carries its number.
//
// The name of a function definition: the first child of a constructor and a destructor, which have no type before it.
static const Node* name_slot_of_definition(const Node& fn) {
    const std::size_t at = fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::DtorDef ? 0 : 1;
    return fn.children.size() > 1 ? fn.children[at].get() : nullptr;
}

// The overload: definitions spelled like `fs`'s own (`t<char>` is not `t`)
// before it in its scope. No value for one written outside of the class or
// the namespace, which is no declaration of that scope.
static std::optional<std::size_t> earlier_function_definitions(const Scope& fs) {
    const Node* const own = fs.parent && fs.ast_node ? name_slot_of_definition(*fs.ast_node) : nullptr;
    if (!own) return 0;
    const bool ctor = fs.ast_node->kind == NodeKind::CtorDef;
    for (const auto& entry : fs.parent->by_name) {
        std::size_t before = 0;
        bool here = false;
        for (const ::Declaration* f : entry.second) {
            if (!f || f->kind != DeclKind::Function || !f->ast_node) continue;
            if (f->ast_node == fs.ast_node) { here = true; break; }
            const Node* const name = f->ast_node->kind == (ctor ? NodeKind::CtorDef : NodeKind::FuncDef)
                ? name_slot_of_definition(*f->ast_node) : nullptr;
            if (name && name->text == own->text) ++before;
        }
        if (here) return before;
    }
    return std::nullopt;
}

// Does the class or the namespace that `fs`, a definition written outside of it, belongs to declare another function
// of this name?
static bool is_overloaded_outside_definition(const Scope& fs, std::string_view name) {
    const auto declared = fs.parent->by_name.find(name);
    return declared != fs.parent->by_name.end() && declared->second.size() > 1;
}

// The name of an operator function: `operator+`, `operator const char*`, `operator""_kg`.
static std::string operator_function_name(const Node& name) {
    if (const Node* const to = conv_target_of_operator_name(name)) {
        std::string out = "operator ";
        return spell_conversion_target(*to, out) ? out : std::string();
    }
    if (!name.ud_suffix.empty()) return "operator\"\"" + std::string(name.ud_suffix);
    return std::string(simple_operator_name_text(name));
}

// The block: types of the name declared in scopes of the function before
// `own`, in source order. True when `own` was reached.
static bool count_earlier_local_types(const Scope& s, const Scope& own,
                                      std::string_view name, std::size_t& before) {
    if (&s == &own) return true;
    const auto it = s.by_name.find(name);
    if (it != s.by_name.end()) {
        for (const ::Declaration* t : it->second) {
            if (t && t->kind == DeclKind::Type && t->ast_node
                && (t->ast_node->kind == NodeKind::ClassDecl
                    || t->ast_node->kind == NodeKind::EnumDecl)) {
                ++before;
                break;
            }
        }
    }
    for (const Scope* c : s.children) {
        if (!c || c->kind != ScopeKind::Block) continue;
        if (count_earlier_local_types(*c, own, name, before)) return true;
    }
    return false;
}

bool spell_owner_class_prefix(const ::Declaration& d, std::string& out,
                              bool with_namespace) {
    // Collect enclosing classes innermost-first. A real nested class or
    // enum belongs to its concrete enclosing specialization (#1470).
    // Aliases retain their contract-specific spelling: qualifying an
    // alias such as span<T,N>::element_type can recursively grow keys.
    const bool nested_type_identity = d.ast_node
        && (d.ast_node->kind == NodeKind::ClassDecl || d.ast_node->kind == NodeKind::EnumDecl);
    OwnerNames owners;
    const std::uint32_t tu_local = tu_local_ordinal(d);
    const Scope* s = d.owning_scope;
    while (s && s->kind == ScopeKind::Class) {
        const ::Declaration* oc = s->owning_decl;
        if (!oc || oc->name.empty()) return false;
        if (oc->template_decl_node) return false;   // template primary
        if (oc->name.find('<') != std::string_view::npos) {
            if (!nested_type_identity || !oc->is_specialization || oc->is_dependent) return false;
            owners.push_back(oc->name);
            // A namespace-level instance name already contains its
            // namespace path; nested instances retain a relative key.
            s = oc->owning_scope;
            if (s && s->kind != ScopeKind::Class) s = nullptr;
            continue;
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
    // spellers share (canonical::spell, overload_types.cpp's
    // `spell_tid_canonical`, deduce_types.cpp's `spell_instance_key`), and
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
    // Namespace qualification is derived from declaration identity for
    // std as well as user namespaces (#2308/#2161). Omitting std split
    // written qualified arguments from defaults produced inside std.
    // #3169 — an INLINE or UNNAMED namespace is part of the identity
    // too. Its members are visible in the parent for LOOKUP
    // ([namespace.def]/5-8), but they are distinct entities: `v::S` and
    // `v::v1::S` (inline `v1`), or `::G` and the `G` of an unnamed
    // namespace ([namespace.unnamed]/1: a unique name), are two classes.
    // Skipping those scopes keyed `bx<v::S>` and `bx<v::v1::S>` as ONE
    // instance with ONE static. The qualification is read from the
    // DECLARATION, never from a written qualifier, so `std::x` and
    // `std::__1::x` naming one entity still spell one key. An inline
    // namespace contributes its name; an unnamed one contributes
    // `{anonymous}` (no identifier can spell it), and its per-TU
    // separation stays the TU marker below (#1026): one TU's unnamed
    // namespace is ONE namespace (every block re-opens it, #763).
    const bool is_class_or_enum =
        with_namespace
        && d.ast_node
        && (d.ast_node->kind == NodeKind::ClassDecl
            || d.ast_node->kind == NodeKind::EnumDecl);
    OwnerNames ns;
    if (is_class_or_enum) {
        // `a::g()` and `b::g()`: the namespace of a local type is its
        // function's.
        const Scope* from = s;
        while (from && from->kind != ScopeKind::Namespace && from->kind != ScopeKind::Global)
            from = from->parent;
        for (const Scope* p = from; p && p->kind == ScopeKind::Namespace;
             p = p->parent) {
            if (p->is_unnamed_namespace) {
                ns.push_back("{anonymous}");
                continue;
            }
            if (p->name.empty()) {
                ns.clear();
                break;
            }
            ns.push_back(p->name);
        }
    }
    // #1026 (A8 of #1049) — the TU-LOCAL marker. An unnamed namespace
    // contributes no name, but its members are a DIFFERENT entity in
    // every TU that writes it ([namespace.unnamed]/1 + [basic.link]/4),
    // so under `--program` two TUs that each declare `namespace {
    // struct Tok; }` and use `Vec<Tok>` must mint TWO instances. Before
    // this, the enclosing-namespace walk above skipped the unnamed
    // scope and both TUs keyed the bare `Vec<Tok>`: the second TU's
    // member access missed and lowered to `Placeholder "member is not a
    // data field"`, the issue's exact shape one level down from #989.
    //
    // The ordinal is #798's own stamp, `Declaration::tu_local_index` —
    // the 1-based argv position of the TU the unnamed-namespace member
    // was written in, set in symbol_table.cpp:59/110 for exactly the
    // declarations [namespace.unnamed] makes TU-local. Using THAT and
    // not a fresh notion of "is this under an unnamed namespace" keeps
    // the key in step with the visibility filter `decl_visible_in_tu`
    // that decides which of the two `Tok`s a lookup may even see: a
    // class the filter merges must never key apart. It is a stable
    // ordinal, never a pointer and never a path, so the key is the same
    // in any run with the same argv.
    //
    // Zero means "no TU distinction known", which is EVERY single-TU
    // run — `stamp_tu_index` fires only when `--program` got more than
    // one input (compiler.cpp:809) — so a single-TU key, including
    // every existing golden with an anonymous namespace, is
    // byte-identical to before. All three spellers get the marker
    // because all three reach it through this one helper.
    std::string tu_marker;
    if (is_class_or_enum && tu_local != 0) {
        tu_marker = "$tu";
        tu_marker += std::to_string(tu_local);
        tu_marker += "::";
    }
    // #1459 item 2 — a FUNCTION-LOCAL class has an owner too, and it
    // is its FUNCTION. The two walks above stop dead under a Block
    // scope (a local class has no enclosing CLASS and no reachable
    // NAMESPACE chain), so `struct Match` at global scope and `struct
    // Match` inside `main` both spelled the bare `Match` and a
    // function template called with each filed ONE `commit<Match>`:
    // one body, one parameter type, and the second call bound an
    // unrelated class ("cannot bind a reference to 'Match' to an
    // unrelated class value"). #1454 fixed the local-vs-NAMESPACE half
    // at the RANKER because the two keys already differed there; this
    // is the half where the KEYS collide, so no ranker can see it.
    //
    // The spelling is #1367's, `f()::S`, moved here from
    // lower_collect.cpp (which now asks this helper): the IR class
    // name and the registry key were two hand-rolled answers to one
    // question, and a local class reaching a key is exactly where they
    // have to agree. Under the same `with_namespace` gate as the
    // namespace walk — POSITION decides it, so an ARG takes it and a
    // path component never does — and all three contracts get it
    // through this one helper.
    std::string fn_prefix;
    if (is_class_or_enum) {
        const Scope* fs = nullptr;
        const Scope* innermost = nullptr;
        // Of a lambda that has no closure class yet: its place in the source.
        std::string lambdas;
        for (const Scope* p = d.owning_scope; p; p = p->parent) {
            if (p->kind == ScopeKind::Function) {
                if (!innermost) innermost = p;
                fs = p;
                if (!p->ast_node || p->ast_node->kind != NodeKind::LambdaExpr) break;
                lambdas.insert(0, "lambda$" + std::to_string(p->ast_node->start_loc.line) + "$"
                                      + std::to_string(p->ast_node->start_loc.column) + "()::");
                fs = nullptr;
                continue;
            }
            if (p->kind != ScopeKind::Block && p->kind != ScopeKind::Class) {
                break;                            // namespace / global
            }
        }
        const Node* const name_slot = fs && fs->ast_node ? name_slot_of_definition(*fs->ast_node) : nullptr;
        if (name_slot) {
            const Node& nn = *name_slot;
            std::string fname;
            const NodeKind fn_kind = fs->ast_node->kind;
            const bool dtor = (fn_kind == NodeKind::DtorDef || fn_kind == NodeKind::OutOfLineDtorDef)
                && nn.kind == NodeKind::NameRef && !nn.text.empty() && nn.text[0] != '~';
            if (dtor) fname = "~";
            // A QualifiedName in the name slot ALREADY carries the
            // owner (an out-of-line definition writes it, and so does
            // a member-template INSTANCE: `C::memtpl<int>`), so the
            // enclosing-class walk below must not add it twice.
            bool self_qualified = nn.kind == NodeKind::QualifiedName;
            std::string last;   // `f` of `C::f`
            if (self_qualified) {
                for (const auto& cc : nn.children) {
                    if (!cc) continue;
                    std::string part = cc->kind == NodeKind::OperatorName ? operator_function_name(*cc)
                                                                          : std::string(cc->text);
                    if (part.empty()) continue;
                    if (!fname.empty()) fname += "::";
                    fname += part;
                    last = std::move(part);
                }
            } else if (!nn.text.empty()) {
                fname.append(nn.text.data(), nn.text.size());
                // A member-template INSTANCE's name slot is a plain
                // NameRef whose TEXT is already qualified
                // (`C::memtpl<int>`) — same rule, read off the text.
                if (fname.find("::") != std::string::npos) {
                    self_qualified = true;
                }
            }
            if (fname.empty() && nn.kind == NodeKind::OperatorName) {
                // OperatorName carries no identifier text. Its registered
                // declaration provides the same stable name as lookup,
                // including a closure's operator() (#2254).
                fname = fs->owning_decl ? std::string(fs->owning_decl->name) : operator_function_name(nn);
            }
            // The body of a LambdaExpr as it is written (the closure has a copy of
            // it): the `Cand` of one lambda is not the `Cand` of another.
            if (fname.empty() && fs->ast_node->kind == NodeKind::LambdaExpr
                && fs->ast_node->text.substr(0, 9) == "__lambda_") {
                fname = "$";
                fname += fs->ast_node->text.substr(2);
            }
            if (!fname.empty()) {
                OwnerNames fowners;
                for (const Scope* p = self_qualified ? nullptr : fs->parent;
                     p && p->kind == ScopeKind::Class; p = p->parent) {
                    const ::Declaration* oc = p->owning_decl;
                    if (!oc || oc->name.empty()) { fowners.clear(); break; }
                    fowners.push_back(oc->name);
                }
                fowners.append_reversed(fn_prefix);
                fn_prefix += fname;
                const std::optional<std::size_t> k = earlier_function_definitions(*fs);
                fn_prefix += "()";
                if (k && *k != 0) {
                    fn_prefix += '$';
                    fn_prefix += std::to_string(*k);
                } else if (!k && !last.empty() && is_overloaded_outside_definition(*fs, last)) {
                    // `int A::f(char) {…}` beside `int A::f(int) {…}`: by its place in the source, which every
                    // translation unit agrees on.
                    const SourceLocation& at = fs->ast_node->start_loc;
                    fn_prefix += '$' + std::to_string(at.line) + '$' + std::to_string(at.column);
                }
                fn_prefix += "::";
            }
        }
        fn_prefix += lambdas;
        if (innermost && !fn_prefix.empty()) {
            // The type the block itself declares: `d`, or the local
            // class it is nested in.
            const ::Declaration* local = &d;
            while (local->owning_scope && local->owning_scope->kind == ScopeKind::Class
                   && local->owning_scope->owning_decl) {
                local = local->owning_scope->owning_decl;
            }
            std::size_t block = 0;
            if (local->owning_scope
                && count_earlier_local_types(*innermost, *local->owning_scope, local->name, block)
                && block != 0) {
                fn_prefix.resize(fn_prefix.size() - 2);
                fn_prefix += "$b";
                fn_prefix += std::to_string(block);
                fn_prefix += "::";
            }
        }
    }
    // TU marker, then namespaces outermost-first, then the enclosing
    // function, then the enclosing classes (which under a function
    // scope are the LOCAL classes this one is nested in,
    // `f()::S::Inner`).
    out += tu_marker;
    ns.append_reversed(out);
    out += fn_prefix;
    owners.append_reversed(out);
    return !owners.empty() || !ns.empty() || !tu_marker.empty()
           || !fn_prefix.empty();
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

// #2643 — does a declared type still spell the `auto` placeholder
// anywhere (`auto`, `const auto&`, `auto*`)? Such a slot has no type
// yet, so it has no identity to key.
bool spells_placeholder_type(const Node& n) {
    if (ast_helpers::is_auto_builtin(n)) return true;
    for (const auto& c : n.children) {
        if (c && spells_placeholder_type(*c)) return true;
    }
    return false;
}

// #1029 — the Declaration a HEAD node names. A NameRef carries it
// directly. A QualifiedName is stamped on the QualifiedName NODE by
// the resolver while its leaf NameRef stays UNSTAMPED (`app::NP`
// resolves to `NP@9:3` on the QualifiedName, and the `NP` child has
// no `resolved_decl` at all), so a peel that only ever looked at the
// leaf saw "not an alias" and left `app::NP` in the key while the
// unqualified `NP` peeled — two registry keys for one specialization.
const ::Declaration* head_decl(const Node& n) {
    // LEAF FIRST for a QualifiedName: every shape whose leaf the
    // resolver did stamp keeps its pre-#1029 answer byte for byte. The
    // node's own stamp is a strict WIDENING, reached only where the
    // leaf has none.
    if (n.kind != NodeKind::QualifiedName) return n.resolved_decl;
    const ::Declaration* leaf_d =
        (!n.children.empty() && n.children.back())
            ? n.children.back()->resolved_decl
            : nullptr;
    if (leaf_d) return leaf_d;
    // The widening used to carry a `::std` scope limit (`std::
    // string_view` and friends were keyed under their ALIAS spelling
    // by some consumer, and peeling them re-broke #946's
    // `nested_class_as_template_arg`). That consumer is gone — lifting
    // the limit leaves every unit and std golden's OUTPUT unchanged
    // (the registry KEYS themselves re-spell throughout: `std::string`,
    // `std::string_view`, `std::uint64_t` … arguments now key as their
    // targets) — while the limit
    // itself was a live #1029-gap-2 decoy: the QUALIFIED spelling of a
    // std alias (`std::vector<std::ptrdiff_t>`) kept `std::ptrdiff_t`
    // in the key while the unqualified `ptrdiff_t` inside std/ (and the
    // builtin `long`) peeled, so ONE type filed TWO instances
    // (`vector<std::ptrdiff_t, …>` next to `vector<long int, …>`) and a
    // `{}` argument for the alias-spelled parameter matched neither —
    // #2303. A std alias is an alias like any other ([dcl.typedef]/2);
    // the head of a std CLASS still keeps its unprefixed spelling, which
    // is the namespace walk's own (separate) exclusion above.
    const ::Declaration* d = n.resolved_decl;
    if (!d) return nullptr;
    // NAMESPACE-scope aliases only. A CLASS-scope alias (`struct H {
    // using Q = n::P; };` used as `H::Q`) stays literal here: the
    // scope-walk contract keeps class-scope aliases verbatim (cb105,
    // `Alias::PeelNamespaceScope`), so peeling it in the registry key
    // would make the two contracts disagree — the #1040 shape, which
    // the #1029 review reproduced as a fresh `>>> DRIFT` on
    // `initializer_list<H::Q>` (run/local/989rv-20.in). #1029 needs only
    // the namespace-scope case (`app::NP`).
    if (!d->owning_scope
        || (d->owning_scope->kind != ScopeKind::Namespace
            && d->owning_scope->kind != ScopeKind::Global)) {
        return nullptr;
    }
    return d;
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
// Non-static since #862: overload_types.cpp's `spell_tid_canonical` — the
// OTHER spelling contract — consults the same predicate so the two
// agree on which aliases vanish from a key. See canonical_name.h.
const char kAliasDepthExceeded[] = "<alias-depth-exceeded";

// The name a NameRef / QualifiedName stands on, for the cut's message.
std::string_view cut_name_of(const Node& n) {
    if (n.kind == NodeKind::QualifiedName && !n.children.empty()
        && n.children.back()) {
        return n.children.back()->text;
    }
    return n.text;
}

void spell_alias_depth_marker(const Node& n, std::string& out) {
    out += kAliasDepthExceeded;
    const std::string_view nm = cut_name_of(n);
    if (!nm.empty()) {
        out += ':';
        out.append(nm.data(), nm.size());
    }
    // The DECLARATION's location, not the use's: every use of one alias
    // must reach the same key, and two same-named aliases in different
    // scopes / TUs must not.
    const ::Declaration* d = head_decl(n);
    if (d && d->ast_node) {
        // `@line:col` in decimal — printf-free (w83: the C printf family
        // is a stub under self-interpretation).
        out += '@';
        out += std::to_string(d->ast_node->start_loc.line);
        out += ':';
        out += std::to_string(d->ast_node->start_loc.column);
    }
    out += '>';
}

// time6 — see `SpellMemoScope` in the header.
std::uint64_t g_spell_events = 0;
int g_reductions_in_progress = 0;

void note_spell_event() { ++g_spell_events; }

ReductionInProgress::ReductionInProgress() { ++g_reductions_in_progress; }
ReductionInProgress::~ReductionInProgress() { --g_reductions_in_progress; }

void note_alias_depth_cut(const char* where, std::string_view name) {
    note_spell_event();
    if (!keydbg::enabled()) return;
    std::fprintf(stderr,
                 "[alias-depth] cut in %s on `%.*s` — key spells `%s:…>`\n",
                 where, static_cast<int>(name.size()), name.data(),
                 kAliasDepthExceeded);
}

namespace {

// C-5a (#1193) — the installed node -> instance Declaration map.
// Null until a `canonical::InstanceLookupScope` is alive (see the
// header for why it is installed once for the pipeline rather than
// carried on `Contract`); with it null the leg below is inert, and
// every contract spells what it spelled before C-5a.
struct InstanceLookupState {
    MemberAliasReduceFn reduce = nullptr;
    // #1313 — the alias-TEMPLATE reduction, consulted by
    // `spell_arg_via_hook` for EVERY contract (the CB-212 hook is
    // carried by the registry contract alone).
    ArgAliasReduceFn reduce_arg = nullptr;
    void* ctx = nullptr;
    // mem2 — the installed scope's storage for the trees the two
    // callbacks hand over, and the depth of the engine's spelling
    // entries (`SpellEntry`); see `InstanceLookupScope` in the header.
    std::deque<NodePtr>* owned = nullptr;
    int spell_depth = 0;
};
InstanceLookupState& instance_lookup() {
    // Single-threaded compiler, same note as `alias_expansion_active`.
    static InstanceLookupState s;
    return s;
}

// mem2 — take ownership of a callback's answer; the borrow handed back
// lives until the outermost spelling entry returns (or, outside any
// spelling, until the next pass boundary).
const Node* keep_reduced(InstanceLookupState& env, NodePtr p) {
    if (!p || !env.owned) return nullptr;
    env.owned->push_back(std::move(p));
    return env.owned->back().get();
}

// mem2 — one ENGINE ENTRY: every `spell_impl` and the argument leg
// open one. The outermost one records how many trees the scope owned
// when it began and releases every tree handed over during it when it
// returns — those were consumed inside the spelling (a spelling is a
// string; no node pointer leaves it). Trees owned before the entry
// (a `peel_alias_target` asked outside any spelling) are untouched,
// and a nested entry — including one inside a callback's own
// reduction — releases nothing, so an outer borrow stays valid.
class SpellEntry {
public:
    SpellEntry() : env_(instance_lookup()), owned_(env_.owned) {
        if (env_.spell_depth++ == 0 && owned_) mark_ = owned_->size();
    }
    ~SpellEntry() {
        if (--env_.spell_depth == 0 && owned_ && owned_ == env_.owned
            && owned_->size() > mark_) {
            owned_->erase(owned_->begin()
                              + static_cast<std::ptrdiff_t>(mark_),
                          owned_->end());
        }
    }
    SpellEntry(const SpellEntry&) = delete;
    SpellEntry& operator=(const SpellEntry&) = delete;

private:
    InstanceLookupState& env_;
    std::deque<NodePtr>* owned_;
    std::size_t mark_ = 0;
};

// Does this QualifiedName itself NAME an alias (so the ordinary hop
// loop already knows how to continue through it)? One predicate, two
// readers — the terminal test and the C-5a leg, which must not fire
// on a shape the ordinary peel handles.
bool qname_names_alias(const Node& n) {
    if (n.kind != NodeKind::QualifiedName) return false;
    const ::Declaration* d = head_decl(n);
    return d && d->ast_node
           && (d->ast_node->kind == NodeKind::UsingAliasDecl
               || d->ast_node->kind == NodeKind::TypedefDecl);
}

// C-5a (#1193) — the SYNTACTIC half of the member-expansion identity:
// node KIND and TEXT, children in order. No locations (a substituted
// copy carries the QualifiedName's, not the original's) and, but for an
// alias, no `resolved_decl` (the copy sites are free to drop it, #472), because
// two spellings of the same written type must key alike or a cycle is
// invisible. This spells the ARGUMENTS and the unpinned-head fallback
// of `append_member_expansion_key` below; the HEAD gets its identity
// from the resolver instead (round 5).
bool spell_builtin_type(const Node& n, std::string& out);

void append_member_shape(const Node& n, std::string& out) {
    out += std::to_string(static_cast<int>(n.kind));
    out += ':';
    out += n.text;
    // A type of a class or a block is one per instance: `iterator_traits<__iter>::reference` of
    // `reverse_view<V>` leads to that of `reverse_view<W>`, another `__iter`, for a view of a view,
    // and `iterator<false>` of a `transform_view` to that of the `transform_view` below it.
    const ::Declaration* const named = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    if (named && named->ast_node && named->owning_scope
        && (named->ast_node->kind == NodeKind::ClassDecl || named->ast_node->kind == NodeKind::UsingAliasDecl
            || named->ast_node->kind == NodeKind::TypedefDecl)
        && named->owning_scope->kind != ScopeKind::Namespace && named->owning_scope->kind != ScopeKind::Global) {
        out += '@';
        text_format::append_hex(out, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(named)), 1);
    }
    // c6f1p3 — a literal's VALUE is its identity: the folder builds an
    // `IntegerLit` / `BoolLit` with `int_value` set and `text` EMPTY
    // (fold_constants.cpp `make_int_lit`), so two folded non-type
    // arguments keyed alike whatever their values, and a legitimate
    // recursion over literal NTTP arithmetic (`using type = typename
    // GT<B, A % B>::type;` — Euclid's gcd, whose heads are `GT<12, 18>`,
    // `GT<18, 12>`, `GT<12, 6>`, …) was reported as a cyclic member
    // alias (#1212) at its second step.
    //
    // #2877 — the same hole one payload field over: a WRITTEN `true` /
    // `false` is a `BoolLit` whose value is its `keyword_id`
    // (bool_literal.cpp; `int_value` stays 0), and a builtin type's
    // name is its `keyword_id` plus `type_modifiers` (`text` empty), so
    // `info<int, true>` and `info<long, false>` keyed alike and a
    // partial specialisation of `info` deriving from another `info`
    // instance was reported as a cyclic member alias on its first hop.
    // A bool is spelled by its value (the folder's and the parser's
    // forms key alike), a builtin by its identity (`signed int` is
    // `int`), and every other node by the two id fields that carry its
    // spelling when `text` is empty (`&` / `&&` on a `ReferenceType`,
    // the operator of a `BinaryOp`, a `TokenKw`'s keyword).
    if (n.kind == NodeKind::IntegerLit) {
        out += '#';
        out += std::to_string(n.int_value);
    } else if (n.kind == NodeKind::BoolLit) {
        out += (n.keyword_id == KeywordId::True || n.int_value != 0)
                   ? "#1" : "#0";
    } else if (n.kind == NodeKind::BuiltinType
               && n.keyword_id != KeywordId::Invalid) {
        out += '#';
        if (!spell_builtin_type(n, out)) {
            out += std::to_string(static_cast<int>(n.keyword_id));
        }
    } else {
        if (n.keyword_id != KeywordId::Invalid) {
            out += 'k';
            out += std::to_string(static_cast<int>(n.keyword_id));
        }
        if (n.punct_id != PunctuatorId::Invalid) {
            out += 'p';
            out += std::to_string(static_cast<int>(n.punct_id));
        }
        ast_helpers::append_function_type_flags(n, out);
    }
    out += '(';
    for (const auto& c : n.children) {
        if (c) append_member_shape(*c, out);
        out += ',';
    }
    out += ')';
}

// #1212 — a READABLE spelling of a type node, for the cycle message
// only. Deliberately NOT the canonical speller: it must never re-enter
// the peel it is reporting on, and a diagnostic is allowed to be
// approximate where a key may not be.
void append_member_display(const Node& n, std::string& out) {
    switch (n.kind) {
        case NodeKind::BoolLit:
            // #2877 — a written bool's value is its `keyword_id`; the
            // message spelled `info<int, >` for `info<int, true>`.
            out += (n.keyword_id == KeywordId::True || n.int_value != 0)
                       ? "true" : "false";
            return;
        case NodeKind::IntegerLit:
            if (n.text.empty()) {   // a folded literal: no source text
                out += std::to_string(n.int_value);
                return;
            }
            break;
        case NodeKind::BuiltinType:
            // A builtin's name lives in `keyword_id`, not in `text`
            // (`int` spelled from an empty `text` printed `W<>`).
            if (!spell_builtin_type(n, out)) out += '?';
            return;
        case NodeKind::TemplateId: {
            if (!n.children.empty() && n.children[0]) {
                append_member_display(*n.children[0], out);
            }
            out += '<';
            if (n.children.size() >= 2 && n.children[1]) {
                bool first = true;
                for (const auto& a : n.children[1]->children) {
                    if (!first) out += ", ";
                    first = false;
                    if (a) append_member_display(*a, out);
                }
            }
            out += '>';
            return;
        }
        case NodeKind::QualifiedName: {
            bool first = true;
            for (const auto& c : n.children) {
                if (!first) out += "::";
                first = false;
                if (c) append_member_display(*c, out);
            }
            return;
        }
        case NodeKind::PointerType:
            if (!n.children.empty() && n.children[0]) {
                append_member_display(*n.children[0], out);
            }
            out += '*';
            return;
        default:
            if (!n.text.empty()) {
                out.append(n.text.data(), n.text.size());
            } else if (!n.children.empty() && n.children[0]) {
                append_member_display(*n.children[0], out);
            }
            return;
    }
}

// One expansion in progress: its re-entry IDENTITY (the key) and the
// readable spelling #1212's message names it by.
struct ActiveMemberExpansion {
    std::string ident;
    std::string display;
};

// The expansions in progress, by that identity. See the header.
std::vector<ActiveMemberExpansion>& member_expansion_active() {
    static std::vector<ActiveMemberExpansion> active;
    return active;
}

// #1212 — the cycles seen so far, in source order of first sighting,
// deduplicated by the re-entry identity (one ill-formed alias reported
// once however many spellings walk into it).
std::vector<MemberAliasCycleReport>& member_alias_cycle_store() {
    static std::vector<MemberAliasCycleReport> reports;
    return reports;
}

std::vector<std::string>& member_alias_cycle_seen() {
    static std::vector<std::string> seen;
    return seen;
}

// C-5a (#1193) round 5 — the Declaration a `Head::member`'s HEAD
// names. Appendix §1 measured the pin on all 906 terminal
// QualifiedNames of the speller corpus: the TemplateId itself carries
// no `resolved_decl`, but its head NameRef resolves to the PRIMARY
// class template. That Declaration IS the head's identity — `a::Tr`
// and `b::Tr` are two Declarations spelling one text.
const ::Declaration* member_head_decl(const Node* head) {
    if (!head) return nullptr;
    if (head->resolved_decl) return head->resolved_decl;
    if (head->kind == NodeKind::TemplateId && !head->children.empty()
        && head->children[0]) {
        return head->children[0]->resolved_decl;
    }
    return nullptr;
}

// C-5a (#1193) round 5 — THE re-entry identity of a `Head::member`
// expansion, used by `MemberExpansionGuard` below.
//
//   key := "M(" <head> "::" <member> ")"
//
// <head> is the head's IDENTITY, not its text: the Declaration the
// resolver pinned the head template to, plus the SHAPE of its
// arguments (the arguments are what tells a 12-deep chain from a
// cycle — see the header). Round 4 keyed the whole node by text and
// made `a::Tr<char>::pointer` and `b::Tr<char>::pointer` ONE
// expansion, so a legitimate 4-hop chain through same-named templates
// in two namespaces was cut 82 times (run/local/1193rv-nsshadow.in).
// Keying the head by Declaration also makes the QUALIFIED and the
// unqualified spelling of one template key alike, which is the
// property the cut needs.
//
// FALLBACK, when the head carries no pin at all: the qualified TEXT —
// every component the source wrote before the member, so a namespace
// qualifier that IS present still separates two heads. Never the bare
// head text alone, which is exactly the collision above. A fallback
// key can still collide with another unqualified same-named head; the
// cost of that is a lost reduction (the guard answers nullptr and the
// key keeps its alias-vocabulary spelling), never a wrong type.
// #1213 — `out` gets the key; the return value says whether the key
// IDENTIFIES the head. `false` means the fallback below would have had
// to key on the head's BARE text (no pin, no qualifier), which is the
// one spelling two different templates can share (`a::Tr` and `b::Tr`
// both written unqualified): the guard refuses such an expansion
// instead, because a colliding key is a FALSE cycle — and since #1212
// a false cycle is a compile error, not a lost reduction.
bool append_member_expansion_key(const Node& qname, std::string& out) {
    const std::size_t n = qname.children.size();
    bool keyed = true;
    out += "M(";
    const Node* head = (n >= 2) ? qname.children[n - 2].get() : nullptr;
    if (const ::Declaration* hd = member_head_decl(head)) {
        // The head Declaration's IDENTITY, spelled `D0x<hex address>` —
        // the bytes `%p` printed on the host, without the C printf
        // family (w83, driver-rung mechanism 17: under cpplet
        // `snprintf` is a `throw 0;` stub, and this key is built on
        // every `typename Head<args>::member` reduction). Valid within
        // one run, as `%p` was; Declaration carries no serial.
        out += "D0x";
        text_format::append_hex(
            out, static_cast<std::uint64_t>(
                     reinterpret_cast<std::uintptr_t>(hd)),
            1);
        out += '<';
        for (std::size_t i = 1; i < head->children.size(); ++i) {
            if (head->children[i]) {
                append_member_shape(*head->children[i], out);
            }
            out += ',';
        }
        out += '>';
    } else {
        // FALLBACK. Measured on the unit corpus (a temporary counter,
        // appendix §11): 120 of 1589 inputs reach it at all, every one
        // of them a std-including program, and the shape is the one
        // the loop below this guard's call site names — a
        // namespace-qualified spelling (`std::chrono::milliseconds::
        // rep`) whose MIDDLE components the resolver leaves unpinned.
        // Those carry their qualifier in the text, so the round-4
        // collision (a BARE head name shared by two namespaces) cannot
        // reach this arm: all 1469 other inputs, both cycle probes,
        // the 12-deep chain and the two-namespace pin take it zero
        // times.
        //
        // #1213 — and that shape is exactly what the fallback is
        // allowed to key: a qualifier the source WROTE separates two
        // heads. A BARE head (nothing before it in the path) does not,
        // so the key is reported as NOT identifying and the guard
        // refuses to use it.
        // #1622 — a QUALIFIED head spliced in whole (`typename C::dur`
        // with `C = O<long>::I`, so the head is the QualifiedName
        // `O<long>::I` and the path has two components) carries the
        // same written qualifier as the flat `O<long>::I::dur`, and
        // its shape below spells all of it.
        // #3263 — likewise a member TEMPLATE's specialisation spliced
        // in whole (`O<int>::K<char>::dur`, whose head is the TemplateId
        // `K<char>` named by the QualifiedName `O<int>::K`): the written
        // qualifier is the template name's.
        keyed = (n >= 3)
                || (head && head->kind == NodeKind::QualifiedName
                    && head->children.size() >= 2)
                || (head && head->kind == NodeKind::TemplateId
                    && !head->children.empty() && head->children[0]
                    && head->children[0]->kind == NodeKind::QualifiedName
                    && head->children[0]->children.size() >= 2);
        out += 'T';
        for (std::size_t i = 0; i + 1 < n; ++i) {
            if (qname.children[i]) append_member_shape(*qname.children[i], out);
        }
    }
    out += "::";
    if (n != 0 && qname.children.back()) out += qname.children.back()->text;
    out += ')';
    return keyed;
}

// C-5a (#1193) — THE LEG. `qn` is a `Head::member` QualifiedName that
// does not itself name an alias; when `Head` is a CONCRETE class
// TemplateId, ask the environment to reduce the member through the
// primary's body and return the member alias's TARGET, so the caller
// keeps peeling and the key spells the member's TYPE
// (`reverse_iterator<char*>`) instead of the instance's alias
// vocabulary (`reverse_iterator<allocator_traits<allocator<char>>::
// pointer>`).
//
// ONE callback answers, and that is deliberate (canonical_name.h): the
// member alias lives in the PRIMARY's body and the head carries the
// arguments, so no instance is needed — and none may be REQUESTED,
// because a speller that materialises is a speller that changes the
// program it only describes (#1040). Round 1's second callback looked
// a materialised instance up and answered 0 of 61 063 leg calls; it is
// deleted, so the engine now has no registry-facing door at all.
// c6f1p round 4 — does `head` NAME a class, directly or through any
// number of alias / typedef hops? The hops are `peel_alias_target`'s
// own (its #1325 terminal arm stops on the pinned class NAME a chain
// like `using K = Clk;` ends on; a QualifiedName terminal such as
// `using K = ::Clk;` is returned as is), so there is no second alias
// walker here. A class TEMPLATE-ID terminal (`using V = Vec<int>;`) is
// not a class NAME and keeps the TemplateId path below.
bool head_names_class(const Node& head) {
    auto is_class = [](const ::Declaration* d) {
        return d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl;
    };
    // A QUALIFIED head pinned to the class on the node itself: read the
    // pin directly — `head_decl`'s widening is namespace-scope only, so
    // a class-scope pin (`std::chrono::system_clock::duration` spliced
    // in whole) never reaches it, and a CLASS pin there is exactly the
    // direct case. So is the one an alias names (`using NI = Al::N;`).
    auto names_class = [&](const Node& n) {
        return is_class(head_decl(n))
            || (n.kind == NodeKind::QualifiedName && is_class(n.resolved_decl));
    };
    if (names_class(head)) return true;
    const Node* peeled = peel_alias_target(head);
    return peeled && (peeled->kind == NodeKind::NameRef || peeled->kind == NodeKind::QualifiedName)
        && names_class(*peeled);
}

const Node* instance_member_alias_target(const Node& qn) {
    InstanceLookupState& env = instance_lookup();
    if (!env.reduce) return nullptr;
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) {
        return nullptr;
    }
    const Node* leaf = qn.children.back().get();
    if (!leaf || leaf->kind != NodeKind::NameRef || leaf->text.empty()) {
        return nullptr;
    }
    const Node* headn = qn.children[qn.children.size() - 2].get();
    // c6f1p — a head that names a CLASS is the `Class::member` shape
    // with nothing to substitute: `Clk::dur`, or `system_clock::
    // duration` filled into `time_point<Clock, Duration = typename
    // Clock::duration>`. It is the class the head NAMES that decides,
    // not the spelling (round 4): `K::dur` over `using K = Clk;` (or
    // `typedef Clk K;`, `using K2 = K;`, `ns::K`) is the same member
    // through the same class, so it takes the same leg — before, only
    // a head pinned DIRECTLY to the class reduced, and `H<Clk::dur>` /
    // `H<K::dur>` were filed as two instances of one type. A QUALIFIED
    // head (`ns::Clk2::dur`) carries its pin on the QualifiedName node
    // itself; `head_decl` reads either. The environment declines for a
    // class template, a class nested in one, or a local class — the
    // member alias there is not concrete as written — and the caller
    // refuses a result that still carries an unbound parameter, as for
    // every other head.
    // (A QualifiedName head whose last component is a TemplateId —
    // `__detail::alloc_pointer<A>` — is the TemplateId shape below,
    // with its dependence check; only a NAME ends here.)
    if (headn && headn->kind == NodeKind::QualifiedName
        && !headn->children.empty() && headn->children.back()
        && headn->children.back()->kind == NodeKind::NameRef
        && head_names_class(*headn)) {
        return keep_reduced(env, env.reduce(env.ctx, qn));
    }
    // A namespace-qualified head (`__detail::alloc_pointer<A>::type`)
    // hangs its TemplateId off a QualifiedName component; the
    // TemplateId is what names the instance.
    if (headn && headn->kind == NodeKind::QualifiedName
        && !headn->children.empty()) {
        headn = headn->children.back().get();
    }
    // #1496 — a head that NAMES an alias of a class TemplateId
    // (`string::const_iterator` over `using string = basic_string<
    // char>;` — std/regex's `sub_match<string::const_iterator>`) is the
    // same `Inst::member` shape one alias hop away, and the reducer
    // already peels exactly that hop (`milliseconds::rep`). Declining
    // here left the QualifiedName on its PRIMARY pin (`const_iterator`
    // in `basic_string`'s body, whose target `const_pointer` is
    // dependent), so the key kept the alias vocabulary and a DECOY
    // `sub_match<basic_string<char, …>::const_iterator>` was filed next
    // to `sub_match<const char*>` — with every member of the decoy
    // `basic_string<…::const_iterator::value_type, …>` it spells
    // untyped. The dependence verdict is taken on the PEELED head, so
    // an alias to a still-dependent TemplateId (`using S = Str<C>;
    // S::x` inside a primary) declines exactly as a dependent
    // TemplateId head does below.
    // A MIDDLE component of a namespace-qualified spelling (`ns::pmr::
    // string::const_iterator`) carries no pin — the resolver pins the
    // QualifiedName, its FIRST component and its leaf only — so the
    // engine cannot peel it; the environment re-derives it by the
    // written path starting from the scope that owns the FIRST
    // component's pin (the root only for a `::`-qualified path; no
    // pin, no reduction — the `milliseconds::rep` arm of
    // instantiate_members.cpp's `try_reduce_qname_member`), and what such a
    // path reaches is a namespace-scope name, never a primary's own
    // parameter. The caller still refuses a result that carries an
    // unbound one.
    // So with the last name of a qualified head: `typename A::s` where `A` is
    // `V<int>::N`.
    const Node* const written = qn.children[qn.children.size() - 2].get();
    if (headn && headn->kind == NodeKind::NameRef && !head_decl(*headn)
        && (headn == written ? qn.children.size() >= 3 : written->children.size() >= 2)) {
        return keep_reduced(env, env.reduce(env.ctx, qn));
    }
    // c6f1p — the leaf of a namespace-qualified head, pinned to (an
    // alias of) a class: the same leg as above.
    if (headn && headn->kind == NodeKind::NameRef
        && head_names_class(*headn)) {
        return keep_reduced(env, env.reduce(env.ctx, qn));
    }
    if (headn && headn->kind == NodeKind::NameRef) {
        const Node* peeled = peel_alias_target(*headn);
        // #3264 — an alias of a class NESTED in an instance (`using NP
        // = V<int>::N;` then `NP::it`) is the `Inst::Nested::member`
        // shape one alias hop away, which the reducer reads through the
        // nested-class walk: before, this leg declined it (the target is
        // no TemplateId), the key spelled the alias out as `V<int>::N::
        // it` and filed `Box<V<int>::N::it>` beside `Box<int>`. A target
        // still naming a parameter declines exactly as a dependent
        // TemplateId head does below; a reduction that does not decide
        // keeps the spelling (`keep_reduced`).
        if (peeled && peeled->kind == NodeKind::QualifiedName
            && std::any_of(peeled->children.begin(), peeled->children.end(),
                           [](const NodePtr& c) {
                               return c && c->kind == NodeKind::TemplateId;
                           })) {
            if (subtree_has_unbound_template_param(*peeled)) return nullptr;
            return keep_reduced(env, env.reduce(env.ctx, qn));
        }
        // #1945 — `using It = decltype(v.begin());`, then `It::value_type`: the
        // reducer reads the class the operand has.
        if (peeled && peeled->kind == NodeKind::DecltypeExpr) {
            if (subtree_has_unbound_template_param(*peeled)) return nullptr;
            return keep_reduced(env, env.reduce(env.ctx, qn));
        }
        if (!peeled || peeled->kind != NodeKind::TemplateId) return nullptr;
        headn = peeled;
    }
    // `decltype(o.begin())::dt`, as an alias template leaves it.
    if (headn && headn->kind == NodeKind::DecltypeExpr) {
        return subtree_has_unbound_template_param(*headn)
            ? nullptr : keep_reduced(env, env.reduce(env.ctx, qn));
    }
    if (!headn || headn->kind != NodeKind::TemplateId) return nullptr;
    // A DEPENDENT head is the PRIMARY's own body — `allocator_traits<
    // Allocator>::pointer` before substitution. Peeling there would
    // bake an unbound parameter into a key; it stops exactly as it
    // does today, and a primary's alias is never spelled into a key.
    if (subtree_has_unbound_template_param(*headn)) return nullptr;

    // No cut here. The recursion this leg can start closes INSIDE the
    // environment's expansion — `A<int>::x` reduces to `B<int>::y`
    // reduces to `A<int>::x` — and the round-4 trace shows the engine
    // is re-entered exactly ONCE and never returns, so a guard here
    // can never see the cycle. It sits at the point both routes home
    // pass through instead (the expansion's own tail recursion, and a
    // spelling that peels its way back): `MemberExpansionGuard`, held
    // by instantiate_members.cpp's `try_reduce_qname_member`.
    return keep_reduced(env, env.reduce(env.ctx, qn));
}

}  // namespace

const Node* peel_alias_target(const Node& head, bool* depth_exceeded) {
    // `plain`: hops from an alias to what it is written as. A chain of
    // them ends, so its bound is that of the other readers of types
    // (#2794); `peel` counts the hops to members of instances.
    int peel = 0, plain = 0;
    const Node* cur = &head;
    while (cur
           && (cur->kind == NodeKind::NameRef
               || cur->kind == NodeKind::QualifiedName)) {
        // #1325 — THE CHAIN'S TERMINAL IS A CLASS NAME. `using L = SA;`
        // hands this loop a NameRef TARGET, and a NameRef target is
        // never terminal below (it "keeps chasing"), so the next round
        // asked `SA` for an alias target, found a ClassDecl, and fell
        // out of `if (!tgt) return nullptr` — the WHOLE peel failed and
        // every contract kept the alias spelling. The key of `Box<L>`
        // was `Box<L>`, so `using L = S; using M = S;` filed TWO
        // instances of ONE type in a single TU, and under `--program`
        // two TUs whose unnamed-namespace `L`s name two DIFFERENT
        // TU-local classes filed ONE (`$tuN::` lives on the class
        // declaration, and no class reached the key at all — #1026).
        // A non-class target already stopped here by node kind (`using
        // MyInt = int;` is a BuiltinType, `std::string` a TemplateId);
        // only the bare class NAME had no terminal arm. Narrow on
        // purpose: a pinned Class/EnumDecl only, and only after at
        // least one hop, so a head that is not an alias still declines
        // exactly as before.
        if (cur != &head && cur->kind == NodeKind::NameRef) {
            if (const ::Declaration* td = head_decl(*cur)) {
                if (td->ast_node
                    && (td->ast_node->kind == NodeKind::ClassDecl
                        || td->ast_node->kind == NodeKind::EnumDecl)) {
                    return cur;
                }
            }
        }
        // #1029 — a QUALIFIED alias spelling (`app::NP`) is stamped on
        // the QualifiedName node, not on its leaf; `head_decl` reads
        // whichever of the two the resolver filled in.
        const ::Declaration* hd = head_decl(*cur);
        // #1204 — the pin is OPTIONAL for a QualifiedName. `Inst::
        // member` (`A<int>::x`, `allocator_traits<allocator<char>>::
        // pointer` written out) carries no pin at all: the member
        // alias lives at CLASS scope and the #1029 widening is
        // namespace-scope only, so `head_decl` answers null. Returning
        // here — which is what the code did before #1204, ahead of the
        // leg the comment below describes — left the ENTRY shape of
        // the C-5a leg unreachable and the key on the instance's alias
        // vocabulary (`Box<A<int>::x>` instead of `Box<int*>`). A
        // NameRef with no pin still stops: the leg reduces `Head::
        // member` shapes only.
        const Node* tgt = nullptr;
        if (hd && hd->ast_node) {
            const Node& ad = *hd->ast_node;
            if (ad.kind == NodeKind::UsingAliasDecl
                && ad.children.size() >= 2) {
                tgt = ad.children[1].get();
            } else if (ad.kind == NodeKind::TypedefDecl
                       && ad.children.size() >= 2) {
                tgt = ad.children[0].get();
            }
        } else if (cur->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        // C-5a (#1193) — the ENTRY shape of the same leg: a
        // QualifiedName that names no alias at all may still be
        // `Inst::member` (the substituted body carries
        // `__detail::alloc_pointer<allocator<char>>::type` written
        // out, not the `pointer` NameRef that named it). `head_decl`
        // answers null for it — the member alias lives at CLASS scope
        // and the #1029 widening is namespace-scope only — so without
        // this the key keeps the instance's alias vocabulary.
        // C-5a — try the LEG before the alias pin. A member alias of a
        // class template is pinned to the PRIMARY's declaration, whose
        // target (`typename __detail::alloc_size_type<Alloc>::type`)
        // is dependent and stops the peel; the instance's arguments
        // are right here in the head, and reducing with them is the
        // answer the retired reducers gave.
        bool leg_fired = false;
        if (cur->kind == NodeKind::QualifiedName) {
            if (const Node* m = instance_member_alias_target(*cur)) {
                tgt = m;
                leg_fired = true;
            }
        }
        if (!tgt) return nullptr;
        // C-5 — THE CUT, and it is now loud. Tested HERE, after the
        // hop's own target is in hand, so it fires only when the chain
        // really is still an alias with somewhere to go; a chain that
        // ends on a class name or an unbound parameter returns the same
        // nullptr it always did, with the flag untouched.
        if (peel >= 4 || plain >= 16) {
            note_alias_depth_cut("peel_alias_target",
                                 cut_name_of(*cur));
            if (depth_exceeded) *depth_exceeded = true;
            return nullptr;
        }
        if (subtree_has_unbound_template_param(*tgt)) return nullptr;
        // C-5a (#1193) — before calling a QualifiedName target
        // terminal, resolve it through the INSTANCE its head names:
        // `using pointer = typename allocator_traits<A>::pointer;`
        // grafted into `basic_string<char, …>` is CONCRETE, and the
        // instance's own scope holds `pointer`'s target. Each such
        // resolution is a hop and spends the same budget.
        while (tgt->kind == NodeKind::QualifiedName) {
            const Node* member = instance_member_alias_target(*tgt);
            if (!member) break;
            if (peel >= 4) {
                note_alias_depth_cut("peel_alias_target",
                                     cut_name_of(*tgt));
                if (depth_exceeded) *depth_exceeded = true;
                return nullptr;
            }
            ++peel;
            if (subtree_has_unbound_template_param(*member)) return nullptr;
            tgt = member;
            leg_fired = true;
        }
        // C-5a — the member's TYPE is terminal, whatever its node kind.
        // Peeling on is what the three retired reducers never did, and
        // measurement says why: `allocator_traits<A>::size_type`
        // reduces to the NameRef `size_t`, whose own target is
        // `decltype(sizeof(0))` — a node no contract can spell, so the
        // whole spelling failed and the arg fell back to the literal
        // `size_type` (`numeric_limits<size_type>`,
        // `allocation_result<int*, size_type>`; 10 unit captures).
        if (leg_fired) return tgt;
        // A QualifiedName target keeps chasing (`using NP = app::NP;`
        // over `namespace app { using NP = lib::Box<N1>; }`) only when
        // it too names an alias; otherwise it IS the terminal shape.
        if (tgt->kind != NodeKind::NameRef && !qname_names_alias(*tgt)) {
            return tgt;
        }
        cur = tgt;
        ++plain;
    }
    return nullptr;
}

// The cycle cut declared in canonical_name.h. One process-wide stack
// of the alias Declarations whose targets are currently being spelled
// / reduced; re-entering one is refused so the inner site falls back
// to the literal alias name.
namespace {
std::vector<const ::Declaration*>& alias_expansion_active() {
    // Single-threaded compiler — see the note in canonical_name.h.
    static std::vector<const ::Declaration*> active;
    return active;
}
}  // namespace

AliasExpansionGuard::AliasExpansionGuard(const ::Declaration* alias_decl) {
    if (!alias_decl) {
        // Nothing to key on — and, at every call site, nothing that can
        // expand either (canonical_name.h). Enter without recording.
        entered_ = true;
        return;
    }
    std::vector<const ::Declaration*>& active = alias_expansion_active();
    if (std::find(active.begin(), active.end(), alias_decl)
        != active.end()) {
        return;
    }
    decl_ = alias_decl;
    entered_ = true;
    active.push_back(decl_);
}

AliasExpansionGuard::~AliasExpansionGuard() {
    if (!decl_) return;
    alias_expansion_active().pop_back();
}

// C-5a (#1193) — the member-expansion cycle cut. See canonical_name.h
// for what the key is: the head's Declaration IDENTITY plus the shape
// of its arguments and the member name.
MemberExpansionGuard::MemberExpansionGuard(const Node& qname) {
    std::string ident;
    const bool keyed = append_member_expansion_key(qname, ident);
    std::string display;
    append_member_display(qname, display);
    std::vector<ActiveMemberExpansion>& active = member_expansion_active();
    // #1213 — an UNKEYABLE head (no pin and no qualifier the source
    // wrote) would be keyed on its bare text, which two same-named
    // templates in two namespaces share. Refuse the expansion instead
    // of keying on that: the cost is one lost reduction (the key keeps
    // the alias spelling, exactly as it did before C-5a), where the
    // cost of the collision would be a WRONG cycle — and, since #1212,
    // a wrong compile error. Loud under CPPLET_DBG_KEYS=1.
    if (!keyed) {
        cycle_ = true;
        note_spell_event();
        if (keydbg::enabled()) {
            std::fprintf(stderr,
                         "[instance-member] refused `%s` at %u:%u — the "
                         "head carries no declaration pin and no written "
                         "qualifier, so its re-entry key would be bare "
                         "text (#1213); no reduction, key keeps the alias "
                         "spelling\n",
                         display.c_str(), qname.start_loc.line,
                         qname.start_loc.column);
        }
        return;
    }
    auto at = std::find_if(active.begin(), active.end(),
                           [&ident](const ActiveMemberExpansion& a) {
                               return a.ident == ident;
                           });
    if (at != active.end()) {
        cycle_ = true;
        // #1212 — a re-entry on the SAME `Head::member` identity means
        // the alias's target chain leads back to the alias: the
        // program is ill-formed ([temp.alias]; clang says "no type
        // named 'x' in 'A<int>'"). Before #1212 the cut was silent and
        // the program RAN. Report it once per identity; the pipeline
        // drains the store into the Diagnostics sink, so the TU is
        // rejected at the next segment gate and nothing lowers or runs
        // on it.
        std::vector<std::string>& seen = member_alias_cycle_seen();
        if (std::find(seen.begin(), seen.end(), ident) == seen.end()) {
            seen.push_back(ident);
            std::string chain;
            for (auto it = at; it != active.end(); ++it) {
                chain += it->display;
                chain += " -> ";
            }
            chain += display;
            MemberAliasCycleReport rep;
            rep.message = "cyclic member alias `" + display
                          + "`: its target chain returns to itself ("
                          + chain + ")";
            rep.line = qname.start_loc.line;
            rep.column = qname.start_loc.column;
            member_alias_cycle_store().push_back(std::move(rep));
        }
        note_spell_event();
        if (keydbg::enabled()) {
            std::fprintf(stderr,
                         "[instance-member] cycle cut on `%s` at %u:%u — "
                         "that shape is already expanding; key keeps the "
                         "alias spelling\n",
                         display.c_str(), qname.start_loc.line,
                         qname.start_loc.column);
        }
        return;
    }
    active.push_back({std::move(ident), std::move(display)});
    entered_ = true;
}

const std::vector<MemberAliasCycleReport>& member_alias_cycles() {
    return member_alias_cycle_store();
}

void clear_member_alias_cycles() {
    member_alias_cycle_store().clear();
    member_alias_cycle_seen().clear();
}

MemberExpansionGuard::~MemberExpansionGuard() {
    if (entered_) member_expansion_active().pop_back();
}

// C-5a (#1193) — see canonical_name.h. Saves and restores, so a
// nested pipeline (`--program`'s per-TU runs) cannot leave a dead
// SymbolTable installed.
namespace {
std::uint64_t g_pass_generation = 1;
}  // namespace

InstanceLookupScope::InstanceLookupScope(MemberAliasReduceFn reduce,
                                         ArgAliasReduceFn reduce_arg,
                                         void* ctx) {
    InstanceLookupState& s = instance_lookup();
    prev_reduce_ = s.reduce;
    prev_reduce_arg_ = s.reduce_arg;
    prev_ctx_ = s.ctx;
    prev_owned_ = s.owned;
    prev_depth_ = s.spell_depth;
    s.reduce = reduce;
    s.reduce_arg = reduce_arg;
    s.ctx = ctx;
    s.owned = &owned_;
    s.spell_depth = 0;
    ++g_pass_generation;
}


InstanceLookupScope::~InstanceLookupScope() {
    InstanceLookupState& s = instance_lookup();
    s.reduce = prev_reduce_;
    s.reduce_arg = prev_reduce_arg_;
    s.ctx = prev_ctx_;
    s.owned = prev_owned_;
    s.spell_depth = prev_depth_;
    ++g_pass_generation;
}

void release_instance_lookup_pass() {
    ++g_pass_generation;
    InstanceLookupState& s = instance_lookup();
    if (s.owned && s.spell_depth == 0) s.owned->clear();
}

std::uint64_t instance_lookup_pass_generation() { return g_pass_generation; }

NodePtr reduce_arg_in_environment(const Node& arg) {
    InstanceLookupState& s = instance_lookup();
    if (!s.reduce_arg) return nullptr;
    return s.reduce_arg(s.ctx, arg);
}

namespace {

bool spell_builtin_type(const Node& n, std::string& out) {
    // Delegate to `keyword_spelling` (parser/ast.cpp) so the
    // canonical key covers the full set of builtin keywords —
    // `wchar_t`, `char8_t`, `char16_t`, `char32_t`, plus the
    // arithmetic primitives. The earlier 9-entry switch in the
    // duplicate spell helpers silently mis-keyed instances whose
    // template arg used `wchar_t`-family types.
    if (n.keyword_id == KeywordId::Invalid) return false;   // no identity to spell
    const std::string_view kw = keyword_spelling(n.keyword_id);
    if (kw.empty()) return false;
    // w12-r3 — spell the IDENTITY, not the keyword run: `signed int`
    // and `int` are one type, so one key (ast.h).
    const std::uint8_t m =
        builtin_identity_modifiers(n.keyword_id, n.type_modifiers);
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
bool spell_impl(const Node& n, std::string& out, const Contract& c,
                Pos pos);

// Address and reference NTTPs name an entity. Use its declaration's
// scope, so qualified and unqualified spellings share an identity and
// same-named objects in different namespaces never share an instance.
// #3174 — every scope that makes the entity a DIFFERENT one is spelled
// ([temp.type]/1.4: same entity, same argument): an inline namespace
// by its name and an unnamed one as `{anonymous}`, as
// `spell_owner_class_prefix` qualifies a class (#3169), so `&v::x`
// and `&v::v1::x`, or `&::g` and an unnamed namespace's `g`, key
// apart; and an enclosing plain CLASS, whose scope has no
// `Scope::name` (that is a namespace's), so `&S::m`, `&T::m` and a
// namespace's `&m` no longer spell one `&m`. A member of a class template's
// instance is spelled with the instance when the ENTITY is the argument, a
// function or what `&` or a reference parameter names (`is_entity`):
// `&W<int>::f` and `&W<char>::f` are two functions. Its VALUE leaves the
// instance out: a static member of an instance names a PER-INSTANCE constant,
// and where the folder cannot reduce one (`std::ratio`'s `num`, a constexpr
// call) its own `using type = ratio<num, den>;` keyed `ratio<ratio<1,
// 1000>::num, …>`, whose `type` keyed one level deeper, without end. That
// shape is the C-4 refusal's (instantiate_keys.cpp), and stays as it was. A
// pattern's member has no instance to name; the path as written does.
bool spell_value_entity(const Node& n, std::string& out, bool is_entity = false) {
    const Declaration* d = n.resolved_decl;
    if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
        && n.children.back()) d = n.children.back()->resolved_decl;
    if (!d || (d->kind != DeclKind::Variable && d->kind != DeclKind::Function)
        || d->is_dependent) return false;
    is_entity = is_entity || d->kind == DeclKind::Function;
    std::vector<std::string_view> owners;
    std::string local;
    for (const Scope* s = d->owning_scope; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams || s->kind == ScopeKind::Global)
            continue;
        // Local entities need a lexical identity even in unnamed blocks.
        if (s->kind == ScopeKind::Block || s->kind == ScopeKind::Function) {
            if (!d->ast_node) return false;
            local = "$local" + std::to_string(d->ast_node->tu_order) + "::";
            break;
        }
        if (s->kind == ScopeKind::Class) {
            const ::Declaration* oc = s->owning_decl;
            if (oc && !oc->name.empty() && !oc->template_decl_node
                && !oc->is_template && !oc->is_specialization
                && !oc->is_dependent
                && oc->name.find('<') == std::string_view::npos) {
                owners.push_back(oc->name);
            } else if (is_entity) {
                if (!oc || !oc->is_specialization || oc->is_dependent
                    || oc->name.find('<') == std::string_view::npos) return false;
                owners.push_back(oc->name);
                // The name of an instance has its namespace in it.
                if (!oc->owning_scope || oc->owning_scope->kind != ScopeKind::Class) break;
            }
            continue;
        }
        if (s->is_unnamed_namespace) {
            owners.push_back("{anonymous}");
            continue;
        }
        if (!s->name.empty()) owners.push_back(s->name);
    }
    out += local;
    const std::uint32_t tu = tu_local_ordinal(*d);
    if (tu) out += "$tu" + std::to_string(tu) + "::";
    for (std::size_t i = owners.size(); i-- > 0;) {
        out.append(owners[i].data(), owners[i].size());
        out += "::";
    }
    out.append(d->name.data(), d->name.size());
    return true;
}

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
// #1346 — and the HEAD of a TemplateId that is itself an argument.
// That head names the argument's own type, so its identity is the
// declaration's, not the caller's spelling; every other head is a
// component of the enclosing key and stays bare.
bool pos_takes_ns_prefix(Pos pos) {
    return pos == Pos::Arg || pos == Pos::ArgHead;
}

// #405 / A3 — does a QualifiedName at this position spell its full
// `a::b::c` path, or only its leaf? See `Contract::Path`.
bool path_spells_full(const Contract& c, Pos pos) {
    switch (c.path) {
        case Contract::Path::Full:     return true;
        case Contract::Path::LeafHead: return pos != Pos::Head;
        case Contract::Path::LeafHeads:
            // #1346 — `ArgHead` IS a head, so `LeafHeads` truncates it
            // exactly as it truncates `PathFirst`.
            return pos != Pos::Head && pos != Pos::PathFirst
                   && pos != Pos::ArgHead;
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

Contract registry_key(const target::TargetInfo& ti) {
    Contract c;
    c.target_info = &ti;
    c.alias = Contract::Alias::PeelAny;
    c.defaults = Contract::Defaults::AsWritten;
    c.qualify_owner_class = true;
    c.qualify_namespace = true;
    return c;
}

Contract scope_walk_path(const target::TargetInfo& ti) {
    Contract c = registry_key(ti);
    // cb105 / a09d620: a class-scope alias keeps its literal name in a
    // scope-walk path component. Wired by A2 (#1049): overload_types.cpp's
    // `spell_tid_canonical` runs the engine under this preset.
    c.alias = Contract::Alias::PeelNamespaceScope;
    return c;
}

Contract as_registered(const target::TargetInfo& ti, Contract::Path path, bool strip_defaults) {
    Contract c = registry_key(ti);
    // #405 asked for `Alias::PeelNone` here: the key had to reproduce
    // the string the registry filed, ALIAS NAMES INCLUDED. The reason
    // was never that an alias name is part of type identity — it is
    // not — but that the instance's alias could not be PEELED: inside
    // an instantiated body a `using key = long;` NameRef reached the
    // speller still marked dependent / unresolved, so `peel_alias_
    // target` bottomed out and a peeling contract spelled a DIFFERENT
    // string than the one `materialize_one` had filed. Keeping the
    // name was the only way both sides agreed.
    //
    // That reason is GONE since C-1a/C-2 of docs/design/consolidation/
    // instance-aliases.md (`mark_dependent_aliases`, the resolver
    // clearing the stale flag in instances, `try_reduce_qname_member`
    // chasing alias→alias): an instance's alias NameRef now resolves
    // to a concrete alias declaration and `registry_key()` peels it,
    // so BOTH sides spell the peeled target and the divergence the
    // datum papered over cannot arise.
    //
    // C-3 (#1175, 2026-09-05) MEASURED the flip and found 7 of 1923
    // captures moving — all improvements or diagnostic-only — which
    // is not byte-identity, so a MEASUREMENT step could not retire it.
    // This step (2026-09-05) is the laddered key-move that does: the
    // enumerator is deleted, every one of this step's EIGHT moves
    // (1567 unit + 373 std captures; zero exit codes, zero keys
    // removed, +4 `swap<T>` instances) is explained in the landing
    // message, and the real one is pinned as a test of the NEW
    // behaviour (tests/unit/tree_interp/peelnone_pair_swap_via_
    // container_alias.in: `pair::swap` recursing into itself on the
    // prefix because `std::swap(first, p.first)` never resolved) next
    // to the filed-key CONTRACT pin tests/unit/instantiations/
    // peelnone_class_alias_key.in (identical on both binaries by
    // design). What the peel buys:
    // a class-scope alias in an instance key spells its TARGET
    // (`Outer::M<key>` → `Outer::M<long int>`, `duration<rep, period>`
    // → `duration<long long int, ratio<1, 1000000000>>`), so the
    // receiver-key rungs that used to MISS now hit, the `const CharT*`
    // argument of `basic_string::append` stops materialising a
    // spurious `basic_string` temporary, and four `swap<…>` calls
    // resolve instead of staying generic. `[key-stat]` unmoved on all
    // three probes; no golden moved.
    // Evidence: run/local/peelnone-appendix.md (this step),
    // run/local/1175-appendix.md §1 (C-3's measurement).
    //
    // #946 stays and is now the datum's only survivor: with the peel
    // on, an alias whose target cannot be reached (a DEPENDENT alias,
    // or one whose chase bottoms out) still falls through to the
    // enclosing-class prefix leg, and its key must stay the bare name
    // the registry filed (the cb105 contract).
    c.prefix_real_class_only = true;
    c.path = path;
    c.defaults = strip_defaults ? Contract::Defaults::Strip
                                : Contract::Defaults::AsWritten;
    return c;
}

// #1049 A4 — overload_types.cpp's `spell_tid_canonical_fill_defaults` and
// `_arg_strip_filled`: the scope-walk contract plus the CB-135
// receiver-key retry policy. `Path::LeafHead` is the "receiver's own
// head is keyed bare, nested heads keep their path" rule those copies
Contract scope_walk_fill(const target::TargetInfo& ti) {
    Contract c = scope_walk_path(ti);
    c.defaults = Contract::Defaults::Fill;
    c.fill_gap = Contract::FillGap::StopAtFirstGap;
    c.path = Contract::Path::LeafHead;
    c.truncated_leaf = Contract::TruncatedLeaf::Respell;
    return c;
}

Contract scope_walk_strip(const target::TargetInfo& ti) {
    Contract c = scope_walk_path(ti);
    c.defaults = Contract::Defaults::Strip;
    return c;
}

// #1049 A4 — lookup.cpp's `spell_type_canonical_with_defaults`
// (CB-T4.5). Registry key, verbatim leaf head at EVERY TemplateId
// depth, fill at every depth, and the one fallback the copy had: a
// head with no resolved primary spells plainly.
Contract lookup_fill(const target::TargetInfo& ti) {
    Contract c = registry_key(ti);
    c.defaults = Contract::Defaults::Fill;
    c.fill_gap = Contract::FillGap::Exact;
    c.head_verbatim = true;
    c.path = Contract::Path::LeafHeads;
    return c;
}

// #1049 A4 — ir/lower_type.cpp's
// `canonicalize_template_id_with_defaults`. The copy filled the TOP
// level only and handed every arg to the plain CB-212-hooked
// `spell_arg` (`DefaultsAt::TopOnly`); A9b retired that datum on a
// byte-identical 1492-unit + 230-std capture A/B, so the fill now
// acts at every depth here too.
Contract ir_fill(const target::TargetInfo& ti) {
    Contract c = registry_key(ti);
    c.defaults = Contract::Defaults::Fill;
    c.fill_gap = Contract::FillGap::Exact;
    c.head_verbatim = true;
    c.path = Contract::Path::LeafHead;
    return c;
}

// #1049 A4 — ir/lower_type.cpp's
// `canonicalize_template_id_strip_filled` + `spell_arg_strip_filled`
// (CB-167), which are ONE contract split over two functions: the
// top-level args are all kept (`spell_canonical` registers a class
// instance by walking the primary's full parameter list), only the
// recursion strips; the head is verbatim, truncated to the leaf at the
// top and kept whole (`std::allocator<int>`) below; an unusable head
// fails at the top and spells plainly below.
Contract ir_strip(const target::TargetInfo& ti) {
    Contract c = registry_key(ti);
    c.defaults = Contract::Defaults::Strip;
    c.head_verbatim = true;
    c.path = Contract::Path::LeafHead;
    return c;
}

bool spell(const Node& n, const Contract& c, std::string& out, Pos pos) {
    return spell_impl(n, out, c, pos);
}

namespace {

// time6 — the memo behind `SpellMemoScope` (canonical_name.h).
struct SpellMemo {
    std::unordered_map<std::uint64_t, std::pair<bool, std::string>> spelled;
    // A null entry is a remembered "no reduction".
    std::unordered_map<std::uint64_t, NodePtr> reduced;
    // H3 root 1 — which ranking this is (`spell_memo_scope_id`).
    std::uint64_t id = 0;
};
SpellMemo* g_spell_memo = nullptr;
std::uint64_t g_spell_memo_ids = 0;

bool spell_memo_verify() {
    static const bool v = [] {
        const char* e = std::getenv("CPPLET_SPELL_MEMO_VERIFY");
        return e && *e == '1';
    }();
    return v;
}

// The memo's answers are a function of the AST and the declarations
// only while no guard or reduction state is live.
bool spell_memo_usable() {
    return g_spell_memo && g_reductions_in_progress == 0
           && alias_expansion_active().empty()
           && member_expansion_active().empty();
}

[[noreturn]] void spell_memo_mismatch(const char* what, const Node& n) {
    std::cerr << "internal error: time6 spell memo disagrees (" << what
              << ") on node serial "
              << static_cast<unsigned long long>(n.serial) << " at "
              << static_cast<std::size_t>(n.start_loc.line) << ':'
              << static_cast<std::size_t>(n.start_loc.column) << '\n';
    std::abort();
}

// The environment's alias-template reduction of `a`, through the memo
// when it is usable. The returned tree is borrowed: from the scope's
// `owned` store (released by the outermost spelling entry, as before)
// or from the memo (released when the memo scope closes).
const Node* reduce_arg_memo(InstanceLookupState& env, const Node& a,
                            const target::TargetInfo& ti) {
    if (!spell_memo_usable()) {
        return keep_reduced(env, env.reduce_arg(env.ctx, a));
    }
    auto it = g_spell_memo->reduced.find(a.serial);
    if (it != g_spell_memo->reduced.end()) {
        if (spell_memo_verify()) {
            NodePtr again = env.reduce_arg(env.ctx, a);
            std::string s1, s2;
            if (bool(again) != bool(it->second)
                || (again
                    && (spell_impl(*again, s1, registry_key(ti), Pos::Arg)
                            != spell_impl(*it->second, s2, registry_key(ti),
                                          Pos::Arg)
                        || s1 != s2))) {
                spell_memo_mismatch("reduce_arg", a);
            }
        }
        return it->second.get();
    }
    const std::uint64_t events = g_spell_events;
    NodePtr r = env.reduce_arg(env.ctx, a);
    if (g_spell_events != events) return keep_reduced(env, std::move(r));
    const Node* p = r.get();
    g_spell_memo->reduced.emplace(a.serial, std::move(r));
    return p;
}

}  // namespace

SpellMemoScope::SpellMemoScope() {
    if (g_spell_memo) return;
    g_spell_memo = new SpellMemo();
    g_spell_memo->id = ++g_spell_memo_ids;
    owner_ = true;
}

SpellMemoScope::~SpellMemoScope() {
    if (!owner_) return;
    delete g_spell_memo;
    g_spell_memo = nullptr;
}

std::uint64_t spell_event_count() { return g_spell_events; }

std::uint64_t spell_memo_scope_id() {
    return g_spell_memo ? g_spell_memo->id : 0;
}

bool spell_state_quiescent() {
    return g_reductions_in_progress == 0
           && alias_expansion_active().empty()
           && member_expansion_active().empty();
}

bool spell(const Node& n, std::string& out, const target::TargetInfo& ti) {
    if (instance_lookup().spell_depth != 0 || !spell_memo_usable()) {
        return spell_impl(n, out, registry_key(ti), Pos::Arg);
    }
    auto it = g_spell_memo->spelled.find(n.serial);
    if (it != g_spell_memo->spelled.end()) {
        if (spell_memo_verify()) {
            std::string again;
            const bool ok = spell_impl(n, again, registry_key(ti), Pos::Arg);
            if (ok != it->second.first || again != it->second.second) {
                spell_memo_mismatch("spell", n);
            }
        }
        out += it->second.second;
        return it->second.first;
    }
    const std::uint64_t events = g_spell_events;
    std::string mine;
    const bool ok = spell_impl(n, mine, registry_key(ti), Pos::Arg);
    out += mine;
    if (g_spell_events == events) {
        g_spell_memo->spelled.emplace(n.serial,
                                      std::make_pair(ok, std::move(mine)));
    }
    return ok;
}

namespace {
bool spell_impl(const Node& n, std::string& out, const Contract& c,
                Pos pos);

// The alias peel, gated by the contract. `PeelNamespaceScope` peels
// only an alias declared at namespace or global scope, because a
// CLASS-scope alias names a member of the instance the scope walk is
// about to enter and its member keys use the alias spelling (cb105 —
// the owning-scope test is the whole gate, see the LANDMINE comment
// in overload_types.cpp). There is no third answer: `Alias::PeelNone` was
// retired 2026-09-05 (the `as_registered()` preset was its only user
// — the reason it existed is written there), so every contract peels
// at least the namespace-scope aliases.
//
// #1306 / #1307 — the cb105 rule is a PATH rule and is gated on the
// POSITION the alias occupies. A class-scope alias in a scope-walk
// path component (`container<int>::const_iterator`, `Pos::Head` /
// `PathFirst` / `PathRest`) names a MEMBER of the instance the walk
// is about to enter, and `walk_chain` reaches that member by its
// name — peeling it there is the a09d620 regression. In an ARGUMENT
// position the same alias is a TYPE, and the registry filed the
// instance under the peeled type — `Holder<int>`, never
// `Holder<value_type>` (#1307: `typedef T value_type; Holder<value_
// type> held;` in a class template); `Box<__lambda_4>`, never
// `Box<L>` for a block-scope `using L = decltype([](int x) {…});`
// (#1306) — so a contract that kept the alias literal there asked for
// a key nobody filed and lived on the retry ladder, which does NOT
// recover every shape: `h.template as<value_type>()` and `BL::sget()`
// through `using BL = Box<L>;` were `method not found` / `call target
// unresolved` traps (the two pins the review added). Every contract
// peels in `Pos::Arg`; the owning-scope gate stays for the path
// positions. (The `--program` twin of the closure shape, two TUs each
// with a `Box<L>` over a closure in an anonymous namespace, is a
// DIFFERENT bug — #1312, the by-name `operator()` binding.)
const Node* peel_under(const Node& head, const Contract& c, Pos pos,
                       bool* depth_exceeded = nullptr) {
    if (c.alias == Contract::Alias::PeelNamespaceScope
        && pos != Pos::Arg) {
        const ::Declaration* d = head_decl(head);
        if (!d || !d->ast_node || !d->owning_scope) return nullptr;
        if (d->owning_scope->kind != ScopeKind::Namespace
            && d->owning_scope->kind != ScopeKind::Global) {
            return nullptr;
        }
    }
    return peel_alias_target(head, depth_exceeded);
}

// Spell a single template-arg, consulting the contract's CB-212
// reduce hook first.
// Returning the reduced shape's spelling on a successful
// reduction; otherwise spells the verbatim arg. The reduced shape
// is recursively passed through the same hook so a chain of
// alias-template reductions inside one arg (`vector<remove_
// cvref_t<int>>` inside `ref_view<remove_cvref_t<…>>`) keeps
// reducing.
// #2607 — an alias whose target is a non-dependent `decltype` the
// reduce hook could not answer (`using R = decltype(g(0));` for `auto
// g(int)`, asked by the first `instantiate_all` round, before the
// resolver pins the call), directly or through an alias-template id
// whose type-id is one (`using R = r<int>;` for `template<class T>
// using r = decltype(f(T{}));`): the type has no identity YET.
// Spelling the alias's NAME instead — the attempt-and-rollback
// fallback — filed a decoy `sel<R>` from the primary, so `sel<R>::v`
// read the primary while `sel<decltype(g(0))>` (whose spelling fails
// the same way and is asked again once the call is pinned) read
// `sel<S>`. In an argument position the alias is now spelled through
// that `decltype` or not at all — no identity, exactly like the
// `decltype` it names. Returns the `decltype` (the alias target, or the
// alias-template id's reduction), null for any other target.
//
// Only an alias NAME takes this route: a directly written alias-
// template id (`class = sel_t<U, Ts...>`, #2150) keeps its literal
// fallback in `spell_arg_via_hook` — refusing it there left a SFINAE
// default with no instance key, and its call unresolved.
const Node* pending_decltype_target(const Node& tgt, Pos pos,
                                    const Contract& c) {
    if (pos != Pos::Arg) return nullptr;
    const Node* t = &tgt;
    if (t->kind == NodeKind::TemplateId) {
        InstanceLookupState& env = instance_lookup();
        if (!env.reduce_arg) return nullptr;
        t = reduce_arg_memo(env, *t, *c.target_info);
        if (!t) return nullptr;
    }
    if (t->kind != NodeKind::DecltypeExpr
        || subtree_has_unbound_template_param(*t)) {
        return nullptr;
    }
    return t;
}

bool spell_arg_via_hook(const Node& a, std::string& out,
                        const Contract& c, Pos pos = Pos::Arg) {
    // #1313 — the ENVIRONMENT's alias-template reduction, ahead of the
    // contract's own hook and available to EVERY contract. Before it,
    // `remove_cv_t<const char>` reduced to `char` only where a CB-212
    // hook was carried (the registry path), so the scope walk and the
    // as-registered key asked for the verbatim alias spelling and
    // missed the filed `initializer_list<char>`. Same recursion rule
    // as the hook leg below: the replacement is spelled THROUGH this
    // function so a nested alias-template arg keeps reducing.
    SpellEntry entry;
    if (InstanceLookupState& env = instance_lookup(); env.reduce_arg) {
        if (const Node* reduced = reduce_arg_memo(env, a, *c.target_info)) {
            const std::size_t pre = out.size();
            if (spell_impl(*reduced, out, c, pos) && out.size() > pre) {
                return true;
            }
            out.resize(pre);
        }
    }
    return spell_impl(a, out, c, pos);
}

// The base of `cls` that is an instance of the template of the pattern `owner`,
// as `cls` writes it: `W<int>` for `struct D : W<int>`, also through other
// bases.
constexpr int kMaxBaseDepth = 64;
bool spell_base_of_template(const ::Declaration& cls, const ::Declaration& owner,
                            std::string& out, const Contract& c, int depth = 0) {
    if (depth == kMaxBaseDepth || !cls.ast_node || cls.ast_node->kind != NodeKind::ClassDecl)
        return false;
    std::vector<const Node*> types;
    const auto visit = [&](const Node& list) {
        for (const auto& b : list.children)
            if (b && b->kind == NodeKind::BaseSpec)
                types.push_back(b->children.empty() ? nullptr : b->children[0].get());
    };
    visit(*cls.ast_node);
    for (const auto& part : cls.ast_node->children)
        if (part && part->kind == NodeKind::BaseSpecList) visit(*part);
    if (types.size() != cls.bases.size()) return false;
    for (std::size_t i = 0; i < types.size(); ++i) {
        const ::Declaration* const base = cls.bases[i];
        if (!base || !types[i]) continue;
        if (base == &owner || base == owner.specialization_of)
            return spell_arg_via_hook(*types[i], out, c);
        if (!base->is_template) {
            if (spell_base_of_template(*base, owner, out, c, depth + 1)) return true;
            continue;
        }
        std::vector<Scope*> instances;
        class_template_base_instance_scopes(&cls, base, instances);
        for (const Scope* s : instances)
            if (s->owning_decl
                && spell_base_of_template(*s->owning_decl, owner, out, c, depth + 1)) return true;
    }
    return false;
}

// What the qualifier `n` ends in names, `D` in `n::D::f`: the resolver pins the
// first component and the whole.
const ::Declaration* qualifier_decl(const Node& n) {
    const ::Declaration* d = nullptr;
    for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
        const Node* const part = n.children[i].get();
        if (!part || part->kind != NodeKind::NameRef) return nullptr;
        if (part->resolved_decl) {
            d = part->resolved_decl;
            continue;
        }
        const auto* const named = d && d->introduced_scope
            ? d->introduced_scope->find_direct(part->text) : nullptr;
        if (!named || named->size() != 1) return nullptr;
        d = named->front();
    }
    return d;
}

// `&D::f` with `struct D : W<int>`, where `f` is still the one of the pattern
// `W`: the function `W<int>::f`.
bool spell_inherited_member(const Node& n, std::string& out, const Contract& c) {
    const ::Declaration* d = head_decl(n);
    if (!d) d = n.resolved_decl;
    if (n.kind != NodeKind::QualifiedName || !d || !d->owning_scope
        || d->owning_scope->kind != ScopeKind::Class) return false;
    const ::Declaration* const owner = d->owning_scope->owning_decl;
    if (!owner || !owner->template_decl_node) return false;
    const ::Declaration* cls = qualifier_decl(n);
    std::string base;
    // `D::P::f` with `using P = W<int>;`
    for (int hop = 0; cls && cls->ast_node && hop < 4; ++hop) {
        const Node* const target = ast_helpers::alias_target_of(*cls->ast_node);
        if (!target) break;
        const ::Declaration* const named = target->kind == NodeKind::TemplateId
            ? (target->children.empty() || !target->children[0] ? nullptr : head_decl(*target->children[0]))
            : head_decl(*target);
        if (target->kind == NodeKind::TemplateId) {
            if (named != owner && (!named || named != owner->specialization_of)) return false;
            if (!spell_arg_via_hook(*target, base, c)) return false;
            break;
        }
        cls = named;
    }
    if (base.empty() && (!cls || cls == owner || !spell_base_of_template(*cls, *owner, base, c)))
        return false;
    out += base;
    out += "::";
    out.append(d->name.data(), d->name.size());
    return true;
}

// The function, the variable or the member that `n` names as an argument. A
// function is its address (`is_entity`: the caller has written the `&`).
bool spell_argument_entity(const Node& n, std::string& out, const Contract& c,
                           bool is_entity) {
    const ::Declaration* d = head_decl(n);
    if (!d) d = n.resolved_decl;
    const bool function = d && d->kind == DeclKind::Function;
    std::string name;
    if (!spell_value_entity(n, name, is_entity)
        && !((is_entity || function) && spell_inherited_member(n, name, c))) return false;
    if (function && !is_entity) out += '&';
    out += name;
    return true;
}

// ---------------------------------------------------------------
// #1049 A4 — the default-arg legs. Everything below reproduces one
// of the six hand-rolled fill/strip copies; which copy each datum
// came from is on the `Contract` field that selects it.

// The contract with every A4 datum cleared: what a copy fell back to
// when its own leg could not run. Alias
// policy, qualification and the CB-212 hook are NOT part of the
// default-arg question and carry through unchanged.
Contract base_of(const Contract& c) {
    Contract b = c;
    b.defaults = Contract::Defaults::AsWritten;
    b.head_verbatim = false;
    b.path = Contract::Path::Full;
    b.truncated_leaf = Contract::TruncatedLeaf::Verbatim;
    return b;
}

// `Defaults::Strip`'s predicate. A9 retired
// `Contract::strip_filled_set`: the arg the registry keyed WITHOUT is
// the one `build_mapping` flagged, so the flag is the predicate, and
// the instantiator's live pointer-set of appended TemplateIds
// (CB-201(a)) added nothing the corpus can see.
bool arg_is_default_filled(const Node& a, const Contract& c) {
    (void)c;
    return a.is_default_filled_arg;
}

// The head spelling the five IR heads and lookup.cpp's fill used:
// raw text, no alias peel and no #657/#989 prefix. `Contract::Path`
// decides leaf-vs-whole-chain exactly as it does for a spelled head.
// Writes nothing unless it succeeds.
// #1346 — spell the head of an ARGUMENT TemplateId from its
// DECLARATION: `<enclosing namespaces>::<enclosing classes>::<name>`,
// replacing whatever path the argument was written with. Only the
// ARG-head position asks (`Pos::ArgHead`); everywhere else a head is a
// component of the enclosing key and keeps its historical bare/verbatim
// spelling.
//
// It REPLACES rather than prepends because the written path is not a
// reliable prefix of the canonical one: `namespace A { template <class
// T> using AliasB = B::Thing<T>; }` substitutes the body as written
// INSIDE `A`, so the head arrives as the QualifiedName `B::Thing` —
// prepending `A::B::` would spell `A::B::B::Thing`.
//
// Declining (returning false) leaves the caller's existing leg
// untouched, and it declines on purpose in three cases:
//   * the head does not resolve to a real class / enum declaration —
//     an alias template the CB-212 hook could not reduce keeps the
//     name the registry filed (#946);
//   * `spell_owner_class_prefix` refuses the owner chain (a template
//     primary or an instance as the owner — its own #657 narrowing);
//   * the derived prefix is EMPTY. Global scope needs none, and the
//     real `::std` is excluded from the namespace walk by scope
//     identity (#1025), so a `std::vector<int>` argument keeps the
//     written `std::vector` head it has always had. That leaves the
//     bare-vs-qualified std asymmetry open — the SAME scope limit
//     `spell_owner_class_prefix` documents, not a new one.
bool spell_arg_head_from_decl(const Node& head, std::string& out,
                              const Contract& c) {
    if (!c.qualify_namespace || !c.qualify_owner_class) return false;
    const ::Declaration* d = head_decl(head);
    if (!d || !d->ast_node || d->name.empty()) return false;
    if (d->ast_node->kind != NodeKind::ClassDecl
        && d->ast_node->kind != NodeKind::EnumDecl) {
        return false;
    }
    std::string prefix;
    if (!spell_owner_class_prefix(*d, prefix, /*with_namespace=*/true)) {
        return false;
    }
    if (prefix.empty()) return false;
    out += prefix;
    out.append(d->name.data(), d->name.size());
    return true;
}

// #1459 item 1 — the same rule for a NON-template class ARGUMENT
// written as a PATH (`NBox<Inner::Match>`).
//
// `Pos::Arg` reaches the declaration-derived #657/#989 prefix only in
// the NameRef leg, i.e. only when the argument is a BARE name. Written
// as a QualifiedName the argument fell through to the component loop,
// which spells `Pos::PathFirst` / `Pos::PathRest` and by the position
// rule takes no namespace half — the written path IS the qualification
// there. So `namespace out_a { struct Inner { struct Match { … }; };
// NBox<Inner::Match> f(); }` and an `out_b` twin both filed ONE
// `NBox<Inner::Match>`, while `NBox<out_a::Inner::Match>` written from
// outside filed the real key: the qualification of a class argument
// was a property of the SPELLING. That is #1346 one shape down (a
// class-NESTED non-template class instead of a namespace-scope
// template), and the answer is the same — spell the argument from its
// DECLARATION, through the one shared prefix helper, so the two
// spellings agree by construction.
//
// It REPLACES the written path for the reason #1346 gives: the path is
// not a reliable prefix of the canonical one (`using O = Outer;
// O::Inner`, or a path written from inside a nested namespace).
//
// The declaration is read here rather than through `head_decl`: that
// helper answers an ALIAS question (#1029) and deliberately refuses a
// QualifiedName-node pin whose declaration is not at namespace scope —
// which is EVERY class-nested type, the whole subject of this leg. The
// resolver stamps a qualified path on the QualifiedName NODE and
// leaves its leaf NameRef unstamped (#1172), so both are consulted,
// leaf first, exactly as the `TruncatedLeaf::Respell` branch does.
//
// Declines — leaving the written path untouched — on every shape
// `spell_arg_head_from_decl` declines on: a path that resolves to no
// real class / enum (an alias, a dependent `T::type`), an owner chain
// `spell_owner_class_prefix` refuses (a template primary or a
// materialised INSTANCE: `Outer<int>::In` keeps its historical
// bare-owner key), and an empty derived prefix (global scope and the
// real `::std`, the #1025 scope limit).
bool spell_arg_path_from_decl(const Node& qn, std::string& out,
                              const Contract& c) {
    if (!c.qualify_namespace || !c.qualify_owner_class) return false;
    if (qn.kind != NodeKind::QualifiedName || qn.children.empty()) {
        return false;
    }
    const Node* leaf = qn.children.back().get();
    if (!leaf || leaf->kind != NodeKind::NameRef) return false;
    const ::Declaration* d = leaf->resolved_decl;
    if (!d) d = qn.resolved_decl;
    if (!d || d->name.empty() || !d->ast_node) return false;
    if (d->ast_node->kind != NodeKind::ClassDecl
        && d->ast_node->kind != NodeKind::EnumDecl) {
        return false;
    }
    if (!decl_takes_owner_prefix(*d, c)) return false;
    std::string prefix;
    if (!spell_owner_class_prefix(*d, prefix, /*with_namespace=*/true)) {
        return false;
    }
    if (prefix.empty()) return false;
    out += prefix;
    out.append(d->name.data(), d->name.size());
    return true;
}

bool spell_head_verbatim_leg(const Node& head, std::string& out,
                             const Contract& c, Pos head_pos) {
    // #1346 — the ARG-head rule is a HEAD rule and applies to the
    // verbatim-head contracts too: they must spell the same string the
    // registry filed, or every lookup through them misses.
    // #1347 — and it is NOT gated on `Contract::Path` any more. The
    // truncation `Path::LeafHeads` performs drops a WRITTEN
    // qualification; the declaration-derived prefix is the head's
    // IDENTITY, and lookup.cpp's fill (the only `LeafHeads` preset)
    // exists to spell the string the registry filed. Declining it
    // there left `struct DT : ::ns::TB<int>`'s base-instance probe
    // (`instantiated_base_scope`, lookup.cpp) asking for `TB<int>`
    // while the registry held `ns::TB<int>` — the divergence the #1346
    // review filed as its note 2, universal once the key moved.
    if (head_pos == Pos::ArgHead
        && spell_arg_head_from_decl(head, out, c)) {
        return true;
    }
    if (head.kind == NodeKind::NameRef) {
        out.append(head.text.data(), head.text.size());
        return true;
    }
    if (head.kind != NodeKind::QualifiedName || head.children.empty()) {
        return false;
    }
    if (!path_spells_full(c, head_pos)) {
        const Node* leaf = head.children.back().get();
        if (!leaf || leaf->kind != NodeKind::NameRef) return false;
        out.append(leaf->text.data(), leaf->text.size());
        return true;
    }
    std::string scratch;
    for (std::size_t i = 0; i < head.children.size(); ++i) {
        const Node* comp = head.children[i].get();
        if (!comp || comp->kind != NodeKind::NameRef) return false;
        if (i) scratch += "::";
        scratch.append(comp->text.data(), comp->text.size());
    }
    out += scratch;
    return true;
}

// The primary template's `TemplateParamList` behind a TemplateId
// head. A9 retired `Contract::FillHead` onto lookup.cpp's answer: a
// QualifiedName's OWN `resolved_decl` is consulted first and its leaf
// second, because a class-NESTED head pins the PATH node and leaves
// the leaf NameRef unpinned (#1172). That subsumes overload_types.cpp's
// leaf-only rule, and lower_type.cpp's extra `DeclKind::Type` filter
// asked a question about the DECLARATION, not about what the primary
// of a head is.
const Node* fill_param_list(const Node& head, const Contract& c) {
    (void)c;
    const ::Declaration* d = nullptr;
    if (head.kind == NodeKind::NameRef) {
        d = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty() && head.children.back()) {
        d = head.resolved_decl;
        if (!d) d = head.children.back()->resolved_decl;
    }
    if (d && d->specialization_of) d = d->specialization_of;
    if (!d || !d->template_decl_node) return nullptr;
    const Node& td = *d->template_decl_node;
    if (td.kind != NodeKind::TemplateDecl || td.children.empty()
        || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    return td.children[0].get();
}

// #1228 — a floating literal's VALUE identity (a FloatLit argument,
// `double_nttp<2.5>`, C++20 [temp.param]/6).
// w83: spelled as the value's IEEE BIT PATTERN (`0f` + 16 hex digits),
// injective by construction and printf-free — under self-interpretation
// `snprintf` is a `throw 0;` stub and std/charconv's `to_chars(double)`
// is lossy (#1961), so a decimal spelling there could merge two keys.
// The `0f` prefix cannot collide with an integer argument's decimal
// spelling. The value only: the TYPE is the caller's question (#2604).
void spell_float_literal_value(const Node& n, std::string& out) {
    static_assert(sizeof(n.float_value) == sizeof(std::uint64_t),
                  "FloatLit value is an IEEE double");
    out += "0f";
    // #2300 T5 — a literal of a soft format (x87 `long double`, binary128,
    // binary16) is keyed by its exact value in that format: two values
    // one binary64 cannot tell apart are two arguments. #2605: by that
    // value ALONE, as `same_float_literal_value` compares it — its
    // binary64 reading is a by-product (a source literal's is the
    // spelling's, a folded one's the value's, and the two can differ by
    // a double rounding).
    if (n.float_ext()) {
        out += "x";
        text_format::append_hex(out, n.float_ext_se(), 4);
        text_format::append_hex(out, n.float_ext_sig(), 16);
        // binary128's high word (#2300 T6 S4); a format of at most 64
        // digits keeps its key as it was
        if (n.float_ext_sig_hi()) text_format::append_hex(out, n.float_ext_sig_hi(), 16);
        return;
    }
    text_format::append_hex(
        out, __builtin_bit_cast(std::uint64_t, n.float_value), 16);
}

// #2604 — [temp.type]/2: a floating argument of a PLACEHOLDER parameter
// (`auto`, `decltype(auto)`, `C auto`) keeps its own type, so its
// identity is that type AND its value: `nt<1.0f>` and `nt<1.0>` are two
// arguments though their values are equal, and so are `nt<1.0L>` and
// `nt<1.0f128>` on a target where both are binary128. The type is the
// literal's (its suffix's keyword, as `floating_literal_kind_of` reads
// it), spelled as `spell_integral_nttp` spells an integral one. A fixed
// floating parameter's argument is converted to that type and is not
// spelled here.
bool spell_float_literal_typed(const Node& lit, std::string& out) {
    Node as_type;
    as_type.kind = NodeKind::BuiltinType;
    as_type.keyword_id = lit.keyword_id;
    as_type.type_modifiers = lit.type_modifiers & kTypeModLong;
    std::string name;
    if (!spell_builtin_type(as_type, name)) return false;
    out += '(';
    out += name;
    out += ')';
    spell_float_literal_value(lit, out);
    return true;
}

// #2605 — any floating constant argument, not only a literal (`nt<-0.5f>`,
// `nt<vf>`): its value folded to a FloatLit of its type
// (`fold_floating_constant`), the node the argument is replaced by in the
// tree, so a key spelled before that rewrite and one spelled after agree.
bool spell_typed_float_nttp(const Node& arg, std::string& out,
                            const target::TargetInfo& ti) {
    const Node* lit = &arg;
    while (lit->kind == NodeKind::ParenExpr && !lit->children.empty()
           && lit->children[0]) {
        lit = lit->children[0].get();
    }
    if (lit->kind == NodeKind::FloatLit) {
        if (!lit->ud_suffix.empty()) return false;
        return spell_float_literal_typed(*lit, out);
    }
    const NodePtr folded = semantics::fold_floating_constant(arg, ti);
    return folded && spell_float_literal_typed(*folded, out);
}

// #2605 — [temp.arg.nontype]/1: a FIXED floating parameter's argument is
// converted to the parameter's type, so its identity is that converted
// value (`S<1.0>` is `S<1.0L>` for `template<long double D>`; `S<vf>` is
// `S<0.5f>`), spelled as a literal of the parameter's type would be.
bool spell_fixed_float_nttp(const Node& arg, const Node& param, std::string& out,
                            const target::TargetInfo& ti) {
    if (param.kind != NodeKind::TemplateNonTypeParam || param.children.empty()
        || !param.children[0] || !semantics::is_floating_nttp_type(*param.children[0], ti))
        return false;
    const NodePtr folded = semantics::fold_floating_constant_as(arg, *param.children[0], ti);
    if (!folded) return false;
    spell_float_literal_value(*folded, out);
    return true;
}

const Node* reduced_binding_step(const Node& t, const target::TargetInfo& ti);
bool eval_const_nttp(const Node& n, std::int64_t& out, const target::TargetInfo& ti);

// The type of a value parameter behind cv and aliases, `T` by its argument;
// null when it is not known.
const Node* declared_nttp_type(const Node& param, const Node* type_binding,
                               const target::TargetInfo& ti) {
    if (param.kind != NodeKind::TemplateNonTypeParam || param.children.empty()) return nullptr;
    const Node* t = type_binding ? type_binding : param.children[0].get();
    for (int hop = 0; t && hop < 4; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t || (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
                   && t->kind != NodeKind::TemplateId && t->kind != NodeKind::DecltypeExpr))
            return t;
        t = reduced_binding_step(*t, ti);
    }
    return nullptr;
}

// `f<int>`, `n::f<int>`, `W<int>::template f<char>` of a function template.
bool names_template_instance(const Node& n) {
    const Node* id = &n;
    if (n.kind == NodeKind::QualifiedName && !n.children.empty()) id = n.children.back().get();
    if (!id || id->kind != NodeKind::TemplateId || id->children.empty() || !id->children[0]) return false;
    const ::Declaration* const d = head_decl(*id->children[0]);
    return d && d->kind == DeclKind::Function;
}

// A null pointer constant, or a cast of one: `(int*)0`.
bool is_null_pointer_value(const Node& arg) {
    const Node* n = ast_helpers::peel_parens(&arg);
    while (n && (n->kind == NodeKind::CastExpr || n->kind == NodeKind::NamedCast)
           && n->children.size() == 2)
        n = ast_helpers::peel_parens(n->children[1].get());
    return n && (n->kind == NodeKind::NullPtrLit
                 || (n != &arg && n->kind == NodeKind::IntegerLit && n->int_value == 0));
}

// The type of the lvalue `e` that names a variable, a member of one (`s.m`) or
// an element (`a[1]`), aliases peeled; null when it is none of them.
const Node* type_of_designator(const Node& e) {
    const Node* const n = ast_helpers::peel_parens(&e);
    if (!n) return nullptr;
    const Node* type = nullptr;
    if (n->kind == NodeKind::SubscriptExpr && !n->children.empty() && n->children[0]) {
        type = type_of_designator(*n->children[0]);
        type = type && type->kind == NodeKind::ArrayType ? ast_helpers::child_at(*type, 0) : nullptr;
    } else {
        const ::Declaration* d = nullptr;
        if (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName) {
            d = head_decl(*n);
            if (!d) d = n->resolved_decl;
        } else if (n->kind == NodeKind::MemberAccess && n->punct_id == PunctuatorId::Dot && n->children.size() == 2
                   && n->children[0] && n->children[1]) {
            // The name of the member may wait for its class.
            const Node* const object = type_of_designator(*n->children[0]);
            const ::Declaration* const cls = object ? head_decl(*object) : nullptr;
            const Scope* const members = cls && cls->kind == DeclKind::Type ? cls->introduced_scope : nullptr;
            const auto* const found = members && members->kind == ScopeKind::Class
                ? members->find_direct(n->children[1]->text) : nullptr;
            d = found && found->size() == 1 ? found->front() : nullptr;
        }
        type = d && d->kind == DeclKind::Variable && !d->is_dependent && d->ast_node && d->ast_node->kind == NodeKind::VarDecl
            ? ast_helpers::child_at(*d->ast_node, 0) : nullptr;
    }
    for (int hop = 0; type && hop < kMaxBaseDepth; ++hop) {
        type = ast_helpers::peel_cv(type);
        const ::Declaration* const d = type ? head_decl(*type) : nullptr;
        const Node* const target = d && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!target) break;
        type = target;
    }
    return type;
}

// `e` is a pointer to the element `at` of the array that `array` spells:
// `a`, `&a[1]`, `a + 1`, `&*a`.
bool points_into_array(const Node& e, std::string& array, std::int64_t& at, const target::TargetInfo& ti, int depth);

// The object that the lvalue `e` names, as a key says it: `x`, `x.m`, `a[1]`.
bool spell_object(const Node& e, std::string& out, const target::TargetInfo& ti, int depth) {
    const Node* const n = ast_helpers::peel_parens(&e);
    if (!n || depth == kMaxBaseDepth) return false;
    if (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName)
        return type_of_designator(*n) && spell_argument_entity(*n, out, registry_key(ti), /*is_entity=*/true);
    if (n->kind == NodeKind::MemberAccess && type_of_designator(*n) && n->children[1]->kind == NodeKind::NameRef) {
        if (!spell_object(*n->children[0], out, ti, depth + 1)) return false;
        out += '.';
        out.append(n->children[1]->text.data(), n->children[1]->text.size());
        return true;
    }
    std::int64_t at = 0, index = 0;
    if (n->kind == NodeKind::SubscriptExpr && n->children.size() == 2 && n->children[0] && n->children[1]
        && points_into_array(*n->children[0], out, at, ti, depth + 1) && eval_const_nttp(*n->children[1], index, ti)) {
        out += '[' + std::to_string(at + index) + ']';
        return true;
    }
    if (n->kind == NodeKind::UnaryOp && n->punct_id == PunctuatorId::Star && n->children.size() == 1 && n->children[0]
        && points_into_array(*n->children[0], out, at, ti, depth + 1)) {
        out += '[' + std::to_string(at) + ']';
        return true;
    }
    return false;
}

bool points_into_array(const Node& e, std::string& array, std::int64_t& at, const target::TargetInfo& ti, int depth) {
    const Node* const n = ast_helpers::peel_parens(&e);
    if (!n || depth == kMaxBaseDepth) return false;
    std::int64_t index = 0;
    if (n->kind == NodeKind::BinaryOp && n->children.size() == 2 && n->children[0] && n->children[1]
        && (n->punct_id == PunctuatorId::Plus || n->punct_id == PunctuatorId::Minus)) {
        const bool plus = n->punct_id == PunctuatorId::Plus;
        const bool turned = plus && eval_const_nttp(*n->children[0], index, ti);
        if (!turned && !eval_const_nttp(*n->children[1], index, ti)) return false;
        if (!points_into_array(*n->children[turned ? 1 : 0], array, at, ti, depth + 1)) return false;
        at += plus ? index : -index;
        return true;
    }
    if (n->kind == NodeKind::UnaryOp && n->punct_id == PunctuatorId::Amp && n->children.size() == 1 && n->children[0]) {
        const Node* const element = ast_helpers::peel_parens(n->children[0].get());
        if (element && element->kind == NodeKind::UnaryOp && element->punct_id == PunctuatorId::Star
            && element->children.size() == 1 && element->children[0])
            return points_into_array(*element->children[0], array, at, ti, depth + 1);
        if (!element || element->kind != NodeKind::SubscriptExpr || element->children.size() != 2
            || !element->children[0] || !element->children[1]
            || !eval_const_nttp(*element->children[1], index, ti)
            || !points_into_array(*element->children[0], array, at, ti, depth + 1)) return false;
        at += index;
        return true;
    }
    const Node* const type = type_of_designator(*n);
    at = 0;
    return type && type->kind == NodeKind::ArrayType && spell_object(*n, array, ti, depth + 1);
}

// The argument of a pointer, a member pointer or a reference parameter is what
// it designates ([temp.type]/1.3 to /1.5), however it is written: `f` and `&f`,
// `(&x)` and `&x`, `(int*)0` and `nullptr`, a constexpr pointer and its value.
// `type`: the parameter's, null for a placeholder, whose argument keeps its own
// type.
bool spell_designated(const Node& arg, const Node* type, std::string& out,
                      const target::TargetInfo& ti, int depth = 0) {
    const Node* const n = ast_helpers::peel_parens(&arg);
    if (!n || depth == kMaxBaseDepth) return false;
    const auto entity = [&](const Node* e, bool address) {
        e = ast_helpers::peel_parens(e);
        std::string name;
        if (!e) return false;
        if (names_template_instance(*e)) {
            if (!spell_impl(*e, name, registry_key(ti), Pos::PathFirst)) return false;
        } else if ((e->kind != NodeKind::NameRef && e->kind != NodeKind::QualifiedName)
                   || !spell_argument_entity(*e, name, registry_key(ti), /*is_entity=*/true)) {
            return false;
        }
        if (address) out += '&';
        out += name;
        return true;
    };
    // `a`, `&a[0]` and `a + 0` are one pointer, `&a[1]` and `a + 1` another.
    if (!type || type->kind == NodeKind::PointerType) {
        std::string array;
        std::int64_t at = 0;
        if (points_into_array(*n, array, at, ti, 0)) {
            out += at ? '&' + array + '[' + std::to_string(at) + ']' : array;
            return true;
        }
    }
    const bool part = n->kind == NodeKind::SubscriptExpr || n->kind == NodeKind::MemberAccess
        || (n->kind == NodeKind::UnaryOp && n->punct_id == PunctuatorId::Star);
    if (type && type->kind == NodeKind::ReferenceType && part) {
        std::string object;
        if (!spell_object(*n, object, ti, 0)) return false;
        out += object;
        return true;
    }
    if (n->kind == NodeKind::UnaryOp && n->punct_id == PunctuatorId::Amp && n->children.size() == 1) {
        std::string object;
        const Node* const of = ast_helpers::peel_parens(n->children[0].get());
        if (of && of->kind == NodeKind::MemberAccess) {
            if (!spell_object(*of, object, ti, 0)) return false;
            out += '&' + object;
            return true;
        }
        return entity(of, true);
    }
    if (names_template_instance(*n)) return entity(n, !type || type->kind != NodeKind::ReferenceType);
    if (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName) {
        const ::Declaration* d = head_decl(*n);
        if (!d) d = n->resolved_decl;
        if (d && d->kind == DeclKind::Function) return entity(n, true);
        if (!type) return false;
        if (type->kind == NodeKind::ReferenceType) return entity(n, false);
        const Node* const init = d && d->kind == DeclKind::Variable && d->is_constexpr && !d->is_dependent
            && d->ast_node && d->ast_node->kind == NodeKind::VarDecl
            ? ast_helpers::child_at(*d->ast_node, 2) : nullptr;
        return init && spell_designated(*init, type, out, ti, depth + 1);
    }
    if (type && type->kind == NodeKind::ReferenceType) return false;
    // `static_cast<int (*)(int)>(f)`, as `stamp_designating_argument` writes the template `f`.
    if (type && n->kind == NodeKind::NamedCast && n->keyword_id == KeywordId::StaticCast && n->children.size() == 2) {
        const Node* const f = ast_helpers::peel_parens(n->children[1].get());
        const ::Declaration* const d = f && (f->kind == NodeKind::NameRef || f->kind == NodeKind::QualifiedName)
            ? head_decl(*f) ? head_decl(*f) : f->resolved_decl : nullptr;
        if (d && d->kind == DeclKind::Function && d->is_template) return entity(f, true);
    }
    if (is_null_pointer_value(*n)) {
        if (!type && n->kind != NodeKind::NullPtrLit) {
            std::string name;
            const Node* const to = n->children[0].get();
            if (!to || (to->kind != NodeKind::PointerType && to->kind != NodeKind::MemberPointerType)
                || !spell_arg_via_hook(*to, name, registry_key(ti))) return false;
            out += '(' + name + ')';
        }
        out += "nullptr";
        return true;
    }
    std::int64_t k = 0;
    if (type && n->kind == NodeKind::TernaryExpr && n->children.size() == 3 && n->children[0]
        && eval_const_nttp(*n->children[0], k, ti)) {
        const Node* const taken = n->children[k ? 1 : 2].get();
        return taken && spell_designated(*taken, type, out, ti, depth + 1);
    }
    return false;
}

struct PointerConstant {
    std::string at;            // what it designates, empty for null
    std::string root;          // the object, the array or the function that is, or is a part of
    bool one_of_many = false;  // a part that may have the address of another part: of a union
};

// A member of a union, or of a class with an anonymous one in it.
bool shares_its_address(const ::Declaration& member) {
    const Scope* const s = member.owning_scope;
    const Node* const cls = s && s->kind == ScopeKind::Class && s->owning_decl ? s->owning_decl->ast_node : nullptr;
    if (!cls || cls->keyword_id == KeywordId::Union) return true;
    for (const auto& body : cls->children) if (body && body->kind == NodeKind::ClassBody)
        for (const auto& m : body->children)
            if (m && ast_helpers::is_anonymous_member(*m) && m->keyword_id == KeywordId::Union) return true;
    return false;
}

// May the class, or a base of it, have an `operator&`?
bool may_have_its_own_address_of(const ::Declaration* cls, int depth = 0) {
    if (!cls || depth == kMaxBaseDepth || !cls->introduced_scope
        || cls->introduced_scope->find_direct("operator&")) return true;
    return std::any_of(cls->bases.begin(), cls->bases.end(), [&](const ::Declaration* b) {
        return may_have_its_own_address_of(b, depth + 1);
    });
}

std::optional<PointerConstant> pointer_constant(const Node& e, const target::TargetInfo& ti, int depth = 0) {
    const Node* const n = ast_helpers::peel_parens(&e);
    if (!n || depth == kMaxBaseDepth) return std::nullopt;
    if (is_null_pointer_value(*n)
        || (n->kind == NodeKind::IntegerLit && n->int_value == 0 && semantics::integer_literal_kind_of(*n, ti)))
        return PointerConstant{};
    static const Node pointer = [] {
        Node p;
        p.kind = NodeKind::PointerType;
        return p;
    }();
    const auto initializer = [](const ::Declaration& d) {
        return d.is_dependent || !d.ast_node || d.ast_node->kind != NodeKind::VarDecl
            ? nullptr : ast_helpers::child_at(*d.ast_node, 2);
    };
    PointerConstant out;
    const auto known_part = [&](const ::Declaration* member) {
        if (!member || shares_its_address(*member)) out.one_of_many = true;
    };
    const bool address = n->kind == NodeKind::UnaryOp && n->punct_id == PunctuatorId::Amp && n->children.size() == 1;
    const Node* of = address ? ast_helpers::peel_parens(n->children[0].get()) : n;
    // A class may have its own `operator&`.
    const Node* const object_type = address && of ? type_of_designator(*of) : nullptr;
    const ::Declaration* const cls_of = object_type ? head_decl(*object_type) : nullptr;
    if (cls_of && cls_of->ast_node && cls_of->ast_node->kind == NodeKind::ClassDecl && may_have_its_own_address_of(cls_of))
        return std::nullopt;
    for (; of; of = ast_helpers::peel_parens(of)) {
        if (of->kind == NodeKind::MemberAccess && of->children.size() == 2 && of->children[0] && of->children[1]) {
            const Node* const object = type_of_designator(*of->children[0]);
            const ::Declaration* const cls = object ? head_decl(*object) : nullptr;
            const auto* const member = cls && cls->introduced_scope
                ? cls->introduced_scope->find_direct(of->children[1]->text) : nullptr;
            known_part(member && member->size() == 1 ? member->front() : nullptr);
            of = of->children[0].get();
        } else if (of->kind == NodeKind::BinaryOp && of->children.size() == 2 && of->children[0] && of->children[1]) {
            std::int64_t index = 0;
            of = of->children[eval_const_nttp(*of->children[0], index, ti) ? 1 : 0].get();
        } else if ((of->kind == NodeKind::SubscriptExpr || of->kind == NodeKind::UnaryOp) && !of->children.empty()) {
            of = of->children[0].get();
        } else break;
    }
    if (!of) return std::nullopt;
    const bool is_name = of->kind == NodeKind::NameRef || of->kind == NodeKind::QualifiedName;
    const ::Declaration* const d = is_name ? (head_decl(*of) ? head_decl(*of) : of->resolved_decl) : nullptr;
    if (d && d->kind == DeclKind::Variable) {
        const Node* const type = type_of_designator(*of);
        const Node* const init = initializer(*d);
        if (type && type->kind == NodeKind::ReferenceType) {
            // `&r` with `int& r = k;` is `&k`.
            if (!address || of != ast_helpers::peel_parens(n->children[0].get()) || !init) return std::nullopt;
            Node to;
            to.kind = NodeKind::UnaryOp;
            to.punct_id = PunctuatorId::Amp;
            to.children.push_back(deep_copy(*init));
            return pointer_constant(to, ti, depth + 1);
        }
        if (of == n && (!type || type->kind != NodeKind::ArrayType)) {
            if (!init || !d->is_constexpr || !type
                || (type->kind != NodeKind::PointerType && type->kind != NodeKind::MemberPointerType
                    && !ast_helpers::is_auto_builtin(*type))) return std::nullopt;
            if (init->kind == NodeKind::InitList && init->children.empty()) return PointerConstant{};
            const bool listed = init->kind == NodeKind::InitList && init->children.size() == 1 && init->children[0];
            return pointer_constant(listed ? *init->children[0] : *init, ti, depth + 1);
        }
        if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class && !d->is_static_member) known_part(d);
    }
    if (!spell_designated(*n, &pointer, out.at, ti) || out.at.empty()) return std::nullopt;
    Node whole;
    whole.kind = NodeKind::UnaryOp;
    whole.punct_id = PunctuatorId::Amp;
    whole.children.push_back(deep_copy(*of));
    if (!spell_designated(whole, &pointer, out.root, ti)) return std::nullopt;
    if (out.at[0] != '&') out.at = out.root + "[0]";   // an array is the address of its first element
    return out;
}

// #2266: placeholder NTTP identity includes the deduced type. Fixed
// integral parameters have already converted their arguments and retain
// value-only spelling. Both key frames call this one argument policy.
const Node* template_param_at(const Node* params, std::size_t i) {
    if (!params || params->children.empty()) return nullptr;
    if (i < params->children.size()) return params->children[i].get();
    const Node* last = params->children.back().get();
    return last && last->is_pack ? last : nullptr;
}

// #3143 r3 — the enumerator `P::c` names when `P` is an enumeration
// only the key's reduction reaches (`AT<int>::c`, `AT` an alias
// template of the enumeration); null otherwise.
const ::Declaration* enumerator_through_reduction(const Node& arg,
                                                  const target::TargetInfo& ti) {
    const std::size_t n = arg.children.size();
    if (arg.kind != NodeKind::QualifiedName || n < 2 || !arg.children[n - 1]
        || arg.children[n - 1]->kind != NodeKind::NameRef) {
        return nullptr;
    }
    for (const auto& c : arg.children) {
        if (!c) return nullptr;
    }
    // The prefix `P` of `P::c` as the TYPE node it is: the one component,
    // or a QualifiedName of the leading ones (`W<int>::type`), copied
    // with their pins.
    const Node* prefix = arg.children[0].get();
    NodePtr built;
    if (n > 2) {
        built = std::make_unique<Node>();
        built->kind = NodeKind::QualifiedName;
        built->start_loc = arg.start_loc;
        built->end_loc = arg.children[n - 2]->end_loc;
        for (std::size_t i = 0; i + 1 < n; ++i) {
            built->children.push_back(deep_copy(*arg.children[i]));
        }
        prefix = built.get();
    }
    const ::Declaration* e = enumeration_of_binding(prefix, ti);
    return e ? semantics::enumerator_named_in(*e, arg.children[n - 1]->text)
             : nullptr;
}

bool spell_integral_nttp(const Node& arg, const Node* param,
                      std::string& out, const target::TargetInfo& ti,
                      const Node* type_binding = nullptr) {
    if (!param) return false;
    type_binding = nttp_type_binding(*param, type_binding);
    const auto identity = nttp_identity_bound(
        semantics::nttp_identity_of_argument(*param, arg), type_binding, ti);
    if (identity == semantics::NttpIdentity::Structural) {
        const Node* const type = declared_nttp_type(*param, type_binding, ti);
        if (type && (type->kind == NodeKind::ReferenceType || type->kind == NodeKind::PointerType
                     || type->kind == NodeKind::MemberPointerType || type->kind == NodeKind::FunctionType
                     || type->kind == NodeKind::ArrayType))
            return spell_designated(arg, type, out, ti);
        return spell_fixed_float_nttp(arg, *param, out, ti);   // #2605
    }
    if (identity == semantics::NttpIdentity::TypedValue
        && (spell_typed_float_nttp(arg, out, ti)   // #2604
            || spell_designated(arg, nullptr, out, ti))) return true;
    auto value = semantics::nttp_value(arg, ti);
    // #3143 r3 — an enumerator named through an alias TEMPLATE of its
    // enumeration (`AT<int>::c`), which no pin reaches: its value
    // through the reduction the key spells the alias with.
    const ::Declaration* reduced_enumerator =
        value ? nullptr : enumerator_through_reduction(arg, ti);
    if (reduced_enumerator) {
        value = semantics::enumerator_value(*reduced_enumerator, ti);
    }
    // `constexpr E v = E::a;`: the enumerator that the constant holds.
    if (!value && (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName)) {
        const NodePtr held = semantics::fold_template_arg(arg, ti);
        if (held && semantics::nttp_value(*held, ti)) return spell_integral_nttp(*held, param, out, ti, type_binding);
    }
    if (!value) return false;
    // Defaults can reach the registry before the ordinary folding pass.
    // A fixed integral parameter must identify a named constant and its
    // folded argument by the same value, in both writer and reader frames.
    if (identity == semantics::NttpIdentity::Value) {
        // Keep the established literal spelling for bool parameters;
        // defaults and named constants still converge on that spelling.
        auto kind = semantics::nttp_parameter_int_kind(*param);
        if (!kind) kind = integral_type_of_binding(type_binding, ti);
        if (kind == target::IntKind::Bool)
            out += *value ? "true" : "false";
        else out += std::to_string(*value);
        return true;
    }
    auto type = semantics::nttp_literal_type(arg, ti);
    if (!type && reduced_enumerator && reduced_enumerator->enum_type_decl) {
        type = semantics::NttpLiteralType{4, 0,
                                          reduced_enumerator->enum_type_decl};
    }
    if (!type) return false;
    if (type->category == 4) {
        // #3143 — an enumeration-typed value under a placeholder
        // parameter: `(E)1` for `E::b`, `E(1)` and `(E)1` alike, the
        // enumeration spelled as an ARGUMENT naming it is (#657 / #989
        // owner prefix), as `(int)1` spells an `int`. As written
        // (`E::b`), each spelling of the one value filed its own key —
        // and a cast had none at all.
        const ::Declaration* e = type->enumeration;
        if (!e || !semantics::enumeration_value_keyable(*e)) return false;
        std::string prefix;   // as in `respell_enumerator_by_value`
        spell_owner_class_prefix(*e, prefix, /*with_namespace=*/true);
        out += '(';
        out += prefix;
        out.append(e->name.data(), e->name.size());
        out += ')';
        out += std::to_string(*value);
        return true;
    }
    NodePtr t = semantics::int_kind_type_node(
        static_cast<target::IntKind>(type->detail), arg);
    std::string name;
    if (!t || !spell_builtin_type(*t, name)) return false;
    out += '(';
    out += name;
    out += ')';
    out += std::to_string(*value);
    return true;
}

// A template parameter's default-argument subtree, or null — the ONE
// rule of `ast_helpers::template_param_default` (#1476 found this leg
// reading only the named `[NameRef, default]` shape while
// `build_mapping` FILED `iterator_traits<unsigned long*, void>` through
// the unnamed `[default]` one; the filed key and every fill-defaults
// spelling of it must read one parameter list one way).
const Node* param_default_of(const Node* p) {
    return p ? ast_helpers::template_param_default(*p) : nullptr;
}

// The answer when a fill/strip leg cannot run: spell the node under
// the same contract with every default-arg datum cleared. A9 retired
// `Contract::Fallback` — the three copies' `Fail` / `FailAtHead` were
// each a local convention, not a spelling, and the engine's own
// answer is the only one that keeps a key a key.
bool apply_fallback(const Node& n, std::string& out, const Contract& c,
                    Pos pos) {
    return spell_impl(n, out, base_of(c), pos);
}
}  // namespace

namespace {

// Apply the integral conversion a cast in an NTTP argument performs
// (#791). The canonical key must spell the value the interpreter would
// compute, so `static_cast<char>(300)` has to narrow the same way the
// runtime does: through the ONE conversion (`convert_to_int_kind`,
// builtin_kinds.h) on the kind the ONE mapping gives the cast's type —
// the conversion the constant folder applies too, so a folded literal and
// this key agree by construction (T2, #2300: the width and signedness are
// the target's; `bool` is the truth test).
//
// Returns nullopt for any target that is not an integral / bool builtin:
// a floating or class target is not a value this speller reduces, so
// DECLINING is the safe answer there (#1228 retired the `<expr>`
// placeholder that used to fill such a position: the caller now refuses
// the request instead of filing a key with no identity). A kind wider
// than 64 bits does not fit the speller's `int64_t` and declines too.
std::optional<target::IntKind> nttp_cast_target(const Node& t, const target::TargetInfo& ti) {
    const Node* b = &t;
    // `const int` / `volatile int` as a cast target: peel to the
    // builtin, matching the QualifiedType leg of the spellers.
    while (b->kind == NodeKind::QualifiedType && b->children.size() == 1
           && b->children[0]) {
        b = b->children[0].get();
    }
    const std::optional<target::IntKind> k = semantics::int_kind_of(*b);
    if (!k || !semantics::int_kind_fits_folder(
                  *k, ti)) {
        return std::nullopt;
    }
    return k;
}

// Fold a constant integer-valued NTTP expression (IntegerLit / BoolLit
// leaves combined by the usual arithmetic / bitwise / logical / relational
// operators) to its value. After substitution a dependent arithmetic NTTP
// arg like `I - 1` becomes `4 - 1`; without folding it here the canonical
// name cannot spell the operator tree at all and every recursive
// instance (`Sum<I-1>` → `Sum<3>`, `Sum<2>`, …) is REFUSED (before
// #1228 they collapsed onto one `<expr>` key instead). Returns false
// for anything not a pure integer constant (e.g. an unsubstituted
// NameRef) — the caller then falls back to its prior behaviour.
// #3143 — a cast of a constant to an ENUMERATION (`E(1)`, `(E)1`,
// `static_cast<E>(1)`, through pinned aliases of `E`): its value, as the
// folder reads it — the identity a parameter of that enumeration type
// keys by (`OE<E(2)>` is `OE<E::c>`, `OE<2>`). Without it such an
// argument had NO identity where it is spelled without its parameter
// (lower_type's per-argument key, the instance-member leg).
bool eval_enum_cast_nttp(const Node& n, std::int64_t& out,
                         const target::TargetInfo& ti) {
    if (n.children.size() != 2 || !n.children[0] || !n.children[1]) {
        return false;
    }
    if (n.kind == NodeKind::NamedCast
        && n.keyword_id != KeywordId::StaticCast) {
        return false;
    }
    const ::Declaration* e =
        semantics::enumeration_type_decl_named(*n.children[0]);
    // r4 — no value where the enumerator form cannot key the same way.
    if (!e || !semantics::enumeration_value_keyable(*e)) return false;
    const std::optional<std::int64_t> v = semantics::nttp_value(n, ti);
    if (!v) return false;
    out = *v;
    return true;
}

bool eval_const_nttp(const Node& n, std::int64_t& out, const target::TargetInfo& ti) {
    switch (n.kind) {
        case NodeKind::IntegerLit:
            out = n.int_value;
            return true;
        case NodeKind::BoolLit:
            out = (n.keyword_id == KeywordId::True || n.int_value != 0) ? 1 : 0;
            return true;
        case NodeKind::ParenExpr:
            if (n.children.size() != 1 || !n.children[0]) return false;
            return eval_const_nttp(*n.children[0], out, ti);
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr: {
            // `sizeof(int)` / `alignof(int)` as an NTTP argument, and
            // the post-substitution `sizeof(T)` → `sizeof(int)` form
            // (which parses as SizeofExpr because `(T)` folds to a
            // ParenGroup with a NameRef inside). Without this the
            // canonical key degrades to `<expr>` and the class
            // instance registered by instantiate_materialize.cpp is never found
            // again by lower_type.cpp, so the variable's type lowers
            // to nothing. Uses the SAME width table the IR uses for
            // `sizeof` so key and runtime value agree — and `alignof` is
            // its own question (#2300 T4: it was spelled as the size).
            // #2893 — an enumeration's is its underlying type's, as the
            // folder (fold_constants.cpp) answers it: the key of
            // `X<sizeof(E)>` is the key of `X<4>` in every frame.
            std::int64_t sz = semantics::builtin_sizeof_or_alignof(n, ti);
            if (sz < 0) sz = semantics::enum_sizeof_or_alignof(n, ti);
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
            // instance instantiate_materialize.cpp registers under that placeholder
            // is never found again by lower_type.cpp and the variable
            // lowers with no type at all. Value-initialising any builtin
            // yields 0, which is what the interpreter computes for the
            // same expression.
            if (eval_enum_cast_nttp(n, out, ti)) return true;   // #3143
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
            if (semantics::sizeof_of_type_ast(callee, ti) < 0) return false;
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
            if (eval_enum_cast_nttp(n, out, ti)) return true;   // #3143
            const std::optional<target::IntKind> tgt =
                nttp_cast_target(*n.children[0], ti);
            if (!tgt) return false;
            std::int64_t v;
            if (!eval_const_nttp(*n.children[1], v, ti)) return false;
            out = semantics::convert_to_int_kind(
                v, *tgt, ti);
            return true;
        }
        case NodeKind::UnaryOp: {
            if (n.children.size() != 1 || !n.children[0]) return false;
            std::int64_t v;
            if (!eval_const_nttp(*n.children[0], v, ti)) return false;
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
            if (!eval_const_nttp(*n.children[0], a, ti)
                || !eval_const_nttp(*n.children[1], b, ti)) return false;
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

// H4 — cv-qualification applied OVER an already-spelled type. The
// `QualifiedType` arm used to write the keyword in FRONT of whatever its
// operand spelled, which is right only when the operand is a leaf
// (`const int`, `const S`, `const B<int>`). Over an operand that spells
// a declarator the result named a DIFFERENT type: `const P` (P = int*),
// `const T` (T = int*, `add_const_t<int*>`) and the written `int* const`
// (QualifiedType(const, PointerType(int))) all spelled `const int*`, the
// spelling of POINTER-TO-CONST — two types, one key (`Cn<const P>` and
// `Cn<const int*>` shared one instance and one static). So the rule is
// read off the operand's own spelling, the way the ReferenceType arm's
// [dcl.ref]/6 collapse is: every declarator arm of this engine ends its
// spelling on its own token (`*` for PointerType and MemberPointerType's
// `::*`, `&` / `&&` for ReferenceType, `]` for ArrayType, `)` for
// FunctionType) and every leaf on an identifier, a keyword or `>`, so
// the LAST token names the operand's outermost type constructor exactly.
//   * pointer / member pointer: cv is the pointer's own, spelled TRAILING
//     (`int* const`, `int A::* const`), merged with a cv this arm already
//     put there (`const CP`, CP = const P) in the order const, volatile;
//   * reference: dropped ([dcl.ref]/1 — `const R`, R = int&, is int&);
//   * array: moved to the element ([basic.type.qualifier]/3 —
//     `const PA`, PA = int*[3], is `int* const[3]`), recursively;
//   * function type: ignored ([dcl.fct]/9);
//   * leaf: leading, merged with the leaf's own leading cv (`const CI`,
//     CI = const int, is `const int`, not `const const int`), in the
//     order const, volatile (`volatile const int` = `const volatile int`).
// It acts on the spelled string, so every contract (registry_key,
// scope_walk_path, as_registered) gets it from the one engine whatever
// its alias policy peeled: an operand spelled as a literal alias name
// (`Alias::PeelNone`) is a leaf and keeps the leading form.
struct CvSet {
    bool c = false;
    bool v = false;
};

bool strip_suffix_word(std::string& s, std::string_view word) {
    // ` <word>` at the end of `s`.
    if (s.size() < word.size() + 1) return false;
    const std::size_t at = s.size() - word.size();
    if (s.compare(at, word.size(), word.data(), word.size()) != 0) {
        return false;
    }
    if (s[at - 1] != ' ') return false;
    s.erase(at - 1);
    return true;
}

bool strip_prefix_word(std::string& s, std::string_view word) {
    // `<word> ` at the start of `s`.
    if (s.size() < word.size() + 1) return false;
    if (s.compare(0, word.size(), word.data(), word.size()) != 0) {
        return false;
    }
    if (s[word.size()] != ' ') return false;
    s.erase(0, word.size() + 1);
    return true;
}

void append_cv_words(std::string& out, CvSet cv, bool trailing) {
    if (cv.c) {
        if (trailing) out += ' ';
        out += "const";
        if (!trailing) out += ' ';
    }
    if (cv.v) {
        if (trailing) out += ' ';
        out += "volatile";
        if (!trailing) out += ' ';
    }
}

// `inner` is a complete spelling; returns the spelling of `cv inner`.
std::string apply_cv_to_spelling(std::string inner, CvSet add) {
    if (inner.empty()) return inner;
    // A cv this function already wrote trailing (a cv-qualified pointer)
    // — or a member function type's own cv-qualifier-seq.
    CvSet trail;
    std::string base = inner;
    for (;;) {
        if (strip_suffix_word(base, "const")) { trail.c = true; continue; }
        if (strip_suffix_word(base, "volatile")) { trail.v = true; continue; }
        break;
    }
    const char last = base.empty() ? '\0' : base.back();
    if (last == '*') {
        CvSet cv;
        cv.c = add.c || trail.c;
        cv.v = add.v || trail.v;
        append_cv_words(base, cv, /*trailing=*/true);
        return base;
    }
    if (trail.c || trail.v) {
        // A qualified member function type (`int() const`): cv applied
        // over a function type is ignored ([dcl.fct]/9).
        return inner;
    }
    if (last == '&' || last == ')') {
        // Reference ([dcl.ref]/1) or function type ([dcl.fct]/9).
        return inner;
    }
    if (last == ']') {
        // Array: peel every trailing `[...]` bound, qualify the element.
        std::size_t i = inner.size();
        while (i > 0 && inner[i - 1] == ']') {
            int depth = 0;
            std::size_t j = i;
            while (j > 0) {
                --j;
                if (inner[j] == ']') ++depth;
                else if (inner[j] == '[') {
                    --depth;
                    if (depth == 0) break;
                }
            }
            if (depth != 0) return inner;  // unbalanced — leave as is
            i = j;
        }
        std::string elem = inner.substr(0, i);
        std::string bounds = inner.substr(i);
        std::string q = apply_cv_to_spelling(elem, add);
        q += bounds;
        return q;
    }
    // A leaf: leading cv, merged with the leaf's own.
    CvSet lead = add;
    std::string rest = inner;
    for (;;) {
        if (strip_prefix_word(rest, "const")) { lead.c = true; continue; }
        if (strip_prefix_word(rest, "volatile")) { lead.v = true; continue; }
        break;
    }
    std::string q;
    append_cv_words(q, lead, /*trailing=*/false);
    q += rest;
    return q;
}

// [dcl.fct]/5: parameter type identity discards only TOP-LEVEL cv and
// adjusts arrays/functions to pointers. Work on the engine's completed
// spelling so aliases use the same reduction and cv placement as every
// other type position (apply_cv_to_spelling above).
bool spell_function_parameter(const Node& n, std::string& out,
                              const Contract& c, Pos pos) {
    std::string type;
    if (!spell_arg_via_hook(n, type, c, pos) || type.empty()) return false;
    std::string unqualified = type;
    while (strip_suffix_word(unqualified, "const")
           || strip_suffix_word(unqualified, "volatile")) {}
    const char last = unqualified.empty() ? '\0' : unqualified.back();
    if (last == '*') {
        type = std::move(unqualified);
    } else if (last == ']') {
        // ArrayType spells the outermost dimension last. Preserve all
        // element qualifiers and inner dimensions when removing it.
        int depth = 0;
        for (std::size_t k = type.size(); k-- > 0;) {
            if (type[k] == ']') ++depth;
            else if (type[k] == '[' && --depth == 0) {
                type.erase(k);
                type += '*';
                break;
            }
        }
    } else if (last != '&') {
        std::string function = unqualified;
        strip_suffix_word(function, "noexcept");
        if (!function.empty() && function.back() == ')') type += '*';
        else {
            while (strip_prefix_word(type, "const")
                   || strip_prefix_word(type, "volatile")) {}
        }
    }
    out += type;
    return true;
}

// The type in a pointer, a reference, an array or under `const`, the class of a pointer to member:
// `cond_t<B, const V, V>*` is a pointer to what the alias template names.
bool spell_inner_type(const Node& n, std::string& out, const Contract& c, Pos pos) {
    return pos == Pos::Arg && template_id_names_alias_template(n) ? spell_arg_via_hook(n, out, c, pos)
                                                                  : spell_impl(n, out, c, pos);
}

bool spell_impl(const Node& n, std::string& out, const Contract& c,
                Pos pos) {
    SpellEntry entry;  // mem2 — see `SpellEntry`
    // Declarator wrappers and the alias peel are TRANSPARENT: they
    // spell their child at `pos`, the position the wrapper itself
    // occupies. That is the #1040 / #1043 fix expressed as a shape
    // rather than as a flag each leg has to remember to pass on.
    switch (n.kind) {
        case NodeKind::BuiltinType:
            return spell_builtin_type(n, out);
        case NodeKind::NameRef: {
            if (pos == Pos::Arg && spell_argument_entity(n, out, c, /*is_entity=*/false)) return true;
            // Attempt-and-rollback: if peeling produces a target
            // shape the canonicaliser can't spell (e.g.
            // `using size_t = decltype(sizeof(0));` — DecltypeExpr
            // isn't a recognised arg shape), fall back to the
            // literal alias name. This keeps the canonical key
            // stable when the underlying type isn't yet expressible
            // by this helper, instead of leaking `<expr>` markers.
            {
                // #1066 — the peel is re-entrant: `spell_impl(*tgt)`
                // spells the target's own argument positions, and a
                // CIRCULAR alias (`using R = typename ct<R>::type;`)
                // arrives back at this same NameRef. Hold the guard
                // across the recursive spell so the inner arrival
                // spells the literal name instead of looping.
                AliasExpansionGuard peel_guard(head_decl(n));
                if (peel_guard.entered()) {
                    bool cut = false;
                    if (const Node* tgt = peel_under(n, c, pos, &cut)) {
                        std::string scratch;
                        // #1241 part 1 — the peeled TARGET goes through
                        // the CB-212 reduce hook, exactly as a written
                        // argument does (`spell_arg_via_hook`). An alias
                        // whose target is itself an alias-TEMPLATE
                        // specialization (`using duration =
                        // common_type_t<Duration, seconds>;`, chrono:1332)
                        // peeled ONE hop and then spelled the
                        // unreduced `common_type_t<…>` verbatim: the
                        // instance was filed under a key naming an alias
                        // that names no class, so every qualified walk
                        // through that parameter (`Duration::min()`,
                        // chrono:337) landed nowhere. `spell_impl` alone
                        // never reduces an alias template — only the hook
                        // does — so the peel has to ask it.
                        const Node* pend =
                            pending_decltype_target(*tgt, pos, c);
                        if (spell_arg_via_hook(pend ? *pend : *tgt, scratch,
                                               c, pos)) {
                            out += scratch;
                            return true;
                        }
                        if (pend) return false;   // #2607
                    } else if (cut) {
                        // C-5 — the peel budget ran out with the chain
                        // still on an alias. Spelling the literal name
                        // here is what minted a decoy silently; spell
                        // the marker instead so the lookup MISSES.
                        spell_alias_depth_marker(n, out);
                        return true;
                    }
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
            if (pos == Pos::Arg && spell_argument_entity(n, out, c, /*is_entity=*/false)) return true;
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
                // #1029 gap 2 — peel the QualifiedName NODE: a
                // namespace-qualified alias (`app::NP`) is stamped
                // there and its leaf NameRef is left unstamped, so a
                // leaf-only peel saw "not an alias" and filed
                // `Vec<app::NP, …>` next to the real key.
                AliasExpansionGuard peel_guard(head_decl(n));
                if (peel_guard.entered()) {
                    bool cut = false;
                    if (const Node* tgt = peel_under(n, c, pos, &cut)) {
                        std::string scratch;
                        // #1241 part 1 — the peeled TARGET goes through
                        // the CB-212 reduce hook, exactly as a written
                        // argument does (`spell_arg_via_hook`). An alias
                        // whose target is itself an alias-TEMPLATE
                        // specialization (`using duration =
                        // common_type_t<Duration, seconds>;`, chrono:1332)
                        // peeled ONE hop and then spelled the
                        // unreduced `common_type_t<…>` verbatim: the
                        // instance was filed under a key naming an alias
                        // that names no class, so every qualified walk
                        // through that parameter (`Duration::min()`,
                        // chrono:337) landed nowhere. `spell_impl` alone
                        // never reduces an alias template — only the hook
                        // does — so the peel has to ask it.
                        const Node* pend =
                            pending_decltype_target(*tgt, pos, c);
                        if (spell_arg_via_hook(pend ? *pend : *tgt, scratch,
                                               c, pos)) {
                            out += scratch;
                            return true;
                        }
                        if (pend) return false;   // #2607
                    } else if (cut) {
                        // C-5 — the peel budget ran out with the chain
                        // still on an alias. Spelling the literal name
                        // here is what minted a decoy silently; spell
                        // the marker instead so the lookup MISSES.
                        spell_alias_depth_marker(n, out);
                        return true;
                    }
                }
            }
            // #1346 / #1347 — an ARG TemplateId's head is spelled
            // from its DECLARATION, so `A::B::Thing<int>` and the
            // substituted body of `namespace A { using AliasB =
            // B::Thing<T>; }` — written `B::Thing` — agree. Placed
            // BEFORE the truncating branch since #1347: the components
            // `Contract::Path` drops are the WRITTEN qualification,
            // while this prefix is the head's IDENTITY, and every
            // contract that reaches the registry has to spell it.
            if (pos == Pos::ArgHead) {
                const std::size_t qn_rollback = out.size();
                if (spell_arg_head_from_decl(n, out, c)) return true;
                out.resize(qn_rollback);
            }
            // #1459 item 1 — and a non-template class ARGUMENT written
            // as a path takes the same declaration-derived identity.
            // See `spell_arg_path_from_decl`.
            if (pos == Pos::Arg) {
                const std::size_t qn_rollback = out.size();
                if (spell_arg_path_from_decl(n, out, c)) return true;
                out.resize(qn_rollback);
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
                // A4 round 2 — `Contract::TruncatedLeaf`.
                // overload_types.cpp's fill picked the leaf out of the
                // QualifiedName by hand and handed it to the ORDINARY
                // NameRef leg, so a class-nested head keeps its #657
                // owner prefix (`Outer::Searcher`) and a
                // namespace-scope alias head is peeled. #405 / A3's
                // key must NOT: the dropped components WERE the
                // qualification.
                if (c.truncated_leaf == Contract::TruncatedLeaf::Respell) {
                    // #1172 — the LEAF NameRef of a class-NESTED head
                    // carries no `resolved_decl` of its own; the
                    // QualifiedName node holds the pin. So the
                    // ordinary NameRef leg below could never reach
                    // `spell_owner_class_prefix` and spelled bare
                    // `Box` where the registry filed
                    // `Outer::Box<int*, eq<void>>` (#657): the CB-135
                    // receiver-key retry missed, the member template
                    // was instantiated with no owning class instance
                    // (no `this`) and its members lowered to
                    // `Placeholder "ambiguous or unresolved name"`.
                    // The prefix comes from the path's OWN pin, out
                    // of the ONE shared helper, under the SAME
                    // position rule every other position uses —
                    // `Pos::Head` qualifies by owner CLASS and never
                    // by namespace — so a `::std` head keeps the bare
                    // spelling #1025/#989 file it under. Skipped when
                    // the leaf peels: the peel replaces the name and
                    // its target spells its own qualification.
                    if (!leaf.resolved_decl && n.resolved_decl
                        && c.qualify_owner_class
                        && pos_takes_owner_prefix(pos)
                        && decl_takes_owner_prefix(*n.resolved_decl, c)
                        && !peel_under(leaf, c, pos)) {
                        spell_owner_class_prefix(
                            *n.resolved_decl, out,
                            /*with_namespace=*/c.qualify_namespace
                                               && pos_takes_ns_prefix(pos));
                    }
                    return spell_impl(leaf, out, c, pos);
                }
                out.append(leaf.text.data(), leaf.text.size());
                return true;
            }
            // #1026 round 2 — a QualifiedName ARG carries the TU
            // marker at the FRONT, once. `Vec<inner::Tok>` and
            // `Vec<Outer::Tok>` spell their components at
            // `Pos::PathFirst`/`PathRest`, which never take the
            // enclosing-scope prefix (that is the #989/#657
            // position rule: the dropped-in path IS the
            // qualification), so the marker the NameRef leg emits
            // from `spell_owner_class_prefix` never reached them and
            // both TUs' qualified TU-local class keyed the same
            // string. The ordinal comes from the LEAF declaration,
            // which is the entity the whole path names.
            const ::Declaration* leaf_pin = n.resolved_decl;
            if (!leaf_pin && !n.children.empty() && n.children.back()) {
                leaf_pin = n.children.back()->resolved_decl;
            }
            if (c.qualify_namespace && pos_takes_ns_prefix(pos)
                && leaf_pin) {
                const ::Declaration& leaf_d = *leaf_pin;
                if (leaf_d.ast_node
                    && (leaf_d.ast_node->kind == NodeKind::ClassDecl
                        || leaf_d.ast_node->kind == NodeKind::EnumDecl)) {
                    if (const std::uint32_t tu = tu_local_ordinal(leaf_d)) {
                        out += "$tu";
                        out += std::to_string(tu);
                        out += "::";
                    }
                }
            }
            // `OT<int>::In`: the class template in front is spelled by its
            // declaration, as an argument `OT<int>` is — written in `ns` or
            // as `ns::OT<int>::In` it is `ns::OT`, not the `::OT`.
            std::size_t first = 0;
            if (c.qualify_namespace && pos_takes_ns_prefix(pos)) {
                std::size_t k = 0;
                while (k < n.children.size() && n.children[k]
                       && n.children[k]->kind == NodeKind::NameRef) ++k;
                if (k + 1 < n.children.size() && n.children[k]
                    && n.children[k]->kind == NodeKind::TemplateId) {
                    const std::size_t qn_rollback = out.size();
                    const Node& tid = *n.children[k];
                    const Node* head = tid.children.empty() ? nullptr : tid.children[0].get();
                    if (head && head->resolved_decl
                        && spell_impl(tid, out, c, Pos::Arg)) {
                        out += "::";
                        first = k + 1;
                    } else {
                        out.resize(qn_rollback);
                    }
                }
            }
            for (std::size_t i = first; i < n.children.size(); ++i) {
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
            const bool top = (pos == Pos::Head);

            // A9b — `Contract::DefaultsAt` retired: the default-arg
            // policy acts at EVERY TemplateId depth.
            const bool act = c.defaults != Contract::Defaults::AsWritten;

            if (n.children.empty() || !n.children[0]) return false;
            const std::size_t rollback = out.size();

            const bool do_fill =
                act && c.defaults == Contract::Defaults::Fill;
            const Node* args =
                (n.children.size() >= 2
                 && n.children[1]
                 && n.children[1]->kind == NodeKind::TemplateArgList)
                ? n.children[1].get() : nullptr;
            const std::size_t n_args = args ? args->children.size() : 0;

            // A4 — a TemplateId with no argument LIST. The three
            // verbatim-head copies all handed such a node to their
            // fallback (`lookup`'s and `spell_arg_strip_filled`'s
            // plain `canonical::spell`, `lower_type`'s two `return
            // false`s); the contracts that SPELL their head keep the
            // engine's historical `Head<>` — including
            // `as_registered()`, whose A3 spelling is pinned.
            if (c.head_verbatim && !args) {
                return apply_fallback(n, out, c, pos);
            }

            // A4 — the PRIMARY's parameter list, needed up front by the
            // `Exact` fill: lookup.cpp checked it BEFORE spelling the
            // head, and a head with no primary is the one condition
            // that contract falls back on.
            const Node* fill_params = fill_param_list(*n.children[0], c);
            if (do_fill) {
                if (!fill_params
                    && c.fill_gap == Contract::FillGap::Exact) {
                    return apply_fallback(n, out, c, pos);
                }
            }

            auto spell_argument = [&](const Node& arg, std::size_t i,
                                      std::string& dest) {
                const Node* p = template_param_at(fill_params, i);
                const std::size_t tj = nttp_param_type_index(p, fill_params);
                const Node* binding =
                    (args && tj < args->children.size())
                        ? args->children[tj].get() : nullptr;
                if (spell_integral_nttp(arg, p, dest, *c.target_info,
                                        binding)) {
                    return true;
                }
                const std::size_t pre = dest.size();
                if (!spell_arg_via_hook(arg, dest, c)) return false;
                respell_enumerator_by_value(dest, pre, p, binding,
                                            *c.target_info);
                return true;
            };

            // #1346 — a TemplateId that IS an argument spells its head
            // at `Pos::ArgHead`: `PathFirst` on every axis but the #989
            // namespace prefix, which it takes from the declaration.
            const Pos head_pos =
                top ? Pos::Head
                    : (pos == Pos::Arg ? Pos::ArgHead : Pos::PathFirst);
            // #1347 — the key's OWN head carries its declaring
            // NAMESPACE, spelled from the head's DECLARATION so that a
            // use from INSIDE the namespace (`Tr<char>`) and one from
            // outside (`a::Tr<char>`) mint ONE key. It runs ahead of
            // both head legs and ahead of `Contract::Path`: the
            // truncation `Path::LeafHead` / `LeafHeads` performs drops
            // a WRITTEN qualification, while this prefix is the head's
            // IDENTITY — every contract has to spell it or miss the
            // bucket the registry now files. Declining (a global-scope
            // head, a class-NESTED template, an alias the
            // CB-212 hook could not reduce) leaves both legs exactly as
            // they were.
            bool head_ok = false;
            if (c.qualify_namespace && c.qualify_owner_class
                && head_pos == Pos::Head) {
                if (const ::Declaration* hd = head_decl(*n.children[0])) {
                    const std::size_t head_rollback = out.size();
                    if (spell_head_ns_prefix(*hd, out)) {
                        out.append(hd->name.data(), hd->name.size());
                        head_ok = true;
                    } else {
                        out.resize(head_rollback);
                    }
                }
            }
            if (head_ok) {
                // spelled from the declaration above
            } else if (c.head_verbatim) {
                // NOT gated on `act`: `head_verbatim` is a HEAD
                // rule, independent of whether the default-arg policy
                // acts on this TemplateId.
                head_ok = spell_head_verbatim_leg(*n.children[0], out, c,
                                                  head_pos);
            } else {
                // A TemplateId head is spelled by the ORDINARY walk
                // in every copy, so the default-arg policy stops here
                // (a copy spelled its head with the plain speller),
                // while `Path` must survive so the key's own head
                // still truncates.
                Contract hc = c;
                hc.defaults = Contract::Defaults::AsWritten;
                head_ok = spell_impl(*n.children[0], out, hc, head_pos);
            }
            if (!head_ok) {
                // An unspellable head is a plain `false` — the
                // engine's own answer, and A9's retirement value for
                // `Contract::Fallback`.
                if (!act && !c.head_verbatim) return false;
                out.resize(rollback);
                return false;
            }
            // A3 — `Defaults::Strip`: the args `build_mapping`
            // appended after the registry keyed the user-written
            // shape are skipped (CB-203/CB-205).
            const bool do_strip =
                act && c.defaults == Contract::Defaults::Strip;

            if (do_fill && c.fill_gap == Contract::FillGap::Exact) {
                // lookup.cpp / lower_type.cpp: walk the PRIMARY's
                // parameter list and take the arg or its default at
                // every position. A missing primary is the one thing
                // that falls back; everything else fails outright, as
                // both copies did.
                const Node* params = fill_params;
                const std::size_t n_params = params->children.size();
                // w110 (#2122) — a class template's trailing parameter
                // PACK ([temp.param]/14: it is the last one) takes every
                // remaining argument, zero or more ([temp.arg.general]/2)
                // — the same list the instantiator files the key with
                // (`sel<>`, `ov<long int, double>`). Read as one ordinary
                // position it had no default for an empty pack and no
                // room for a second argument, so every variadic base but
                // a one-argument one spelled nothing here and
                // `instantiated_base_scope` never found its instance.
                const Node* last_param =
                    n_params ? params->children.back().get() : nullptr;
                const bool trailing_pack = last_param && last_param->is_pack;
                if (n_args > n_params && !trailing_pack) return false;
                out += '<';
                for (std::size_t i = 0; i < n_params; ++i) {
                    if (trailing_pack && i + 1 == n_params) {
                        for (std::size_t k = i; k < n_args; ++k) {
                            const Node* pa = args->children[k].get();
                            if (!pa) return false;
                            if (k > 0) out += ", ";
                            if (!spell_argument(*pa, k, out)) {
                                return false;
                            }
                        }
                        break;
                    }
                    if (i > 0) out += ", ";
                    const Node* arg_n =
                        (i < n_args) ? args->children[i].get() : nullptr;
                    if (!arg_n) {
                        arg_n = param_default_of(params->children[i].get());
                    }
                    if (!arg_n) return false;
                    if (!spell_argument(*arg_n, i, out)) {
                        return false;
                    }
                }
                out += '>';
                return true;
            }

            out += '<';
            bool need_comma = false;
            std::size_t physical = 0;
            for (std::size_t i = 0; i < n_args; ++i) {
                const Node* a = args->children[i].get();
                if (!a) return false;
                const bool marked = act && arg_is_default_filled(*a, c);
                if (do_strip && marked) {
                    if (do_fill) ++physical;   // still occupies a slot
                    continue;
                }
                if (do_fill) {
                    // overload_types.cpp: `Tmpl<>` parses with an empty
                    // placeholder arg, so an arg whose spelling comes
                    // back EMPTY counts as physically absent and the
                    // defaults completion below covers its slot.
                    std::string scratch;
                    if (!spell_argument(*a, i, scratch)) {
                        return false;
                    }
                    if (scratch.empty()) continue;
                    ++physical;
                    if (need_comma) out += ", ";
                    need_comma = true;
                    out += scratch;
                    continue;
                }
                if (need_comma) out += ", ";
                // CB-212: arg positions route through the hook
                // so alias-template TIDs collapse to their
                // underlying type identity.
                if (!spell_argument(*a, i, out)) return false;
                need_comma = true;
            }
            if (do_fill) {
                // overload_types.cpp's `StopAtFirstGap`: complete the
                // MISSING TRAILING args from the head template's
                // parameter defaults, and stop at the first parameter
                // that has none. A head with no primary simply does
                // not fill.
                if (const Node* params = fill_params) {
                    for (std::size_t k = physical;
                         k < params->children.size(); ++k) {
                        const Node* defv =
                            param_default_of(params->children[k].get());
                        if (!defv) break;
                        if (need_comma) out += ", ";
                        need_comma = true;
                        // The appended subtree is spelled AS IS: the
                        // instantiator keys the instance with the
                        // default RESOLVED (`equal_to<>` + appended
                        // `void` -> `equal_to<void>`).
                        if (!spell_argument(*defv, k, out)) {
                            return false;
                        }
                    }
                }
            }
            out += '>';
            return true;
        }
        case NodeKind::PointerType:
            if (n.children.empty()) return false;
            if (!spell_inner_type(*n.children[0], out, c, pos)) return false;
            out += '*';
            return true;
        case NodeKind::ReferenceType: {
            // #1227 — `punct_id` IS the `&` vs `&&` discriminator (there
            // is no separate `RValueReference` node kind), so the arm
            // MUST read it: spelling `&` unconditionally filed
            // `bump<int&>` and `bump<int&&>` under ONE key, ran one body
            // and shared one static. An UNSTAMPED node is UNDEFINED, not
            // `&` (the two other consumers default it OPPOSITE ways —
            // lower_type.cpp reads `&`, substitute.cpp's [dcl.ref]/6
            // collapser reads `&&`), so the speller REFUSES it and the
            // caller takes its no-identity path rather than inventing a
            // spelling. Every builder in src/ stamps; the refusal is the
            // assertion that keeps it that way.
            if (n.children.empty()) return false;
            const char* ref_spelling = nullptr;
            if (n.punct_id == PunctuatorId::Amp) {
                ref_spelling = "&";
            } else if (n.punct_id == PunctuatorId::LogicalAnd) {
                ref_spelling = "&&";
            }
            if (!ref_spelling) {
                note_spell_event();
                if (keydbg::enabled()) {
                    std::fprintf(stderr,
                                 "[unstamped-ref] ReferenceType with no "
                                 "punct_id reached a KEY position at "
                                 "%u:%u - refused\n",
                                 static_cast<unsigned>(n.start_loc.line),
                                 static_cast<unsigned>(n.start_loc.column));
                }
                return false;
            }
            // #1350 — [dcl.ref]/6, TEXTUALLY. The child is not always a
            // type that spells without a reference of its own: an alias
            // whose TARGET is a reference (`using reference = T&;`) is
            // PEELED by the NameRef / QualifiedName arms below, so
            // `Tr<int>::lref&` spelled `int&` for the child and then
            // appended `&` — `int&&`, an LVALUE keyed as an rvalue
            // reference, and `Box<Tr<int>::lref&>` MERGED with
            // `Box<int&&>` (the #1227 collision shape, reached again the
            // day #1204 made the class-scope member-alias peel fire).
            // `rref&&` grew a fourth `&` the same way. A reference to a
            // reference does not exist, so the collapse belongs to every
            // contract, in the one engine: `&` unless BOTH sides are
            // `&&`. Reading it off the spelled child is exact, not a
            // heuristic — this arm is the ONLY `&` emitter in the
            // speller (every other arm ends on an identifier, `*`,
            // `::*`, `>`, `)` or `]`), so a trailing `&` in `inner` can
            // only be a reference this arm produced.
            std::string inner;
            if (!spell_inner_type(*n.children[0], inner, c, pos)) return false;
            bool inner_lv = false;
            bool inner_is_ref = false;
            if (inner.size() >= 2 && inner.compare(inner.size() - 2, 2,
                                                   "&&") == 0) {
                inner.erase(inner.size() - 2);
                inner_is_ref = true;
            } else if (!inner.empty() && inner.back() == '&') {
                inner.pop_back();
                inner_is_ref = true;
                inner_lv = true;
            }
            out += inner;
            if (inner_is_ref) {
                out += (n.punct_id == PunctuatorId::Amp || inner_lv)
                           ? "&"
                           : "&&";
            } else {
                out += ref_spelling;
            }
            return true;
        }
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
            if (!spell_inner_type(*n.children[0], out, c, pos)) return false;
            // #1983 — a qualified member function type ends in a
            // keyword or `&`: `int() const M::*`, not `int() constM::*`.
            // Only then: every other spelling is unchanged.
            if (n.children[0]->kind == NodeKind::FunctionType
                && !out.empty() && out.back() != ')') {
                out += ' ';
            }
            if (!spell_inner_type(*n.children[1], out, c, pos)) return false;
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
            if (!spell_inner_type(*n.children[0], out, c, pos)) return false;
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
            //
            // #1487 — the return type and every parameter type are
            // ARGUMENT-like positions of the type identity: they go
            // through the same CB-212 / #1313 reduction a template
            // argument does (`spell_arg_via_hook`), so an alias that
            // only the ENVIRONMENT can reduce (`std::size_t` =
            // `decltype(sizeof(0))`, an alias-template
            // specialization) spells the same identity it spells as a
            // class-template argument.
            if (n.children.empty()) return false;
            if (!spell_arg_via_hook(*n.children[0], out, c, pos)) return false;
            // #1983 — a member function type's cv-qualifier-seq and
            // ref-qualifier are part of the type ([dcl.fct]/1):
            // `int (M::*)() const` and `int (M::*)()` are two types,
            // two keys. Stamped by the parser's member-pointer
            // declarator rules on the FuncDef carriers. (The exception
            // spec is likewise part of identity (#1461).
            const auto close_params = [&]() {
                out += ')';
                if (n.keyword_id == KeywordId::Const) out += " const";
                if (n.is_volatile_method) out += " volatile";
                if (n.punct_id == PunctuatorId::Amp) out += " &";
                else if (n.punct_id == PunctuatorId::LogicalAnd) out += " &&";
                if (n.is_noexcept) out += " noexcept";
            };
            out += '(';
            if (n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::ParamList) {
                const Node& params = *n.children[1];
                // [dcl.fct]/4 — a SOLE unnamed `void` parameter is the
                // empty list: `R(void)` and `R()` are ONE type (#1487
                // r2), so they spell one key.
                const Node* p0 = params.children.size() == 1
                    ? params.children[0].get() : nullptr;
                if (p0 && p0->kind == NodeKind::ParamDecl
                    && p0->children.size() == 1 && p0->children[0]
                    && p0->children[0]->kind == NodeKind::BuiltinType
                    && p0->children[0]->keyword_id == KeywordId::Void) {
                    close_params();
                    return true;
                }
                bool first = true;
                bool variadic = false;
                for (const auto& pc : params.children) {
                    if (!pc) continue;
                    if (pc->kind == NodeKind::VariadicEllipsis) {
                        variadic = true;
                        continue;
                    }
                    if (pc->kind != NodeKind::ParamDecl) continue;
                    if (pc->children.empty() || !pc->children[0]) continue;
                    if (!first) out += ", ";
                    first = false;
                    if (!spell_function_parameter(*pc->children[0], out, c, pos)) {
                        return false;
                    }
                }
                // [dcl.fct]/3 — the C-style ellipsis is part of the
                // parameter-type-list: `int(*)(...)` and `int(*)()`
                // are two types, two keys (they used to share one
                // instance, one body, one set of statics). Spelled
                // the way clang prints it.
                if (variadic) out += first ? "..." : ", ...";
            }
            close_params();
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
                    // #1493 — a declared type that still names an
                    // unbound template parameter (`decltype(value)`
                    // for `const U& value`, read in the PRIMARY's
                    // body) is TYPE-dependent: it has no identity
                    // yet, and spelling it keyed the decoy
                    // `rr<const U&>`.
                    if (subtree_has_unbound_template_param(
                            *dn.children[0])) {
                        return false;
                    }
                    // #2643 — a declared type that still spells a
                    // placeholder (`auto r = f(t);` before
                    // `resolve_auto_types`, or `decltype(r) z;` over
                    // such an `r`) is the ABSENCE of a type, not the
                    // type `auto`: spelling it keyed the decoy
                    // `kind<auto>`, which every other still-`auto`
                    // operand then resolved against. Not spelled
                    // here; the reduction below answers it (the
                    // authority deduces through the initializer, or
                    // declines a placeholder).
                    if (!spells_placeholder_type(*dn.children[0])) {
                        if (const NodePtr entity = ast_helpers::captured_entity_type(dn))
                            return spell_impl(*entity, out, c, pos);
                        return spell_impl(*dn.children[0], out, c, pos);
                    }
                }
            }
            // #1306 — `decltype(<lambda-expression>)` denotes the
            // closure type, and `lower_lambdas` — which runs before
            // any key is spelled — named that class on the
            // LambdaExpr's `text`: the datum `infer_decltype_type`
            // reads when the CB-212 hook reduces the argument for the
            // registration path. Spelled HERE, in the engine, so the
            // hook-less contracts (the scope walk, the as-registered
            // key) agree with the registry: `using L = decltype([](int
            // x) {…}); Box<L>` was filed as `Box<__lambda_4>` through
            // the hook while every other contract spelled `Box<L>`
            // (a `>>> DRIFT` under `CPPLET_DBG_KEYS=1`). The hook's
            // spelling is the bare closure name in every case it
            // succeeds — the closure is hoisted to namespace scope,
            // numbered once across the whole program by
            // `lower_lambdas`, and a `--program` run keys
            // `Box<__lambda_0>` / `Box<__lambda_1>` without a TU
            // marker (measured) — so this leg is byte-identical to it.
            // A closure still carrying an unbound template parameter
            // is declined as the hook declines it (`has_dependent`).
            if (inner.kind == NodeKind::LambdaExpr && !inner.text.empty()
                && !subtree_has_unbound_template_param(n)) {
                out.append(inner.text.data(), inner.text.size());
                return true;
            }
            // c1 (#1620 residue) - a `decltype` that is NOT an argument
            // by itself but the operand of a declarator wrapper
            // (`dv<decltype(beg(dv<V&>()))&>`, the in-place reduction
            // of `dv<it_t<V>&>`; `X<decltype(e)*>`, `const
            // decltype(e)`) still denotes ONE type
            // ([dcl.type.decltype]/1), and that type is exactly what the
            // environment's argument reduction answers for the same
            // node at an argument position (`spell_arg_via_hook` ->
            // `alias_reduce_hook` -> `try_reduce_decltype_arg`, the one
            // decltype authority with its dependent / placeholder /
            // unspellable refusals). The wrapper arms spell their child
            // with `spell_impl`, which never consulted it, so the whole
            // type had NO identity: the call `dv<...&>()` was never
            // pinned (`materialize_one reject no-identity`), its
            // `decltype` inferred nothing, and a member returning
            // `decltype(*std::declval<std::ranges::iterator_t<V>&>())`
            // or `range_reference_t<V>` lowered with no return type.
            // Asked here, in the engine, so every contract spells a
            // wrapped `decltype` as it spells the unwrapped one. A
            // reduction that is itself a `decltype` is not an answer.
            if (InstanceLookupState& env = instance_lookup();
                env.reduce_arg) {
                const Node* reduced = reduce_arg_memo(env, n, *c.target_info);
                if (reduced && reduced->kind != NodeKind::DecltypeExpr) {
                    const std::size_t pre = out.size();
                    if (spell_impl(*reduced, out, c, pos)
                        && out.size() > pre) {
                        return true;
                    }
                    out.resize(pre);
                }
            }
            return false;
        }
        case NodeKind::QualifiedType: {
            // `const T` / `volatile T` etc. The keyword is the
            // qualifier; the type proper is in children[0].
            if (n.children.empty() || !n.children[0]) return false;
            if (n.keyword_id != KeywordId::Const
                && n.keyword_id != KeywordId::Volatile) {
                out += keyword_spelling(n.keyword_id);
                out += ' ';
                return spell_inner_type(*n.children[0], out, c, pos);
            }
            // H4 — where the cv goes depends on what the operand
            // spells (`apply_cv_to_spelling`): `const P` with P = int*
            // is `int* const`, never `const int*`.
            std::string inner;
            if (!spell_inner_type(*n.children[0], inner, c, pos)) return false;
            CvSet add;
            add.c = n.keyword_id == KeywordId::Const;
            add.v = n.keyword_id == KeywordId::Volatile;
            out += apply_cv_to_spelling(inner, add);
            return true;
        }
        case NodeKind::NullPtrLit:
            out += "nullptr";
            return true;
        case NodeKind::IntegerLit:
            out += std::to_string(n.int_value);
            return true;
        case NodeKind::CharLit: {
            if (!n.ud_suffix.empty()) return false;
            // #1228 / #2098: identity uses the same complete code-unit
            // value as constant evaluation and runtime lowering.
            const auto value = ast_literals::character_value(n, *c.target_info);
            if (!value) return false;
            out += std::to_string(*value);
            return true;
        }
        case NodeKind::FloatLit:
            // #1228 — a floating NTTP argument's value; a placeholder
            // parameter's argument also spells its type, through
            // `spell_integral_nttp` before it reaches here (#2604).
            spell_float_literal_value(n, out);
            return true;
        case NodeKind::BoolLit:
            // BoolLit uses `keyword_id` (True/False) for the value
            // in instantiate_keys.cpp's spell helper but `int_value` in
            // lookup.cpp's; both encode the same bit. Prefer
            // `keyword_id` since that's what the resolver sets
            // directly for `true` / `false` literals.
            out += (n.keyword_id == KeywordId::True
                    || n.int_value != 0) ? "true" : "false";
            return true;
        case NodeKind::UnaryOp:
            // An address constant has entity identity, not an integer
            // value. Recurse through the same qualified-name contract
            // used by all registry and lookup callers.
            if (n.punct_id == PunctuatorId::Amp && n.children.size() == 1
                && n.children[0]
                && (n.children[0]->kind == NodeKind::NameRef
                    || n.children[0]->kind == NodeKind::QualifiedName)) {
                out += '&';
                if (spell_argument_entity(*n.children[0], out, c, /*is_entity=*/true)) return true;
                return spell_impl(*n.children[0], out, c, pos);
            }
            [[fallthrough]];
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
            if (eval_const_nttp(n, v, *c.target_info)) {
                out += std::to_string(v);
                return true;
            }
            // #1228, MEASURED AND NOT TAKEN HERE — see run/local/
            // 1228-report.md. `std::function<std::string()>`: a NILADIC
            // function TYPE in a template-argument position parsed as a
            // CallExpr over a type-shape callee (the functional-cast
            // shape `T()`), not as a `FunctionType`, and this leg
            // answers only for a BUILTIN callee (`int()` → 0). Teaching
            // THIS leg to spell it was declined: the speller would have
            // hidden a parse that was wrong for every consumer.
            // #1311 fixed it one layer up instead — the resolver
            // re-kinds `CallExpr(Type, ArgList())` in a template-
            // argument slot to `FunctionType` ([temp.arg]/3), so the
            // node that reaches here IS a FunctionType and the
            // FunctionType leg spells it. That also lands the effect
            // #1228 measured and held back: with the value now TYPED,
            // the base-slot gate of lower_class_init.cpp (#1051 C5),
            // which asks `require_typed` — "has a type" — and not "has
            // the RIGHT type", stops refusing `D d{ std::move(g), 5 }`
            // for `struct Base { int a; int b; }` (an INVALID program
            // clang rejects) and brace elision writes the class value
            // into `int a` silently instead of trapping. That hole is
            // #1245 — and it was reachable already with ANY typed
            // unrelated class value (`Other g; D d{ g, 5 }` exits 50 on
            // bb35592c), so #1311 opened no new path, it typed one more
            // producer; pinned by tests/unit/tree_ir/aggregate_base_
            // slot_typed_wrong_type (the golden shows the elision;
            // #1245's fix flips it to a refusal). Valid programs are
            // unaffected.
            return n.kind == NodeKind::ParenExpr && n.children.size() == 1 && n.children[0]
                && spell_impl(*n.children[0], out, c, pos);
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

bool spell_head_verbatim(const Node& n, std::string& out,
                         const target::TargetInfo&) {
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

bool spell_nttp_argument(const Node& arg, const Node& param,
                                     std::string& out,
                                     const target::TargetInfo& ti,
                                     const Node* type_binding) {
    return spell_integral_nttp(arg, &param, out, ti, type_binding);
}

bool same_nttp_argument(const Node& x, const Node& y, const Node& param,
                        const target::TargetInfo& ti, const Node* type_binding) {
    if (param.kind != NodeKind::TemplateNonTypeParam || param.children.empty()
        || !param.children[0]) return false;
    std::string sx;
    std::string sy;
    if (spell_nttp_argument(x, param, sx, ti, type_binding)
        && spell_nttp_argument(y, param, sy, ti, type_binding))
        return !sx.empty() && sx == sy && sx.find("<expr>") == std::string::npos;
    // `T N` of an enclosing template, `typename Id<T>::type N`: a type this
    // does not name. No reference (it binds to no rvalue), and no class
    // to deduce (`template<class U> struct F`, `F N`).
    const Node* const type = ast_helpers::peel_cv(param.children[0].get());
    if (semantics::nttp_identity_of_param(param) != semantics::NttpIdentity::Structural
        || !type || (type->kind != NodeKind::NameRef && type->kind != NodeKind::QualifiedName
                     && type->kind != NodeKind::DecltypeExpr)
        || !value_category::is_rvalue_expr_shape_proven(x)
        || !value_category::is_rvalue_expr_shape_proven(y)) return false;
    const ::Declaration* d = type->resolved_decl;
    if (!d && type->kind == NodeKind::QualifiedName && type->children.back())
        d = type->children.back()->resolved_decl;
    if (d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl) return false;
    const auto vx = semantics::nttp_value(x, ti);
    return vx && vx == semantics::nttp_value(y, ti);
}

const Node* nttp_type_binding(const Node& param, const Node* binding) {
    if (binding || param.kind != NodeKind::TemplateNonTypeParam || param.children.empty())
        return binding;
    const Node* t = ast_helpers::peel_cv(param.children[0].get());
    return t && (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName
                 || t->kind == NodeKind::DecltypeExpr) ? t : nullptr;
}

semantics::NttpIdentity nttp_identity_bound(semantics::NttpIdentity identity,
                                            const Node* type_binding,
                                            const target::TargetInfo& ti) {
    if (identity == semantics::NttpIdentity::Structural) {
        // r4 — only an enumeration whose enumerators key by value on
        // every spelling (`semantics::enumeration_value_keyable`); any
        // other keeps base's structural identity.
        const ::Declaration* e = enumeration_of_binding(type_binding, ti);
        if (e && semantics::enumeration_value_keyable(*e)) {
            return semantics::NttpIdentity::Value;
        }
        if (integral_type_of_binding(type_binding, ti)) return semantics::NttpIdentity::Value;
    }
    return identity;
}

bool respell_enumerator_by_value(std::string& out, std::size_t pre,
                                 const Node* param, const Node* type_binding,
                                 const target::TargetInfo& ti) {
    if (!param || param->kind != NodeKind::TemplateNonTypeParam
        || pre > out.size()
        || out.find("::", pre) == std::string::npos) {
        return false;
    }
    // The enumeration the parameter has: `T`'s binding for a `T V`, else
    // its declared type (`template<E V>`, through any alias of `E`).
    const ::Declaration* e = nullptr;
    if (type_binding) {
        e = enumeration_of_binding(type_binding, ti);
    } else if (!param->children.empty() && param->children[0]) {
        e = enumeration_of_binding(param->children[0].get(), ti);
    }
    if (!e || !semantics::enumeration_value_keyable(*e)) return false;
    // `enumeration_value_keyable` admits only owners this spells in
    // full (namespaces and plain classes); its false return means "no
    // prefix", not a failure.
    std::string head;
    spell_owner_class_prefix(*e, head, /*with_namespace=*/true);
    head.append(e->name.data(), e->name.size());
    head += "::";
    if (out.size() <= pre + head.size()
        || out.compare(pre, head.size(), head) != 0) {
        return false;
    }
    const std::string_view rest(out.data() + pre + head.size(),
                                out.size() - pre - head.size());
    for (const char ch : rest) {
        if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '_')) {
            return false;
        }
    }
    const ::Declaration* en = semantics::enumerator_named_in(*e, rest);
    const std::optional<std::int64_t> v =
        en ? semantics::enumerator_value(*en, ti) : std::nullopt;
    if (!v) return false;
    out.resize(pre);
    out += std::to_string(*v);
    return true;
}

std::optional<std::int64_t> enumeration_nttp_value(const Node& arg,
                                                   const target::TargetInfo& ti) {
    if (auto v = semantics::nttp_value(arg, ti)) return v;
    if (const ::Declaration* en = enumerator_through_reduction(arg, ti)) {
        return semantics::enumerator_value(*en, ti);
    }
    return std::nullopt;
}

namespace {
// What the type `t` stands for, one alias on; null when nothing.
const Node* reduced_binding_step(const Node& t, const target::TargetInfo& ti) {
    // The engine's own alias peel (an alias whose target no pin
    // chain reaches: `using D = decltype(E::a)`, `W<int>::type`).
    if (const Node* p = peel_alias_target(t); p && p != &t) return p;
    InstanceLookupState& env = instance_lookup();
    if (!env.reduce_arg) return nullptr;
    const Node* r = reduce_arg_memo(env, t, ti);
    return r != &t ? r : nullptr;
}
}  // namespace

const ::Declaration* enumeration_of_binding(const Node* type,
                                            const target::TargetInfo& ti) {
    // The pinned chain first (`enumeration_type_decl_named`: cv, a
    // namespace / member / dependent-member alias the instance pinned),
    // then the hops the key's own argument spelling takes
    // (`spell_arg_via_hook`'s environment reduction — an alias
    // template, `AT<int>`). Bounded like every alias chase.
    const Node* t = type;
    for (int hop = 0; t && hop < 4; ++hop) {
        // A type that cannot name an enumeration answers at once — the
        // common `integral_constant<bool, …>` binding never reaches the
        // reduction below.
        const Node* k = ast_helpers::peel_cv(t);
        if (!k) return nullptr;
        switch (k->kind) {
            case NodeKind::BuiltinType:
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
            case NodeKind::ArrayType:
            case NodeKind::FunctionType:
            case NodeKind::MemberPointerType:
                return nullptr;
            default:
                break;
        }
        if (const ::Declaration* e = semantics::enumeration_type_decl_named(*t)) {
            return e;
        }
        // `decltype(E::a)`: an enumerator has its enumeration's type
        // ([dcl.enum]/5) — the engine's DecltypeExpr leg spells it so.
        if (t->kind == NodeKind::DecltypeExpr && t->children.size() == 1
            && t->children[0]) {
            const auto lt = semantics::nttp_literal_type(*t->children[0], ti);
            if (lt && lt->category == 4 && lt->enumeration) {
                return lt->enumeration;
            }
        }
        t = reduced_binding_step(*t, ti);
    }
    return nullptr;
}

std::optional<target::IntKind> integral_type_of_binding(const Node* type,
                                                        const target::TargetInfo& ti) {
    const Node* t = type;
    for (int hop = 0; t && hop < 4; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t) return std::nullopt;
        if (const auto k = semantics::integral_type_kind(*t)) return k;
        if (t->kind == NodeKind::DecltypeExpr && t->children.size() == 1 && t->children[0]) {
            // `decltype(sizeof 0)`; an unparenthesized name has its declared type.
            const auto lt = semantics::nttp_literal_type(*t->children[0], ti);
            if (lt && lt->category == 3 && t->children[0]->kind != NodeKind::ParenExpr)
                return static_cast<target::IntKind>(lt->detail);
        }
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
            && t->kind != NodeKind::TemplateId && t->kind != NodeKind::DecltypeExpr)
            return std::nullopt;
        t = reduced_binding_step(*t, ti);
    }
    return std::nullopt;
}

std::size_t nttp_param_type_index(const Node* param, const Node* params) {
    if (!param || !params || param->kind != NodeKind::TemplateNonTypeParam
        || param->children.empty() || !param->children[0]) {
        return SIZE_MAX;
    }
    const Node* t = ast_helpers::peel_cv(param->children[0].get());
    if (!t || t->kind != NodeKind::NameRef) return SIZE_MAX;
    for (std::size_t j = 0; j < params->children.size(); ++j) {
        const Node* p = params->children[j].get();
        if (p == param) break;   // only an EARLIER parameter
        if (p && p->kind == NodeKind::TemplateTypeParam && !p->is_pack
            && ast_helpers::template_param_name(*p) == t->text) {
            return j;
        }
    }
    return SIZE_MAX;
}

std::optional<bool> equal_pointer_constants(const Node& l, const Node& r, const target::TargetInfo& ti) {
    const auto a = pointer_constant(l, ti);
    const auto b = a ? pointer_constant(r, ti) : std::nullopt;
    if (!b) return std::nullopt;
    if (a->at.empty() || b->at.empty()) return a->at == b->at;
    if (a->at == b->at) return true;
    if (a->one_of_many || b->one_of_many) return std::nullopt;
    if (a->root != b->root) {
        // The end of one array may be where another object begins; the first element is no end.
        const auto may_be_end = [](const std::string& at) {
            return at.back() == ']' && at.compare(at.size() - std::min<std::size_t>(at.size(), 3), 3, "[0]") != 0;
        };
        return may_be_end(a->at) || may_be_end(b->at) ? std::nullopt : std::optional<bool>(false);
    }
    // `&s.a` and `&s.b`, `&a[1]` and `&a[2]`; `&s` and `&s.a` may be one address.
    const std::string& shorter = a->at.size() < b->at.size() ? a->at : b->at;
    const std::string& longer = a->at.size() < b->at.size() ? b->at : a->at;
    const bool within = longer.compare(0, shorter.size(), shorter) == 0
        && (longer[shorter.size()] == '.' || longer[shorter.size()] == '[');
    return within ? std::nullopt : std::optional<bool>(false);
}

std::optional<bool> pointer_constant_is_set(const Node& e, const target::TargetInfo& ti) {
    const auto p = pointer_constant(e, ti);
    if (!p) return std::nullopt;
    return !p->at.empty();
}

ArgumentParameter parameter_of_argument(const Node& head, const Node& args, std::size_t i) {
    const Node* const params = fill_param_list(head, Contract{});
    ArgumentParameter out;
    out.param = template_param_at(params, i);
    const std::size_t type = nttp_param_type_index(out.param, params);
    if (type < args.children.size()) out.type_binding = args.children[type].get();
    return out;
}

bool spell_template_id(const Node& head_leaf,
                       const std::vector<const Node*>& args,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out, const target::TargetInfo& ti) {
    if (!spell_head(head_leaf, out, ti)) return false;
    const Node* params = fill_param_list(head_leaf, registry_key(ti));
    out += '<';
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i) out += ", ";
        if (!args[i]) return false;
        const Node* p = template_param_at(params, i);
        const std::size_t tj = nttp_param_type_index(p, params);
        const Node* binding = tj < args.size() ? args[tj] : nullptr;
        if (spell_integral_nttp(*args[i], p, out, ti, binding)) continue;
        const std::size_t pre = out.size();
        if (!spell_arg(*args[i], out, ti)) return false;
        respell_enumerator_by_value(out, pre, p, binding, ti);
    }
    out += '>';
    return true;
}

bool spell_template_id(const Node& head_leaf, const Node* arg_list,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out, const target::TargetInfo& ti) {
    std::vector<const Node*> args;
    if (arg_list) {
        args.reserve(arg_list->children.size());
        for (const auto& c : arg_list->children) args.push_back(c.get());
    }
    return spell_template_id(head_leaf, args, spell_head, spell_arg, out, ti);
}


// #1347 — the key's OWN head takes its declaring namespace. See the
// declaration in canonical_name.h for the full rationale; the two
// narrowings are here:
//   * NAMESPACE scope only. A class-NESTED template's owner chain is
//     spelled by instantiate_materialize.cpp's own walk (#1175), which
//     deliberately differs from `spell_owner_class_prefix` on an
//     instance / template-primary owner, so qualifying such a head
//     through this helper would spell a string the registry never
//     filed.
//   * never an INSTANCE Declaration (`Thing<int>`): its name already
//     carries the arguments, so prefixing it would mint
//     `a::Thing<int><int>`.
// The unnamed / inline skip and the `$tuN::` TU marker (#1026) come
// from the ONE shared helper, so a head and an argument qualify
// identically by construction.
bool spell_head_ns_prefix(const ::Declaration& d, std::string& out) {
    if (d.name.empty() || !d.ast_node) return false;
    if (d.ast_node->kind != NodeKind::ClassDecl
        && d.ast_node->kind != NodeKind::EnumDecl) {
        return false;
    }
    if (d.name.find('<') != std::string_view::npos) return false;
    if (!d.owning_scope || d.owning_scope->kind != ScopeKind::Namespace) {
        return false;
    }
    return spell_owner_class_prefix(d, out, /*with_namespace=*/true);
}

bool spell_head_ns_prefix(const Node& head, std::string& out) {
    const ::Declaration* d = head_decl(head);
    return d && spell_head_ns_prefix(*d, out);
}

}  // namespace canonical
