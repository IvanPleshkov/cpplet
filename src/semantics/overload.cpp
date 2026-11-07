#include <cstring>
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/overload.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/adl.h"
#include "semantics/aggregate.h"
#include "semantics/validate_narrowing.h"
#include "semantics/validate_member_access.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/key_id.h"
#include "semantics/lookup.h"
#include "semantics/object_class.h"
#include "semantics/ref_binding.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Hoisted out of this file's anonymous namespace by #1495: the
// conditional-operator arm of `infer_type` (deduce.cpp) asks the
// SAME question — "are these two spellings one type?" — and one
// question gets one predicate (#1052). Declared in overload.h.
// #1385 — the SAME type reaching the ranker under two structurally
// different spellings, because the two spellings live in two
// different instance BODIES. The registry files ONE instance per
// canonical key, so `typedef pair<int,int> PI; vector<PI>` and the
// `vector<pair<int,int>>` that `map<int,int>`'s own body asks for
// share one entry — but the body kept is whichever request
// materialised FIRST, and its `_alloc` field is typed with THAT
// request's vocabulary. Hand that field to
// `allocator_traits<allocator<pair<int,int>>>::construct(Alloc&, …)`
// — a member template of the OTHER spelling's instance — and the
// pair is `allocator<PI>` vs `allocator<pair<int, int>>`:
// structurally different, canonically one type.
//
// `types_equal` is structural, `same_pinned_type` needs a Type pin on
// the whole node (a TemplateId has none), and `conversion_rank`'s
// side-channel `alias_target_type` peel below only peels an alias at
// the TOP of the type — never one nested in a template ARGUMENT. So
// the pair ranked incompatible, the member template was never
// instantiated, and the call lowered to `Placeholder "call target
// unresolved"`.
//
// Type identity is CANONICAL identity: ask the registry-key contract,
// the one speller whose job is "two semantically equivalent type
// spellings produce identical output" (it peels every non-dependent
// alias, at any depth). Deliberately narrow — a NAMED type shape only
// (NameRef / QualifiedName / TemplateId; pointer, reference and
// cv wrappers are the callers' business and reach here peeled), both
// sides must spell, and the `<alias-depth-exceeded` / `<expr>`
// escape hatches the speller emits for shapes it cannot name are
// refused so two unspellable nodes never collapse into one type.
//
// #2128 — and identity does not depend on whether a DEFAULTED template
// argument was written ([temp.arg]/9): `vector<int>` and
// `vector<int, allocator<int>>` are one type. The registry-key
// contract spells a template-id AS WRITTEN, which agrees only once
// `build_mapping` has default-filled the node in place — and a node
// nothing requested an instance through (`is_same<vector<int>,
// vector<int, allocator<int>>>::value` folded straight from the
// specialisations) never was. So when the two spellings differ but
// name the same template, the short side is completed by the ONE
// completer (`complete_defaulted_template_args`, specialize.cpp — the
// partial-spec matcher's and the deducer's) on a copy and both are
// spelled again. The head test keeps the retry off every pair of
// unrelated types.
//
// H3 root 1 (#2152 #2041 #1614 #1597; #1575 #1754 #822 through
// `__is_same`) — and identity does not stop at the NAMED shapes.
// `src6<long>::type` IS `long`, `const A1` IS `const S1`, `PA` (`using
// PA = A1*`) IS `S1*`, `A1&` IS `S1&` ([dcl.typedef]/2: an alias names
// the type it denotes, at any position). Those pairs are NOT asked of
// the speller — its spellings collide where identity does not (cv over
// an indirection: `const P` with P = int* spells like pointer-to-const;
// an alias declared in a namespace whose target is a member of a
// namespaced class template spells like the global one) — but decided
// by STRUCTURE (`same_type_by_structure` below): aliases peeled by the
// reductions the key applies, the wrapper skeleton compared node by
// node with cv at each level, the named leaves by DECLARATION identity.
// It only ever CONFIRMS: what it cannot prove keeps the answer the
// named-shape spelling gave (false for every other shape).
namespace {

constexpr unsigned kStructCvConst = 1u;
constexpr unsigned kStructCvVolatile = 2u;

// The answer of `StructuralTypeIdentity::core` for one node (every
// ranking asks the same argument and parameter nodes once per
// candidate, and every ranking of a pass the same declarations). The core is OWNED by the
// entry (a copy), so no borrow from the environment or from the asking
// node outlives the question that made it; `undecided` carries
// the #2172 mark of a walk through an undecided pick to every reader.
struct StructuralCoreEntry {
    // No reduction was made: the core is the asking node itself with
    // its cv stripped, recomputed on every hit (never a copy of
    // ANOTHER node with the same key).
    bool unreduced = false;
    const Node* core = nullptr;
    NodePtr owned;
    unsigned cv = 0;
    bool undecided = false;
};
// The memo lives for one PIPELINE PASS of one compilation: it is
// emptied whenever the environment's pass generation moves (a pass
// boundary, an `InstanceLookupScope` installed or removed — #291: no
// state leaks into the next compilation), and when it grows past a
// bound, so a large TU pays memory for one pass's working set at most.
// The memo key: a 128-bit digest of a node's CONTENT (see
// `StructuralTypeIdentity::fingerprint`).
struct StructuralKey {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    bool operator==(const StructuralKey& o) const {
        return a == o.a && b == o.b;
    }
};
struct StructuralKeyHash {
    std::size_t operator()(const StructuralKey& k) const {
        return static_cast<std::size_t>(k.a ^ (k.b * 0x9e3779b97f4a7c15ULL));
    }
};
using StructuralMemo =
    std::unordered_map<StructuralKey, StructuralCoreEntry, StructuralKeyHash>;
StructuralMemo& structural_memo() {
    static StructuralMemo memo;
    static std::uint64_t generation = 0;
    constexpr std::size_t kMaxEntries = std::size_t{1} << 17;
    const std::uint64_t now = canonical::instance_lookup_pass_generation();
    if (now != generation || memo.size() > kMaxEntries) {
        memo.clear();
        generation = now;
    }
    return memo;
}

// The content key of a node, by SERIAL, for one ranking (one outermost
// `SpellMemoScope` — the time6 invariant: within a `pick_best` nothing
// changes a node's content, which is what lets the speller remember
// spellings and reductions by serial). `ok` false = the node is past
// the key's size bound. Consulted only while the speller is quiescent,
// as the speller's own memo is.
struct SerialKeyEntry {
    StructuralKey key;
    bool ok = false;
};
std::unordered_map<std::uint64_t, SerialKeyEntry>* serial_key_memo() {
    static std::unordered_map<std::uint64_t, SerialKeyEntry> memo;
    static std::uint64_t scope = 0;
    const std::uint64_t now = canonical::spell_memo_scope_id();
    if (now == 0 || !canonical::spell_state_quiescent()) return nullptr;
    if (now != scope) {
        memo.clear();
        scope = now;
    }
    return &memo;
}

class StructuralTypeIdentity {
public:
    // T2 (#2300) — the [temp.arg]/9 default completion this walk asks
    // spells keys, so it runs for one target.
    explicit StructuralTypeIdentity(const target::TargetInfo& ti) : ti_(ti) {}
    bool same(const Node& a, const Node& b) {
        return cmp(a, 0, b, 0, 0);
    }
    // A reduction this question used went through an undecided pick.
    bool undecided() const { return undecided_; }
    // The question ran out of its reduction budget (see `reduce_once`).
    bool gave_up() const { return gave_up_; }
    // Both nodes are TYPE shapes — the question is never asked of a
    // value (an explicit spec's `Sp<1000>` against `Sp<Sp<0>::v>::v`).
    static bool both_type_shapes(const Node& a, const Node& b) {
        return type_shape(a) && type_shape(b);
    }

private:
    const target::TargetInfo& ti_;
    // Trees handed over by the environment's reductions live for the
    // question (and only for it).
    std::vector<NodePtr> keep_;
    bool undecided_ = false;
    // A BUDGET, not a depth: one question performs at most this many
    // environment reductions, then answers "not proven" (= the
    // prefix's answer). A chain of NTTP members (`Sp<Sp<…>::v>::v`,
    // 400-level `K<L<N - 1>::v>`) re-entered the instantiator's
    // reductions at every level of every comparison; the key and the
    // matcher already bound that work, and this reader adds none.
    static constexpr int kReductionBudget = 64;
    int reductions_ = 0;
    bool gave_up_ = false;

    static bool type_dependent(const Node& n) { return n.is_dependent; }

    // One hop of the reductions the registry key applies to a type at
    // any position: the environment's alias-template / `decltype` /
    // alias-of-a-class-template-id reduction, then the alias peel (an
    // alias, a member typedef of an instance — `peel_alias_target`'s
    // C-5a leg). Null when nothing reduces.
    const Node* reduce_once(const Node& n) {
        switch (n.kind) {
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
            case NodeKind::DecltypeExpr:
                break;
            default:
                return nullptr;
        }
        if (type_names_class_directly(n)) return nullptr;
        if (gave_up_ || ++reductions_ > kReductionBudget) {
            gave_up_ = true;
            return nullptr;
        }
        if (NodePtr r = canonical::reduce_arg_in_environment(n)) {
            const Node* raw = r.get();
            keep_.push_back(std::move(r));
            return raw;
        }
        if (n.kind == NodeKind::NameRef
            || n.kind == NodeKind::QualifiedName) {
            bool cut = false;
            const Node* t = canonical::peel_alias_target(n, &cut);
            if (t && t != &n && !cut) return t;
        }
        return nullptr;
    }

    // Peel every alias at the TOP and gather the cv-qualifiers that sit
    // over the core (a QualifiedType may itself be behind an alias:
    // `const P` reads cv{const} over P's target `int*`, i.e. `int*
    // const`). Null on a dependent node or a reduction chain that does
    // not end.
    // The memo key: the node's own content — kind, text, keyword,
    // punctuator, modifiers, value, PIN, children — not its serial.
    // Instantiation hands every comparison a fresh copy of the same
    // written type (`range_value_t<vector<int>>` in each instance
    // signature), and its reduction (an instance member walk) is the
    // expensive part; two copies with the same content and the same
    // pins reduce alike. Empty (= do not remember) past a size bound.
    // The key is a 128-bit DIGEST of those fields (each fed as a token,
    // children bracketed), not a text spelling of them: it is asked of
    // every reducible node of every question, and a text key (one
    // `to_string` per field, then a string hash and compare) was most of
    // a question's cost. The size bound is still the text's: `len`
    // counts the characters `kind:text:kw,punct,mods,value,pin` + flags +
    // the floating value's bits + `(children)` would take, checked at
    // each node's entry.
    struct KeyBuilder {
        std::uint64_t a = 0x243f6a8885a308d3ULL;
        std::uint64_t b = 0x13198a2e03707344ULL;
        std::size_t len = 0;
        static std::uint64_t fmix(std::uint64_t x) {
            x ^= x >> 33;
            x *= 0xff51afd7ed558ccdULL;
            x ^= x >> 33;
            x *= 0xc4ceb9fe1a85ec53ULL;
            x ^= x >> 33;
            return x;
        }
        void put(std::uint64_t v) {
            a = fmix(a ^ v) + 0x9e3779b97f4a7c15ULL;
            b = fmix(b + v * 0xbf58476d1ce4e5b9ULL + 0x94d049bb133111ebULL);
        }
        void put_text(std::string_view t) {
            put(t.size());
            std::uint64_t w = 0;
            std::size_t filled = 0;
            for (const char ch : t) {
                w = (w << 8) | static_cast<unsigned char>(ch);
                if (++filled == 8) {
                    put(w);
                    w = 0;
                    filled = 0;
                }
            }
            if (filled) put(w);
        }
    };
    template <class Int>
    static std::size_t decimal_len(Int v) {
        char buf[32];
        const auto r = std::to_chars(buf, buf + sizeof buf, v);
        return static_cast<std::size_t>(r.ptr - buf);
    }
    static bool fingerprint(const Node& n, KeyBuilder& k) {
        if (k.len > 2048) return false;
        const auto kind = static_cast<int>(n.kind);
        const auto kw = static_cast<int>(n.keyword_id);
        const auto punct = static_cast<int>(n.punct_id);
        const auto mods = static_cast<unsigned long long>(n.type_modifiers);
        const auto ival = static_cast<long long>(n.int_value);
        const auto pin = reinterpret_cast<std::uintptr_t>(n.resolved_decl);
        // [dcl.fct]/13 — `noexcept` and a member function's `volatile`
        // are part of a function type (`types_equal` reads both).
        const unsigned flags = (n.is_dependent ? 1u : 0u)
                               | (n.is_pack ? 2u : 0u)
                               | (n.is_noexcept ? 4u : 0u)
                               | (n.is_volatile_method ? 8u : 0u);
        k.len += decimal_len(kind) + 1 + n.text.size() + 1 + decimal_len(kw)
                 + 1 + decimal_len(punct) + 1 + decimal_len(mods) + 1
                 + decimal_len(ival) + 1 + decimal_len(pin)
                 + (n.is_dependent ? 1u : 0u) + (n.is_pack ? 1u : 0u)
                 + (n.is_noexcept ? 1u : 0u) + (n.is_volatile_method ? 1u : 0u)
                 + 16 + 1 + (n.float_ext ? 21u : 0u);
        k.put(static_cast<std::uint64_t>(kind));
        k.put_text(n.text);
        k.put(static_cast<std::uint64_t>(kw));
        k.put(static_cast<std::uint64_t>(punct));
        k.put(mods);
        k.put(static_cast<std::uint64_t>(ival));
        k.put(static_cast<std::uint64_t>(pin));
        k.put(flags);
        // #2300 T5 — the value's exact bits (`std::to_string` printed six
        // decimals: 1e-10 and 2e-10 shared a fingerprint), plus a soft
        // literal's stamp.
        {
            std::uint64_t bits = 0;
            std::memcpy(&bits, &n.float_value, sizeof bits);
            k.put(bits);
            if (n.float_ext) {
                k.put(n.float_ext_se);
                k.put(n.float_ext_sig);
            }
        }
        k.put(0x28);   // '('
        for (const auto& c : n.children) {
            if (!c) {
                k.len += 1;
                k.put(0x5f);   // '_'
            } else if (!fingerprint(*c, k)) {
                return false;
            }
            k.len += 1;
            k.put(0x20);
        }
        k.len += 1;
        k.put(0x29);   // ')'
        return true;
    }

    const Node* core(const Node& n, unsigned& cv) {
        // A node no reduction rewrites (a wrapper, a builtin, a name
        // pinned to a class directly) is its own core: no memo, no key.
        bool reducible = false;
        unsigned top_cv = 0;
        const Node* top = top_core(n, top_cv, reducible);
        if (!top) return nullptr;
        if (!reducible) {
            cv |= top_cv;
            return top;
        }
        SerialKeyEntry k;
        std::unordered_map<std::uint64_t, SerialKeyEntry>* by_serial =
            serial_key_memo();
        bool known = false;
        if (by_serial) {
            auto f = by_serial->find(n.serial);
            if (f != by_serial->end()) {
                k = f->second;
                known = true;
            }
        }
        if (!known) {
            KeyBuilder kb;
            k.ok = fingerprint(n, kb);
            k.key = StructuralKey{kb.a, kb.b};
            if (by_serial) by_serial->emplace(n.serial, k);
        }
        if (!k.ok) return core_walk(n, cv);
        const StructuralKey key = k.key;
        StructuralMemo& memo = structural_memo();
        auto it = memo.find(key);
        if (it == memo.end()) {
            StructuralCoreEntry e;
            const long before = undecided_alias_pick_count();
            const int reductions_before = reductions_;
            const Node* c = core_walk(n, e.cv);
            e.unreduced = reductions_ == reductions_before || !c;
            e.undecided = undecided_alias_pick_count() != before;
            // A walk cut by the budget is no answer to remember.
            if (gave_up_) {
                if (e.undecided) undecided_ = true;
                cv |= e.cv;
                return c;
            }
            // A reduced core is a copy: the entry outlives the node that
            // made it.
            if (c && !e.unreduced) {
                e.owned = deep_copy(*c);
                c = e.owned.get();
            }
            e.core = c;
            it = memo.emplace(key, std::move(e)).first;
        }
        if (it->second.unreduced) {
            if (it->second.undecided) undecided_ = true;
            return it->second.core ? core_strip_cv(n, cv) : nullptr;
        }
        if (it->second.undecided) undecided_ = true;
        cv |= it->second.cv;
        return it->second.core;
    }

    // Whether `reduce_once` may rewrite `n` (asked of a node that is
    // not a QualifiedType).
    static bool may_reduce(const Node& n) {
        switch (n.kind) {
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
            case NodeKind::DecltypeExpr:
                return !type_names_class_directly(n);
            default:
                return false;
        }
    }

public:
    // `core_walk` up to its FIRST reduction, with no reduction made and
    // nothing remembered: the cv over the top and the node the walk
    // would hand to `reduce_once`. `reducible` false = that node is the
    // core itself (nothing rewrites it); null exactly where `core_walk`
    // answers null before reducing anything.
    static const Node* top_core(const Node& n, unsigned& cv,
                                bool& reducible) {
        reducible = false;
        const Node* cur = &n;
        for (int hop = 0; hop < 32; ++hop) {
            if (type_dependent(*cur)) return nullptr;
            if (cur->kind != NodeKind::QualifiedType) {
                reducible = may_reduce(*cur);
                return cur;
            }
            if (cur->children.size() != 1 || !cur->children[0]) {
                return nullptr;
            }
            if (cur->keyword_id == KeywordId::Const) {
                cv |= kStructCvConst;
            } else if (cur->keyword_id == KeywordId::Volatile) {
                cv |= kStructCvVolatile;
            } else {
                return nullptr;
            }
            cur = cur->children[0].get();
        }
        return nullptr;
    }
    static bool named_kind(const Node& n) {
        return n.kind == NodeKind::NameRef
               || n.kind == NodeKind::QualifiedName
               || n.kind == NodeKind::TemplateId;
    }

private:
    // The cv-stripping half of `core_walk`, no reduction.
    const Node* core_strip_cv(const Node& n, unsigned& cv) {
        const Node* cur = &n;
        while (cur->kind == NodeKind::QualifiedType && cur->children.size() == 1
               && cur->children[0]) {
            if (cur->keyword_id == KeywordId::Const) {
                cv |= kStructCvConst;
            } else if (cur->keyword_id == KeywordId::Volatile) {
                cv |= kStructCvVolatile;
            } else {
                return nullptr;
            }
            cur = cur->children[0].get();
        }
        return cur;
    }

    const Node* core_walk(const Node& n, unsigned& cv) {
        const Node* cur = &n;
        for (int hop = 0; hop < 32; ++hop) {
            if (type_dependent(*cur)) return nullptr;
            if (cur->kind == NodeKind::QualifiedType) {
                if (cur->children.size() != 1 || !cur->children[0]) {
                    return nullptr;
                }
                if (cur->keyword_id == KeywordId::Const) {
                    cv |= kStructCvConst;
                } else if (cur->keyword_id == KeywordId::Volatile) {
                    cv |= kStructCvVolatile;
                } else {
                    return nullptr;
                }
                cur = cur->children[0].get();
                continue;
            }
            const Node* r = reduce_once(*cur);
            if (!r || r == cur) return cur;
            cur = r;
        }
        return nullptr;
    }

    static const Declaration* leaf_decl(const Node& n) {
        if (n.resolved_decl) return n.resolved_decl;
        if (n.kind == NodeKind::QualifiedName && !n.children.empty()
            && n.children.back()) {
            return n.children.back()->resolved_decl;
        }
        return nullptr;
    }

    static bool one_decl(const Declaration* a, const Declaration* b) {
        if (!a || !b) return false;
        return a == b || (a->ast_node && a->ast_node == b->ast_node);
    }

    // A declaration whose identity is NOT one type: a member of a class
    // TEMPLATE (`Outer<int>::In` and `Outer<long>::In` share the
    // primary's member declaration) or anything under a template
    // parameter list.
    static bool decl_in_template(const Declaration& d) {
        for (const Scope* s = d.owning_scope; s; s = s->parent) {
            if (s->kind == ScopeKind::TemplateParams) return true;
            if (s->kind == ScopeKind::Class && s->owning_decl
                && (s->owning_decl->is_template
                    || s->owning_decl->template_decl_node)) {
                return true;
            }
        }
        return false;
    }

    static bool class_or_enum(const Declaration& d) {
        return d.ast_node && (d.ast_node->kind == NodeKind::ClassDecl
                              || d.ast_node->kind == NodeKind::EnumDecl);
    }

    static bool type_shape(const Node& n) {
        switch (n.kind) {
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
            case NodeKind::BuiltinType:
            case NodeKind::QualifiedType:
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
            case NodeKind::ArrayType:
            case NodeKind::MemberPointerType:
            case NodeKind::FunctionType:
            case NodeKind::DecltypeExpr:
                return true;
            default:
                return false;
        }
    }

    // Two template argument lists, position by position: a type by
    // structure, anything else (a value) only when written alike.
    bool same_args(const Node& la, const Node& lb, int depth) {
        if (la.children.size() != lb.children.size()) return false;
        for (std::size_t i = 0; i < la.children.size(); ++i) {
            const Node* x = la.children[i].get();
            const Node* y = lb.children[i].get();
            if (!x || !y) return false;
            if (x->is_pack || y->is_pack || x->is_dependent
                || y->is_dependent) {
                return false;
            }
            if (types_equal(*x, *y)) continue;
            if (type_shape(*x) && type_shape(*y)
                && cmp(*x, 0, *y, 0, depth + 1)) {
                continue;
            }
            return false;
        }
        return true;
    }

    // A class-template-id `H<args…>` whose head is pinned to a class
    // template that is not itself a member of a class template.
    bool same_class_template_id(const Node& a, const Node& b, int depth) {
        if (a.children.size() < 2 || b.children.size() < 2
            || !a.children[0] || !b.children[0] || !a.children[1]
            || !b.children[1]
            || a.children[1]->kind != NodeKind::TemplateArgList
            || b.children[1]->kind != NodeKind::TemplateArgList) {
            return false;
        }
        const Declaration* da = leaf_decl(*a.children[0]);
        const Declaration* db = leaf_decl(*b.children[0]);
        if (!one_decl(da, db) || !class_or_enum(*da) || !da->is_template
            || decl_in_template(*da)) {
            return false;
        }
        if (same_args(*a.children[1], *b.children[1], depth)) return true;
        if (a.children[1]->children.size()
            == b.children[1]->children.size()) {
            return false;
        }
        // [temp.arg]/9 — `C<long>` IS `C<long, int>` for a defaulted
        // second parameter: the ONE completer, on copies.
        NodePtr ca = complete_defaulted_template_args(a, ti_);
        NodePtr cb = complete_defaulted_template_args(b, ti_);
        if (!ca && !cb) return false;
        const Node& xa = ca ? *ca : a;
        const Node& xb = cb ? *cb : b;
        if (xa.children.size() < 2 || xb.children.size() < 2
            || !xa.children[1] || !xb.children[1]) {
            return false;
        }
        return same_args(*xa.children[1], *xb.children[1], depth);
    }

    // A member of a class-template INSTANCE, `Outer<int>::In` or
    // `Outer<int>::In<long>` (the parser spells the latter as a
    // TemplateId whose head is the QualifiedName): the instance it is
    // qualified with (the template-id right before the member's name)
    // and the member's own name — one name of one class names one
    // entity of it, whatever that member is (a nested class, or an
    // alias whose peel did not reduce it). Null `owner` otherwise.
    struct MemberOfInstance {
        const Node* owner = nullptr;
        const Node* name = nullptr;   // the member's NameRef
        const Node* args = nullptr;   // its TemplateArgList, if any
    };
    static MemberOfInstance member_of_instance(const Node& n) {
        MemberOfInstance m;
        const Node* q = &n;
        const Node* args = nullptr;
        if (n.kind == NodeKind::TemplateId) {
            if (n.children.size() < 2 || !n.children[0] || !n.children[1]
                || n.children[0]->kind != NodeKind::QualifiedName) {
                return m;
            }
            q = n.children[0].get();
            args = n.children[1].get();
        }
        if (q->kind != NodeKind::QualifiedName || q->children.size() < 2) {
            return m;
        }
        const Node* last = q->children.back().get();
        const Node* before = q->children[q->children.size() - 2].get();
        if (!last || !before || before->kind != NodeKind::TemplateId) {
            return m;
        }
        if (last->kind == NodeKind::TemplateId) {
            if (args || last->children.size() < 2 || !last->children[0]
                || !last->children[1]
                || last->children[0]->kind != NodeKind::NameRef) {
                return m;
            }
            args = last->children[1].get();
            last = last->children[0].get();
        }
        if (last->kind != NodeKind::NameRef || last->text.empty()) return m;
        m.owner = before;
        m.name = last;
        m.args = args;
        return m;
    }

    // The named leaves: a class / enum by its pinned declaration; a
    // class-template-id by its template and its arguments; a member of
    // an instance by the instance and its name.
    bool same_named(const Node& a, const Node& b, int depth) {
        const MemberOfInstance ma = member_of_instance(a);
        const MemberOfInstance mb = member_of_instance(b);
        if (ma.owner || mb.owner) {
            if (!ma.owner || !mb.owner) return false;
            if (ma.name->text != mb.name->text) return false;
            if (!ma.args != !mb.args) return false;
            if (!same_class_template_id(*ma.owner, *mb.owner, depth)) {
                return false;
            }
            if (ma.args
                && (ma.args->kind != NodeKind::TemplateArgList
                    || mb.args->kind != NodeKind::TemplateArgList
                    || !same_args(*ma.args, *mb.args, depth))) {
                return false;
            }
            return true;
        }
        // Anything else qualified THROUGH a template-id (`A<int>::B::C`)
        // is not decided here.
        auto through_tid = [](const Node& n) {
            const Node* q = &n;
            if (n.kind == NodeKind::TemplateId) {
                if (n.children.empty() || !n.children[0]) return true;
                q = n.children[0].get();
            }
            if (q->kind != NodeKind::QualifiedName) return false;
            for (std::size_t i = 0; i + 1 < q->children.size(); ++i) {
                if (!q->children[i]
                    || q->children[i]->kind == NodeKind::TemplateId) {
                    return true;
                }
            }
            return false;
        };
        if (through_tid(a) || through_tid(b)) return false;
        if (a.kind == NodeKind::TemplateId || b.kind == NodeKind::TemplateId) {
            if (a.kind != b.kind) return false;
            return same_class_template_id(a, b, depth);
        }
        const Declaration* da = leaf_decl(a);
        const Declaration* db = leaf_decl(b);
        // A bare name pinned to a class TEMPLATE (or a partial
        // specialisation) is its injected-class-name — one name for
        // every instance — never an identity.
        return one_decl(da, db) && class_or_enum(*da) && !da->is_template
               && !da->template_decl_node && !decl_in_template(*da);
    }

    static int ref_form(const Node& r) {
        if (r.punct_id == PunctuatorId::Amp) return 1;
        if (r.punct_id == PunctuatorId::LogicalAnd) return 2;
        return 0;   // unstamped: undefined (CLAUDE.md), never decided
    }

    // [dcl.ref]/6 — collapse a reference to a reference (`R&&` with
    // R = int& is `int&`). Returns the referent and the form; null on
    // an unstamped node.
    const Node* collapse_ref(const Node& r, int& form) {
        form = ref_form(r);
        if (!form || r.children.empty() || !r.children[0]) return nullptr;
        const Node* referent = r.children[0].get();
        for (int hop = 0; hop < 8; ++hop) {
            unsigned cv = 0;
            const Node* c = core(*referent, cv);
            if (!c) return nullptr;
            if (c->kind != NodeKind::ReferenceType) return referent;
            const int inner = ref_form(*c);
            if (!inner || c->children.empty() || !c->children[0]) {
                return nullptr;
            }
            if (inner == 1) form = 1;
            referent = c->children[0].get();
        }
        return nullptr;
    }

    // `a` with the cv `cva` applied from outside (an array's element
    // inherits the cv over the array, [dcl.array]/6) vs the same for b.
    bool cmp(const Node& a, unsigned cva, const Node& b, unsigned cvb,
             int depth) {
        if (depth > 64) return false;
        const Node* x = core(a, cva);
        const Node* y = core(b, cvb);
        if (!x || !y) return false;
        // [dcl.ref]/1 — cv applied to a reference through an alias or a
        // template parameter is ignored.
        if (x->kind == NodeKind::ReferenceType) cva = 0;
        if (y->kind == NodeKind::ReferenceType) cvb = 0;
        auto named = [](const Node& n) {
            return n.kind == NodeKind::NameRef
                   || n.kind == NodeKind::QualifiedName
                   || n.kind == NodeKind::TemplateId;
        };
        if (named(*x) && named(*y)) {
            return cva == cvb && same_named(*x, *y, depth);
        }
        if (x->kind != y->kind) return false;
        if (x->kind == NodeKind::ArrayType) {
            if (x->children.empty() || y->children.empty()
                || !x->children[0] || !y->children[0]) {
                return false;
            }
            const Node* ea = x->children.size() >= 2 ? x->children[1].get()
                                                     : nullptr;
            const Node* eb = y->children.size() >= 2 ? y->children[1].get()
                                                     : nullptr;
            if (!ea != !eb) return false;
            if (ea && (ea->is_dependent || eb->is_dependent
                       || !types_equal(*ea, *eb))) {
                return false;
            }
            return cmp(*x->children[0], cva, *y->children[0], cvb,
                       depth + 1);
        }
        if (cva != cvb) return false;
        switch (x->kind) {
            case NodeKind::BuiltinType:
                return types_equal(*x, *y);
            case NodeKind::PointerType:
                if (x->children.empty() || y->children.empty()
                    || !x->children[0] || !y->children[0]) {
                    return false;
                }
                return cmp(*x->children[0], 0, *y->children[0], 0,
                           depth + 1);
            case NodeKind::ReferenceType: {
                int fa = 0;
                int fb = 0;
                const Node* ra = collapse_ref(*x, fa);
                const Node* rb = collapse_ref(*y, fb);
                if (!ra || !rb || fa != fb) return false;
                return cmp(*ra, 0, *rb, 0, depth + 1);
            }
            case NodeKind::MemberPointerType:
                if (x->children.size() < 2 || y->children.size() < 2
                    || !x->children[0] || !y->children[0]
                    || !x->children[1] || !y->children[1]) {
                    return false;
                }
                return cmp(*x->children[0], 0, *y->children[0], 0,
                           depth + 1)
                       && cmp(*x->children[1], 0, *y->children[1], 0,
                              depth + 1);
            case NodeKind::FunctionType: {
                // #2168: a parameter spelled by an alias is the same
                // type as its target. Recurse through the type slots,
                // retaining the function's qualifiers and arity.
                if (x->keyword_id != y->keyword_id
                    || x->punct_id != y->punct_id
                    || x->type_modifiers != y->type_modifiers
                    || x->is_noexcept != y->is_noexcept
                    || x->is_volatile_method != y->is_volatile_method
                    || x->children.size() != 2 || y->children.size() != 2
                    || !x->children[0] || !y->children[0]
                    || !x->children[1] || !y->children[1]
                    || x->children[1]->kind != NodeKind::ParamList
                    || y->children[1]->kind != NodeKind::ParamList) {
                    return false;
                }
                if (!cmp(*x->children[0], 0, *y->children[0], 0, depth + 1)) {
                    return false;
                }
                const auto& px = x->children[1]->children;
                const auto& py = y->children[1]->children;
                if (px.size() != py.size()) return false;
                for (std::size_t i = 0; i < px.size(); ++i) {
                    if (!px[i] || !py[i] || px[i]->kind != py[i]->kind) {
                        return false;
                    }
                    if (px[i]->kind == NodeKind::VariadicEllipsis) continue;
                    if (px[i]->kind != NodeKind::ParamDecl
                        || px[i]->is_pack != py[i]->is_pack
                        || px[i]->children.empty() || py[i]->children.empty()
                        || !px[i]->children[0] || !py[i]->children[0]
                        || !cmp(*px[i]->children[0], 0,
                                *py[i]->children[0], 0, depth + 1)) {
                        return false;
                    }
                }
                return true;
            }
            default:
                return false;
        }
    }
};

// Confirm-only: true when the two type nodes are PROVABLY one type by
// structure and declaration identity, through specialisation picks
// that were all decided (#2172: a pick over an argument that is not a
// value yet reads the primary as a GUESS — `cond_t<sm<T>::value, long,
// X>` "is" `long` for every T — and a guess never makes two types one).
bool same_type_by_structure(const Node& a, const Node& b,
                            const target::TargetInfo& ti) {
    if (!StructuralTypeIdentity::both_type_shapes(a, b)) return false;
    // The O(1) half, no reduction and no memo: when NEITHER top can be
    // rewritten by a reduction, the walk's first step compares these two
    // nodes as they stand — a different kind (other than two names,
    // which go to declaration identity) is "not proven" right here.
    {
        unsigned cva = 0;
        unsigned cvb = 0;
        bool ra = false;
        bool rb = false;
        const Node* x = StructuralTypeIdentity::top_core(a, cva, ra);
        const Node* y = StructuralTypeIdentity::top_core(b, cvb, rb);
        if (!ra && !rb) {
            if (!x || !y) return false;
            if (x->kind != y->kind
                && !(StructuralTypeIdentity::named_kind(*x)
                     && StructuralTypeIdentity::named_kind(*y))) {
                return false;
            }
        }
    }
    const long undecided_before = undecided_alias_pick_count();
    StructuralTypeIdentity id(ti);
    const bool same = id.same(a, b);
    return same && !id.undecided() && !id.gave_up()
           && undecided_alias_pick_count() == undecided_before;
}


bool same_named_spelling(const Node& a, const Node& b, const target::TargetInfo& ti);

}  // namespace

bool type_names_class_directly(const Node& n) {
    const Node* pinned = &n;
    if (n.kind == NodeKind::TemplateId) {
        if (n.children.empty() || !n.children[0]) return false;
        pinned = n.children[0].get();
    }
    const Declaration* d = nullptr;
    if (pinned->kind == NodeKind::NameRef) {
        d = pinned->resolved_decl;
    } else if (pinned->kind == NodeKind::QualifiedName) {
        d = pinned->resolved_decl;
        if (!d && !pinned->children.empty() && pinned->children.back()) {
            d = pinned->children.back()->resolved_decl;
        }
    }
    return d && d->ast_node
           && (d->ast_node->kind == NodeKind::ClassDecl
               || d->ast_node->kind == NodeKind::EnumDecl);
}

bool same_canonical_type(const Node& a, const Node& b, const target::TargetInfo& ti) {
    auto named_type_shape = [](const Node& n) {
        return n.kind == NodeKind::NameRef
               || n.kind == NodeKind::QualifiedName
               || n.kind == NodeKind::TemplateId;
    };
    if (named_type_shape(a) && named_type_shape(b)
        && same_named_spelling(a, b, ti)) {
        return true;
    }
    return same_type_by_structure(a, b, ti);
}

namespace {
// The prefix's answer for two NAMED shapes (#1385 / #2128 above).
bool same_named_spelling(const Node& a, const Node& b, const target::TargetInfo& ti) {
    std::string sa;
    if (!canonical::spell(a, sa, ti) || sa.empty()) return false;
    std::string sb;
    if (!canonical::spell(b, sb, ti) || sb.empty()) return false;
    if (sa != sb) {
        const std::size_t ha = sa.find('<');
        const std::size_t hb = sb.find('<');
        if (ha == std::string::npos || hb == std::string::npos
            || sa.compare(0, ha, sb, 0, hb) != 0) {
            return false;
        }
        NodePtr ca = complete_defaulted_template_args(a, ti);
        NodePtr cb = complete_defaulted_template_args(b, ti);
        if (!ca && !cb) return false;
        sa.clear();
        sb.clear();
        if (!canonical::spell(ca ? *ca : a, sa, ti) || sa.empty()) return false;
        if (!canonical::spell(cb ? *cb : b, sb, ti) || sb.empty()) return false;
        if (sa != sb) return false;
    }
    if (sa.find("<expr>") != std::string::npos) return false;
    if (sa.find(canonical::kAliasDepthExceeded) != std::string::npos) {
        return false;
    }
    return true;
}
}  // namespace

namespace {

// ---------------------------------------------------------------------
// #1394 — the viability VERDICT.
//
// `pick_best` already drops every `kRankIncompat` candidate and returns
// nothing when none survives, but `resolve_callee`'s pin site did
// `if (picked) callee.resolved_decl = picked;` with no else and no
// diagnostic: a call NO candidate can accept simply kept the pin
// ORDINARY LOOKUP gave it (declaration order, not rank) and lowered and
// ran. `int b = 3; g(b);` against `int g(A&)` ran; so did every #1394
// probe (`Holder<int>` bound to `g(n::Holder<int>&)`).
//
// The verdict is not decidable DURING the resolve cascade: a candidate
// that is not viable YET can become viable once a later instantiation
// round materialises what it needs (compiler.cpp's `run_pipeline`
// fixpoints — `--max-overload-hops` / `--max-resolve-rounds`,
// `CPPLET_DBG_CHAIN=1`). So the refusal is RECORDED per full walk (the
// record is cleared at the start of every `resolve_overloads`, and the
// registry-tail walk of `resolve_overloads_in_new_instances` records
// nothing because its walk is partial), and `run_pipeline` drains the
// LAST walk's records once nothing changes any more. "Nothing changed"
// is exactly the round the loop breaks on, so what survives there is
// "never", not "not yet".
//
// The record is TU-ROOT-ONLY. Only the walk of the tree WRITTEN in the
// translation unit can produce a verdict; every instance body is
// walked with recording disarmed (`resolve_one_instance_tree`), because
// cpplet instantiates a class template's members EAGERLY while C++
// instantiates a member only on use ([temp.inst]/3, gap #1398) — a
// member the program never calls exists here and would be judged
// against the instance's own T, rejecting valid programs. Until #1398
// makes instantiation lazy, a call inside any instance body is not
// judged at all.
struct UnviableCall {
    DiagnosticLocation loc;
    std::string message;
};
thread_local std::vector<UnviableCall> g_unviable_calls;
thread_local bool g_record_unviable = false;
// Depth of enclosing TemplateDecl nodes in the current walk: a call in
// an UNINSTANTIATED template body is ranked against arguments that do
// not exist yet, so the verdict never fires there.
thread_local int g_template_body_depth = 0;
// Failed deduction inside a requirement is a requirement failure, not a
// diagnostic at its enclosing declaration.
thread_local int g_requirement_depth = 0;
thread_local int g_decltype_depth = 0;
bool return_needs_deduction(const Node& n);
// c2-r2 — depth of instance-body walks (`resolve_one_instance_tree`, the
// ONE funnel every materialised instance is resolved through). An
// instance body is a copy of the pattern and carries the DEFINITION's
// `tu_order`; the ADL half of an operator's candidate set there is the
// point-of-instantiation lookup ([temp.dep.candidate]), so
// `resolve_operator` exempts it from the point-of-declaration rule.
thread_local int g_instance_body_depth = 0;
// #2235 review — > 0 while walking a body whose calls are NOT the program's
// own to judge: a `LambdaExpr`'s body left in place after `lower_lambdas`
// (its closure class carries the real copy), or a closure class hoisted
// out of a template, whose body still spells the template's parameters.
// Read only by the too-many-template-arguments verdict.
thread_local int g_verdict_mute_depth = 0;

// Pull the lookup-path out of a CallExpr's callee, returning empty if
// it's a shape we don't (yet) resolve overloads on — MemberAccess,
// ParenExpr-of-NameRef, etc.
//
// `TemplateId(NameRef, TemplateArgList)` is treated as a lookup of
// the inner NameRef plus a side-channel set of explicit template
// args (extracted separately by `explicit_template_args_of`). The
// picker seeds those args into the candidate's mapping before
// deduction so non-deducible NTTPs (`f<0>(x)` where `I` is a NTTP)
// still resolve.
// `allow_owner_prefix` (#657): mirrors the engine's rule — a NameRef
// naming a class-NESTED plain Type spells with its enclosing-class
// qualification, except as a non-first QualifiedName component
// (where the path already spells it). MUST stay byte-identical to
// canonical_name.cpp's spell_impl on these shapes; both route the
// prefix through canonical::spell_owner_class_prefix.
//
// `allow_ns_prefix` (#989): the same axis one level out — a NameRef
// naming a class/enum that lives in a NAMESPACE spells with that
// namespace chain. ARG positions only, exactly as in the engine
// (canonical_name.cpp's `spell_impl`), because that is where the
// registry key carries it: `vector<drv::Tok, allocator<drv::Tok>>`.
// A path component (a top-level component, a TemplateId HEAD, a
// QualifiedName piece) stays bare — those name a Declaration the
// scope walk looks up by its own unqualified name.
bool spell_tid_canonical(const Node& n, std::string& out, const target::TargetInfo& ti,
                          bool allow_owner_prefix = true,
                          bool allow_ns_prefix = false);

// #1049 A4 — the two default-arg companions of `spell_tid_canonical`
// (`_fill_defaults`, ~110 lines, and `_arg_strip_filled`, ~30) ARE the
// engine now, run under two presets of the scope-walk contract. What
// they existed to do is `Contract` data:
//
//   `scope_walk_fill()`  — the CB-135 receiver-key RETRY spelling.
//   The instantiator keys instances with default args RESOLVED
//   (`build_mapping` fills them before registration), so a receiver
//   whose declared type still carries the unfilled default
//   (`Searcher<int*, equal_to<>>`) misses the registry and the
//   materialised member template loses its owning class — the
//   searcher/#125 root cause. `Defaults::Fill` +
//   `FillGap::StopAtFirstGap` completes the missing trailing args from
//   the head template's parameter defaults;
//   `Path::LeafHead` is "the receiver's own head is keyed bare, nested
//   heads keep their spelling".
//
//   `scope_walk_strip()` — CB-167's mirror of the IR side, so CB-135's
//   receiver-type lookup spells nested TemplateIds the way the
//   registry keyed them BEFORE the instantiator mutated the same AST
//   node in place.
//
// Both used to set `strip_filled_set` (the wide
// `template_arg_is_default_filled` predicate: the flag OR the
// instantiator's live pointer-set); A9e retired that datum onto the
// `is_default_filled_arg` flag on a byte-identical capture A/B.
bool spell_tid_canonical_fill_defaults(const Node& n, std::string& out, const target::TargetInfo& ti) {
    // ENTRY `Pos::Head`: the copy's non-TemplateId leg was
    // `spell_tid_canonical(n, out, owner=true, ns=!top)` and `top` is
    // true at entry, so `ns=false` — `Pos::Head`. (A4 round 2 audited
    // all six wrappers' entry positions; the strip sibling below was
    // the one that was wrong.)
    return canonical::spell(n, canonical::scope_walk_fill(ti), out,
                            canonical::Pos::Head);
}

bool spell_tid_canonical_arg_strip_filled(const Node& n, std::string& out, const target::TargetInfo& ti) {
    // ENTRY POSITION `Pos::Arg`, not `Pos::Head` (A4 round 2). The copy
    // this replaced spelled its non-TemplateId / non-QualifiedName leg
    // at `allow_ns_prefix=true` and said so with the issue number
    // (92273ed1 overload.cpp:205: "#989 — this companion only ever
    // spells ARG positions … so a class/enum leaf here carries its
    // namespace"). `spell_template_id` hands this speller ARG nodes, so
    // entering at `Pos::Head` dropped the #989 prefix from a bare
    // NameRef bound to a namespace-scope class —
    // `Searcher<nn::Cur, equal_to<>>` became `Searcher<Cur, equal_to<>>`
    // (run/local/1049rv-l.in). `scope_walk_strip` is `Path::Full`, so
    // `Head` ≡ `PathFirst` for the TemplateId head and nothing else
    // moves.
    return canonical::spell(n, canonical::scope_walk_strip(ti), out,
                            canonical::Pos::Arg);
}

// Spell a TemplateId as one canonical path component, matching what
// the instantiator registers as the instance's Declaration name. Used
// to let the picker walk into instance scopes via the standard
// `walk_chain` lookup rather than reaching into the registry.
//
// #1049 A2 — this IS the shared engine (`canonical::spell`), run under
// the SCOPE-WALK contract (`canonical::scope_walk_path()`), and the two
// flags name the position the caller occupies (`canonical::Pos`). The
// hand-rolled mirror that lived here since a09d620 is gone; what it
// existed to protect is now data in the contract: `Alias::
// PeelNamespaceScope` peels a namespace/global-scope alias (CB-110 /
// #862 / #930 — the registry filed the instance under the PEELED
// spelling, so the walk must ask for that) and keeps a CLASS-scope
// alias literal (cb105 — an instance's member keys use the alias NAME,
// `container<int>::const_iterator`, so peeling it to `const int*`
// made `walk_chain` miss the instance scope; that is the regression
// the #405 delegation to the registry-key contract caused). The
// qualification questions (#657 owner class, #989 namespace) are the
// engine's `Pos` gating, the same one the registry key uses, so a
// scope-walk component and the key it must reach cannot drift on a
// wrapper leg any more (#1040 / #1043 were exactly such legs here).
//
// Flag → position: `allow_ns_prefix` is only ever true in an ARG
// position (`Pos::Arg` — owner AND namespace qualification);
// `allow_owner_prefix` alone is a path head / first component
// (`Pos::Head` — owner qualification only); neither is a later
// QualifiedName component (`Pos::PathRest` — bare). No caller asks
// for namespace-without-owner, which has no position.
bool spell_tid_canonical(const Node& n, std::string& out,
                          const target::TargetInfo& ti,
                          bool allow_owner_prefix,
                          bool allow_ns_prefix) {
    using canonical::Pos;
    const Pos pos = allow_ns_prefix    ? Pos::Arg
                  : allow_owner_prefix ? Pos::Head
                                       : Pos::PathRest;
    return canonical::spell(n, canonical::scope_walk_path(ti), out, pos);
}

std::vector<std::string_view> callee_path(const Node& callee, SymbolTable& st) {
    // CB-214: `static_cast<T&&>(x)(args)` — a named-cast wrapping a
    // variable/name. The cast adjusts value category for the callable-
    // object semantics (forwards an xvalue) but the entity being
    // called is the inner name. Peel the NamedCast so the callable-
    // object dispatch downstream can find the variable's class type
    // and its `operator()`. Source: `range_adaptor_closure`'s
    // rvalue-D friend `operator|`'s body
    // `static_cast<D&&>(closure)(static_cast<R&&>(r))`.
    if (callee.kind == NodeKind::NamedCast
        && callee.children.size() >= 2 && callee.children[1]) {
        return callee_path(*callee.children[1], st);
    }
    if (callee.kind == NodeKind::NameRef) {
        return {callee.text};
    }
    if (callee.kind == NodeKind::QualifiedName) {
        // QualifiedName whose components are mostly NameRef with at
        // most one TemplateId at a non-leaf position. The TemplateId
        // (e.g. `allocator_traits<allocator<int>>`) gets spelled as
        // its canonical instance name + interned, mirroring how the
        // instantiator files the instance Declaration; the prefix
        // NameRefs (`std::`) become separate path entries so the
        // existing `walk_chain` lookup descends namespaces correctly
        // before searching for the spelled instance. Without this
        // the picker bailed on `allocator_traits<…>::construct(...)`
        // and member templates never reached `instantiate_on_demand`.
        std::vector<std::string_view> parts;
        parts.reserve(callee.children.size());
        for (std::size_t k = 0; k < callee.children.size(); ++k) {
            const auto& c = callee.children[k];
            if (!c) return {};
            if (c->kind == NodeKind::NameRef) {
                parts.push_back(c->text);
            } else if (c->kind == NodeKind::TemplateId
                       && k + 1 < callee.children.size()) {
                if (c->children.empty()) return {};
                const Node& head = *c->children[0];
                std::string buf;
                if (head.kind == NodeKind::NameRef) {
                    if (!spell_tid_canonical(*c, buf, st.target_info())) return {};
                    parts.push_back(st.intern(buf));
                } else if (head.kind == NodeKind::QualifiedName) {
                    if (head.children.empty()) return {};
                    for (std::size_t hi = 0; hi + 1 < head.children.size(); ++hi) {
                        const auto& hc = head.children[hi];
                        if (!hc || hc->kind != NodeKind::NameRef) return {};
                        parts.push_back(hc->text);
                    }
                    const Node& head_leaf = *head.children.back();
                    if (head_leaf.kind != NodeKind::NameRef) return {};
                    // #1049 A5 — the shared `bare head + args` frame.
                    // SCOPE-WALK contract (`spell_tid_canonical`), and
                    // this leg keeps the ASYMMETRY it has always had:
                    // its args go through `allow_ns_prefix=false`,
                    // while the NameRef-head sibling ten lines up
                    // spells the same args with the flag ON (the
                    // TemplateId leg of `spell_tid_canonical`). That
                    // is the latent #1040 shape. The LEG is reachable
                    // — `ns::C<app::Tok>::f(t)` parses with a
                    // QualifiedName head, and
                    // `tree_interp/spell_template_id_qualified_head`
                    // pins it — but no corpus shape yet turns the
                    // asymmetry into a different lookup, which is why
                    // `spellers-probes/qualhead.in` (whose
                    // `std::allocator_traits<X>::f` parses FLAT) never
                    // reproduced it. So A5 makes it EXPLICIT rather
                    // than silently inherited from a default argument;
                    // the two contracts are reconciled in A2.
                    // #1347 — the key's own head carries its declaring
                    // NAMESPACE, so the path COMPONENT that names the
                    // instance has to carry it too: the walk enters
                    // `ns` through the components pushed above and then
                    // asks that scope for `ns::C<app::Tok>`, which is
                    // the name the instance is registered under there.
                    // Spelling the bare `C<app::Tok>` here left the
                    // member-template call unresolved
                    // (`tree_interp/spell_template_id_qualified_head`).
                    canonical::spell_head_ns_prefix(head, buf);
                    if (!canonical::spell_template_id(
                            head_leaf,
                            c->children.size() >= 2 ? c->children[1].get()
                                                    : nullptr,
                            canonical::spell_head_verbatim,
                            [](const Node& n, std::string& o, const target::TargetInfo& ti) {
                                return spell_tid_canonical(
                                    n, o, ti, /*allow_owner_prefix=*/true,
                                    /*allow_ns_prefix=*/false);
                            },
                            buf, st.target_info())) {
                        return {};
                    }
                    parts.push_back(st.intern(buf));
                } else {
                    return {};
                }
            } else {
                return {};
            }
        }
        return parts;
    }
    if (callee.kind == NodeKind::TemplateId
        && !callee.children.empty()) {
        const Node& head = *callee.children[0];
        // `f<args>(call_args)` — unqualified function template name.
        if (head.kind == NodeKind::NameRef) {
            return {head.text};
        }
        // `n::f<args>(call_args)` — qualified function template name.
        // Walk the QualifiedName components into the path so
        // `resolve_callee`'s `lookup` descends namespaces before
        // searching for the function template by its bare name.
        if (head.kind == NodeKind::QualifiedName) {
            // The qualifier can itself name a class-template instance.
            // Reuse the qualified path builder; only this outermost
            // TemplateId supplies the explicit function arguments.
            return callee_path(head, st);
        }
    }
    return {};
}

// Return the `TemplateArgList` of a TemplateId callee, or nullptr
// for any other callee shape.
const Node* explicit_template_args_of(const Node& callee) {
    if (callee.kind != NodeKind::TemplateId) return nullptr;
    if (callee.children.size() < 2) return nullptr;
    const Node& al = *callee.children[1];
    if (al.kind != NodeKind::TemplateArgList) return nullptr;
    return &al;
}

// Count actual `ParamDecl`s in a function declaration. The
// declaration's AST shape for FuncDef / FuncDecl is
// `(ReturnType, Name, ParamList, …)`, so the third child holds the
// param list. Destructors and constructors carry different shapes
// — dtors `(NameRef, [Block]?)` are always 0-param, ctors
// `(NameRef, ParamList, …)` keep their ParamList in slot 1.
int param_count(const Declaration& decl) {
    if (!decl.ast_node) return -1;
    const Node& d = *decl.ast_node;
    if (d.kind == NodeKind::DtorDef || d.kind == NodeKind::DtorDecl) {
        return 0;
    }
    if (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) {
        if (d.children.size() < 2) return -1;
        const Node& pl = *d.children[1];
        if (pl.kind != NodeKind::ParamList) return -1;
        int count = 0;
        for (const auto& c : pl.children) {
            if (c->kind == NodeKind::ParamDecl) ++count;
        }
        return count;
    }
    if (d.kind != NodeKind::FuncDef && d.kind != NodeKind::FuncDecl) return -1;
    if (d.children.size() < 3) return -1;
    const Node& pl = *d.children[2];
    if (pl.kind != NodeKind::ParamList) return -1;
    int count = 0;
    for (const auto& c : pl.children) {
        if (c->kind == NodeKind::ParamDecl) ++count;
    }
    return count;
}

// True when the candidate's parameter list ends in a C-style
// `...` — `int f(int, ...)` / `int f(...)`. The parser files that
// trailing token as a `VariadicEllipsis` sibling of the ParamDecls,
// so `param_count` (which counts ParamDecls only) reports the number
// of FIXED params and every arity check has to consult this to allow
// the extra args. Distinct from a template parameter pack, which
// rides `ParamDecl::is_pack`.
bool decl_has_c_ellipsis(const Declaration& decl) {
    if (!decl.ast_node) return false;
    const Node& d = *decl.ast_node;
    std::size_t pl_idx = SIZE_MAX;
    if (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) {
        pl_idx = 1;
    } else if (d.kind == NodeKind::FuncDef || d.kind == NodeKind::FuncDecl) {
        pl_idx = 2;
    }
    if (pl_idx == SIZE_MAX || d.children.size() <= pl_idx) return false;
    const Node& pl = *d.children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return false;
    for (const auto& c : pl.children) {
        if (c && c->kind == NodeKind::VariadicEllipsis) return true;
        if (c && c->kind == NodeKind::ParamDecl && c->is_pack
            && !decl.is_template) return true;
    }
    return false;
}

// Minimum number of arguments a caller must supply: total params minus
// the count of trailing params that carry a default initializer
// (`int x = 7` shape, parsed by `param-list` into a 3-child ParamDecl
// `(Type, Name, Init)`). Per [dcl.fct.default]/4 defaults are
// well-formed only at the tail of the parameter list, so we walk from
// the back and count consecutive defaulted params until we hit a non-
// defaulted one. Returns -1 on shape failure (matches `param_count`).
int param_count_min(const Declaration& decl) {
    if (!decl.ast_node) return -1;
    const Node& d = *decl.ast_node;
    if (d.kind == NodeKind::DtorDef || d.kind == NodeKind::DtorDecl) {
        return 0;
    }
    if (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) {
        if (d.children.size() < 2) return -1;
        const Node& pl_ctor = *d.children[1];
        if (pl_ctor.kind != NodeKind::ParamList) return -1;
        std::vector<const Node*> ctor_params;
        for (const auto& c : pl_ctor.children) {
            if (c->kind == NodeKind::ParamDecl) ctor_params.push_back(c.get());
        }
        int ctor_defaults = 0;
        for (auto it = ctor_params.rbegin(); it != ctor_params.rend(); ++it) {
            if ((*it)->children.size() >= 3) ++ctor_defaults;
            else break;
        }
        return static_cast<int>(ctor_params.size()) - ctor_defaults;
    }
    if (d.kind != NodeKind::FuncDef && d.kind != NodeKind::FuncDecl) return -1;
    if (d.children.size() < 3) return -1;
    const Node& pl = *d.children[2];
    if (pl.kind != NodeKind::ParamList) return -1;
    std::vector<const Node*> params;
    for (const auto& c : pl.children) {
        if (c->kind == NodeKind::ParamDecl) params.push_back(c.get());
    }
    int trailing_defaults = 0;
    for (auto it = params.rbegin(); it != params.rend(); ++it) {
        if ((*it)->children.size() >= 3) {
            ++trailing_defaults;
        } else {
            break;
        }
    }
    return static_cast<int>(params.size()) - trailing_defaults;
}

// A candidate callable with exactly ONE argument: it has a first
// parameter and every later parameter carries a default argument —
// the arity half of a converting constructor ([class.conv.ctor]) and
// of a copy / move constructor ([class.copy.ctor]/1-2: "either there
// are no other parameters or else all other parameters have default
// arguments"). One predicate for every "single-argument ctor" question.
bool callable_with_one_arg(const Declaration& decl) {
    const int n = param_count(decl);
    int n_min = param_count_min(decl);
    // A function parameter pack does not require an argument. Deduction
    // below decides its actual expansion (#2369).
    if (decl.is_template && decl.ast_node) {
        for (const auto& child : decl.ast_node->children) {
            if (!child || child->kind != NodeKind::ParamList) continue;
            for (const auto& p : child->children)
                if (p && p->kind == NodeKind::ParamDecl && p->is_pack) --n_min;
        }
    }
    return n >= 1 && n_min >= 0 && n_min <= 1;
}

// Yield the i-th ParamDecl's declared type slot. Returns nullptr on
// shape mismatch.
//
// #1241 — the ParamList index is per NODE KIND, exactly as
// `param_count` / `param_count_min` / `decl_has_c_ellipsis` above
// already spell it: a ctor is `(NameRef, ParamList, …)` and keeps its
// list at children[1]; a FuncDef/FuncDecl is `(ReturnType, Name,
// ParamList, …)` and keeps it at children[2]. This function used to
// read children[2] unconditionally, so for EVERY constructor it
// handed `rank_args_vec` a MemInitList / Block, found no ParamDecl,
// returned null — and `rank_args_vec` answered `kRankIncompat`. The
// consequence was that `pick_best` rejected every constructor taking
// at least one argument, so `resolve_callee` never pinned a
// constructor-call-by-class-name (`return S(v + n);` inside a member
// body, the injected-class-name shape) and the IR layer's by-name
// callee rescue was left to pick among the class's ctors by arity and
// SOURCE ORDER (bind_callsites.cpp; #1238's census: 6414 of 6498
// firings). The arity helpers were already ctor-aware, which is why
// the ctors looked viable to the rescue but ranked as incompatible
// here.
// The same read off a function NODE — `pick_best`'s [over.ics.rank]
// /3.2.3 arm asks it of a template's wrapped declaration, which is not
// the Declaration's `ast_node`.
static const Node* param_type_at_node(const Node& d, int i);
const Node* param_type_at(const Declaration& decl, int i) {
    if (!decl.ast_node) return nullptr;
    return param_type_at_node(*decl.ast_node, i);
}
static const Node* param_type_at_node(const Node& d, int i) {
    const std::size_t pl_idx =
        (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) ? 1 : 2;
    if (d.children.size() <= pl_idx) return nullptr;
    const Node& pl = *d.children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return nullptr;
    int idx = 0;
    for (const auto& c : pl.children) {
        if (c->kind != NodeKind::ParamDecl) continue;
        if (idx == i) {
            if (c->children.empty()) return nullptr;
            return c->children[0].get();
        }
        ++idx;
    }
    return nullptr;
}

// Conversion ranks. Lower = better match. Used by the overload
// picker to choose among arity-matching candidates: total rank
// across all arg positions decides the winner.
//
//   rank 0  : exact structural match (`int` vs `int`).
//   rank 1  : cv-qualification adjustment (`int` ↔ `const int`).
//   rank 2  : integer / floating *promotion* — widening within the
//             same numeric family (`char → int`, `int → long`,
//             `float → double`). Lossless.
//   rank 3  : numeric *conversion* — any other inter-numeric pair
//             (narrowing within a family, or any int↔float crossing).
//   rank 4  : user-defined conversion via `operator T()` on the
//             argument's class. Single hop only (no chains).
//   rank -1 : incompatible.
//
// The ladder is deliberately small. Standard C++ has many more sub-
// ranks (e.g. integral promotion vs floating-point promotion vs
// lvalue transformations); we don't need that fidelity yet.
// Ranks are scaled by 10 so each major step can carry a small
// 0..9 sub-rank offset used for tie-breaks per [over.ics.rank] —
// e.g. sign-preserving integer conversion beats sign-changing.
// The picker sums ranks across arg positions; the scaling keeps
// cross-band comparisons stable (any sub-rank fits inside one
// band's width).
constexpr int kRankExact          = 0;
constexpr int kRankCvAdjust       = 10;
constexpr int kRankPromotion      = 20;
constexpr int kRankConversion     = 30;
constexpr int kRankUserConversion = 40;
// [over.ics.ellipsis] — an argument matched by a C-style `...`
// parameter forms the *worst* conversion sequence, below every
// user-defined conversion. That ordering is the whole point of the
// `f(int)` / `f(...)` detection idiom: the ellipsis arm only wins
// when every other arm is non-viable.
constexpr int kRankEllipsis       = 50;
constexpr int kRankIncompat       = -1;

// Sub-rank offsets within `kRankConversion`. Per [conv.rank] and
// the standard's "promotion is better than conversion" + sign-
// preservation tie-break, plus [over.ics.rank]/3.3 boolean-
// conversion penalty.
constexpr int kSubConvSignPreserving = 0;  // `int → long`
constexpr int kSubConvSignChanging   = 1;  // `int → unsigned`
constexpr int kSubConvCrossFamily    = 2;  // `int → float`
constexpr int kSubConvPointerToVoid  = 3;  // `T* → void*`
constexpr int kSubConvBoolean        = 4;  // `T* / numeric → bool`

// [over.ics.rank]/3.2.6 — two conversion sequences that are
// indistinguishable except for the cv-qualification of the type the
// reference binds to (or the pointer points at) are ordered: the LESS
// cv-qualified referent wins. The identity arms already say this
// (kRankExact for the same cv, kRankCvAdjust when it differs); the
// derived-to-base arms said nothing, so `g(B&)` and `g(const B&)` both
// answered a flat kRankConversion for a non-const `D` argument, tied,
// and DECLARATION ORDER decided the call (#1442). One tick inside the
// Conversion band — it never combines with the numeric sub-ranks above
// (a class argument is not an arithmetic one), so its sharing a value
// with `kSubConvSignChanging` cannot make two different conversions
// compare equal. Charged once per EXTRA qualifier, so the widest value
// it can reach is 2 (`const volatile`) — still inside the band.
constexpr int kSubConvMoreCvQualifiedReferent = 1;

// Sub-rank offset within `kRankCvAdjust` for the function-pointer
// noexcept-stripping conversion ([conv.fctptr]/1). A pointer to a
// noexcept function converts to a pointer to a same-signature
// non-noexcept function — at the same rank cluster as a qualification
// adjustment, but slightly worse than exact so an overload taking the
// noexcept fn-ptr type wins the tie ([over.ics.rank]/3.4.3).
constexpr int kSubCvFnPtrDropNoexcept = 1;

// The reference-binding tie-break needs each argument's value category
// ([over.ics.rank]); it calls `value_category::is_lvalue_expr_shape`
// directly (the local `is_lvalue_arg` wrapper over it went away in
// #1052 D1). Shared with deduce.cpp's forwarding-reference deduction —
// see value_category.h. The CallExpr case is CB-72's
// (`cref(t.get())` with `T& get()` must be an lvalue so the deleted
// `cref(const T&&)` sibling loses) and the cast case is #404's
// (`static_cast<T&>(x)` must not pick `g(T&&)`).

// True iff `t` is an integer builtin: every kind the ONE mapping
// (`semantics::int_kind_of`, builtin_kinds.h) names — bool, the character
// types (`wchar_t`, `char8_t`, `char16_t`, `char32_t` included: T2,
// #2300), short, int, long, long long. Float / Double return false. Used
// by the preserved-sign rank tie-break.
bool is_integer_builtin(const Node& t) {
    return semantics::int_kind_of(t).has_value();
}

// True iff `t` is an unsigned integer builtin — the TARGET's signedness
// of its kind, so plain `char` and `wchar_t` answer what the target says
// (both signed on x86) instead of a table here.
bool is_unsigned_int(const Node& t, const target::TargetInfo& ti) {
    const std::optional<target::IntKind> k = semantics::int_kind_of(t);
    if (!k) return false;
    return !semantics::int_is_signed(*k, ti);
}

bool is_numeric_builtin(const Node& t) {
    if (is_integer_builtin(t)) return true;
    if (t.kind != NodeKind::BuiltinType) return false;
    return t.keyword_id == KeywordId::Float || t.keyword_id == KeywordId::Double;
}

bool is_bool_builtin(const Node& t) {
    return t.kind == NodeKind::BuiltinType
        && t.keyword_id == KeywordId::Bool;
}

bool is_void_builtin(const Node& t) {
    return t.kind == NodeKind::BuiltinType
        && t.keyword_id == KeywordId::Void;
}

// True iff (arg → param) is an *integral promotion* under
// [conv.prom] — the only widenings that rank as "promotion" in the C++
// standard: `param` is the ONE promotion rule's answer for `arg`
// (`semantics::promoted_int_kind`, T2 #2300) and `arg` is not already
// promoted. So bool / char / short → `int`, `char32_t` → `unsigned int`,
// `wchar_t` / `char16_t` → `int` on x86 — the first of int, unsigned
// int, long, … that holds every value, by the TARGET's widths. Other
// widenings within the integer family (int → long, char → unsigned int)
// are integral *conversions* (#333: `f(int)` vs `f(unsigned)` on a char
// argument must not tie).
bool is_integral_promotion(const Node& arg, const Node& param, const target::TargetInfo& ti) {
    const std::optional<target::IntKind> a = semantics::int_kind_of(arg);
    const std::optional<target::IntKind> p = semantics::int_kind_of(param);
    if (!a || !p || *a == *p) return false;
    return semantics::promoted_int_kind(*a, ti)
        == *p;
}

// True iff (arg → param) is a *floating promotion* under
// [conv.fpprom]: float → plain `double` (no `long`).
bool is_floating_promotion(const Node& arg, const Node& param) {
    if (arg.kind != NodeKind::BuiltinType
        || param.kind != NodeKind::BuiltinType) return false;
    if (arg.keyword_id != KeywordId::Float) return false;
    if (param.keyword_id != KeywordId::Double) return false;
    return (param.type_modifiers & kTypeModLong) == 0;
}

const Node& strip_const(const Node& t) {
    if (t.kind == NodeKind::QualifiedType
        && t.keyword_id == KeywordId::Const
        && !t.children.empty()) {
        return *t.children[0];
    }
    return t;
}

// cv-qualifier bits used by the qualification-direction checks in
// `conversion_rank`. `strip_const` deliberately answers "are these
// the same type modulo const?" symmetrically; these helpers answer
// the direction question the standard actually asks.
constexpr unsigned kCvConst    = 1u;
constexpr unsigned kCvVolatile = 2u;

// Collect the cv-qualifiers sitting directly on `t`, after peeling
// at most one leading `ReferenceType` (an argument spelled `const
// int&` qualifies its referent, not the reference).
unsigned top_cv_quals(const Node& t) {
    const Node* x = &t;
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    unsigned q = 0;
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        if (x->keyword_id == KeywordId::Const)    q |= kCvConst;
        if (x->keyword_id == KeywordId::Volatile) q |= kCvVolatile;
        x = x->children[0].get();
    }
    return q;
}

// [over.ics.rank]/3.2.6 as a sub-rank tick — the derived-to-base twin
// of the identity arms' kRankExact-vs-kRankCvAdjust split, and the ONE
// place that rule is stated for a conversion-band binding (#1052: one
// predicate, both arms). Charged when the PARAMETER's referent is
// strictly more cv-qualified than the argument's, which is exactly
// "the two bindings differ only in cv and mine is the more qualified
// one": `const B&` binding a non-const `D` is a worse sequence than
// `B&` binding it.
//
// The opposite direction is deliberately NOT a tick. Through a
// reference it is not a worse binding but an invalid one, and the
// reference branch's [dcl.init.ref]/5 guard has already returned
// kRankIncompat before this arm runs; through a BY-VALUE parameter the
// top-level cv is not part of the signature at all ([dcl.fct]/5), so a
// `const D` argument sliced into a `B` parameter must keep its plain
// kRankConversion. `volatile` rides along because `top_cv_quals`
// tracks both bits — the same datum, from the same helper, that the
// [dcl.init.ref]/5 guard and the [conv.qual] pointer guard read. One
// tick PER extra qualifier, so `const B&` (one) beats `const volatile
// B&` (two) for a plain `D` while two INCOMPARABLE signatures (`const
// B&` vs `volatile B&`, which clang calls ambiguous) still tie and
// keep the historical first-declared pick. Whether a `volatile`
// ARGUMENT reaches here carrying its qualifier at all is #1443's
// question, not this helper's: the [dcl.init.ref]/5 guard lets a
// `volatile D` lvalue bind `const B&` on base and on this patch alike
// (run/local/1442p/vol2.in), and widening that is deliberately left
// to #1443.
int cv_tick_for_referent(const Node& arg_type, const Node& param_type) {
    unsigned extra = top_cv_quals(param_type) & ~top_cv_quals(arg_type);
    int ticks = 0;
    for (; extra; extra &= extra - 1) ++ticks;
    return ticks * kSubConvMoreCvQualifiedReferent;
}

// True when `t` names a type concrete enough to reject on. Dependent
// or unresolved referents are ranked optimistically pre-substitution
// (see the `concrete_pointee` guard in the reference branch), so the
// cv-direction checks must skip them or template candidates that
// would deduce `T = const int` get thrown away.
bool is_concrete_referent(const Node& t) {
    const Node* x = &t;
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        x = x->children[0].get();
    }
    if (!x) return false;
    if (x->kind == NodeKind::BuiltinType) return true;
    // #1385 — a class-template SPECIALISATION is as concrete a referent
    // as a plain class once its arguments are, and [dcl.init.ref]/5
    // applies to it identically: `const vector<int>` must not bind
    // `vector<int>&`. Before #1385 this arm was missing, and what
    // rejected the non-const overload instead was the STRUCTURAL
    // inequality of two spellings of one type (`n::pair<int, int>` vs
    // the bare `pair<int, int>` written inside `n`) — an accident, not
    // a rule. Teaching the ranker that those two spellings ARE one
    // type (`same_canonical_type`) removed the accident and
    // `at<0>(pair&)` tied with `at<0>(const pair&)`
    // (tree_interp/explicit_template_args_callee), so the rule has to
    // be stated. An ALIAS-template id is deliberately NOT one: its
    // cv-qualification lives in the target it stands for, so
    // `top_cv_quals` reads 0 for `remove_reference_t<const int&>` and
    // the guard would reject `std::forward`'s own parameter
    // (tree_interp/alias_template_param). A still-DEPENDENT
    // specialisation keeps the historical penalty-not-reject
    // behaviour, exactly as the dependent-NameRef arm below does.
    if (x->kind == NodeKind::TemplateId && !x->children.empty()) {
        const Node* h = x->children[0].get();
        if (h && h->kind == NodeKind::QualifiedName && !h->children.empty()) {
            h = h->children.back().get();
        }
        if (!h || h->kind != NodeKind::NameRef) return false;
        if (const Declaration* hd = h->resolved_decl) {
            const Node* dn = hd->ast_node;
            if (dn && dn->kind == NodeKind::TemplateDecl) {
                dn = template_wrapped_decl(*dn);
            }
            if (dn && (dn->kind == NodeKind::UsingAliasDecl
                       || dn->kind == NodeKind::TypedefDecl)) {
                return false;
            }
        }
        return !tree_has_dependent_name_ref(*x);
    }
    // S6 review — a QUALIFIED class / enum name (`q::X`, a nested
    // `O::I`) is as concrete as the bare one. Without this arm the
    // [dcl.init.ref]/5 cv guard skipped `const q::X` against the
    // synthesized `q::X&&` and `ref_binding` answered Direct: the
    // implicit MOVE assignment ran for `a = std::move(b)` with `b` const.
    if (x->kind == NodeKind::QualifiedName && !x->children.empty()) {
        if (x->is_dependent || tree_has_dependent_name_ref(*x)) return false;
        const Declaration* d = x->resolved_decl;
        const Node* leaf = x->children.back().get();
        if (!d && leaf && leaf->kind == NodeKind::NameRef) {
            d = leaf->resolved_decl;
        }
        return d && d->kind == DeclKind::Type;
    }
    return x->kind == NodeKind::NameRef && !x->is_dependent
           && x->resolved_decl && x->resolved_decl->kind == DeclKind::Type;
}

// #1223 — does the source class `cls_scope` declare a NON-explicit
// conversion function that YIELDS `target` ([over.match.copy]/1.2,
// [over.match.conv]/1: one returning "reference to cv X" yields X)?
// Asked BY NAME, and every name is spelled by the ONE conversion-name
// speller `spell_conversion_target` (ast.cpp), the same one
// `scope_builder` files the key under. This used to be a hand-rolled
// `conversion_op_name` that answered `{}` for every target but a bare
// NameRef / BuiltinType (a TemplateId, a pointer target was never
// probed), and it found `operator W&` only because that function used
// to FILE under `operator W` — the key collision #1223 removed. Now
// that the key carries the declarator, the reference / const forms that
// yield the same `target` are probed explicitly. The `const ` prefix is
// not tried on a POINTER target: `const char*` names a different
// pointer type, not a const-qualified `char*`.
bool class_converts_to_by_name(const Scope& cls_scope, const Node& target,
                               SymbolTable& st) {
    std::string spelled;
    if (!spell_conversion_target(target, spelled)) return false;
    static const char* const kForms[][2] = {
        {"", ""}, {"", "&"}, {"", "&&"},
        {"const ", ""}, {"const ", "&"}, {"const ", "&&"},
    };
    for (const auto& form : kForms) {
        if (form[0][0] && target.kind == NodeKind::PointerType) continue;
        std::string name = "operator ";
        name += form[0];
        name += spelled;
        name += form[1];
        if (const auto* hit = cls_scope.find_direct(st.intern(name))) {
            for (const Declaration* d : *hit) {
                if (d->kind != DeclKind::Function) continue;
                if (d->is_explicit) continue;
                return true;
            }
        }
    }
    return false;
}

// Forward decl: `conversion_rank` has two trailing inputs —
// `allow_udc` suppresses further user-defined-conversion recursion
// when matching a constructor's parameter type, and `arg_cat` is the
// argument EXPRESSION's value category, which the reference arm hands
// to `refbind::ref_binding` ([dcl.init.ref]/5: `T&&` refuses a related
// lvalue, a non-const `T&` an rvalue). There is no default: every
// caller states the category it knows — `Unknown` when it ranks a
// bare TYPE (a referent, a probe's unwrapped type, a by-value
// parameter) or an expression whose category it cannot prove. A
// proven rvalue (`XValue` / `PRValue`) is what lets the predicate
// PROVE `RvalueToNonConstLref`; `Unknown` keeps every historical
// "not known to be an lvalue" answer.
int conversion_rank(const Node& arg_type, const Node& param_type,
                     SymbolTable& st, const Scope* scope,
                     const Scope* param_scope,
                     bool allow_udc,
                     refbind::Category arg_cat);

// #1818 — a BY-VALUE parameter is copy-initialised from the argument:
// the lvalue-to-rvalue conversion drops the argument's top-level cv
// ([conv.lval]/1 for a non-class type; for a class, [over.best.ics]/6:
// "any difference in top-level cv-qualification is subsumed by the
// initialization itself and does not constitute a conversion"), and the
// parameter's own top-level cv is not part of the function type
// ([dcl.fct]/5). `conversion_rank`'s symmetric cv-strip arm charged the
// pair kRankCvAdjust, so `f(X)` lost to `template<class C> f(C&)`
// (`C = const X`, Exact) for a `const X` lvalue. Called at the TOP of an
// argument's ranking only — the reference and pointer arms recurse with
// referents, where the cv difference IS the question. Only when the
// parameter is PROVABLY not a reference (`type_provably_non_reference`:
// a dependent spelling or an alias to `E&` answers false and keeps the
// historical path), and never through an array (cv on an array is the
// element's, and the decayed pointer keeps it).
static void by_value_param_views(const Node*& arg, const Node*& param) {
    if (!value_category::type_provably_non_reference(param)) return;
    auto peel_cv = [](const Node* x) {
        while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()
               && x->children[0]
               && (x->keyword_id == KeywordId::Const
                   || x->keyword_id == KeywordId::Volatile)) {
            x = x->children[0].get();
        }
        return x;
    };
    const Node* a = arg;
    if (a->kind == NodeKind::ReferenceType && !a->children.empty()
        && a->children[0]) {
        a = a->children[0].get();
    }
    const Node* a2 = peel_cv(a);
    const Node* p2 = peel_cv(param);
    if (!a2 || !p2 || a2->kind == NodeKind::ArrayType
        || p2->kind == NodeKind::ArrayType
        || a2->kind == NodeKind::FunctionType) {
        return;
    }
    arg = a2;
    param = p2;
}

// #2172 — reference compatibility ([dcl.init.ref]/4), as a TEST, not
// as a rank band. The reference arm of `conversion_rank` (and every
// consumer reading "inner <= kRankCvAdjust" as "reference-related")
// used the rank of the REFERENT conversion as the answer — but that
// rank is an implicit-conversion-sequence rank: `int*` → `volatile
// int*` / `const int*` is a qualification ADJUSTMENT, Exact Match
// ([conv.qual], [over.ics.scs]/3), and still `volatile int*&` /
// `const int*&` can NOT bind an `int*` lvalue — `int**` → `const
// int**` is not a qualification conversion, so the referent is not
// reference-compatible and the binding needs a temporary, which a
// non-const (or volatile) lvalue reference refuses ([dcl.init.ref]
// /5.4). The same for `B*&` from `D*`, `void*&` from `int*`, `long&`
// from `int`.
//
// ONE-SIDED: answers `Unknown` unless both sides are shapes it can
// read completely — a chain of pointers (cv at every level) ending in
// a fundamental type or a concrete class on BOTH sides, or two
// fundamental types. A class referent at the top (derived → base
// binding, a conversion function) and every dependent / alias-template
// spelling stay `Unknown`, so the caller keeps its historical answer.
enum class RefBinding {
    Unknown,
    Compatible,          // binds directly ([dcl.init.ref]/5.1)
    RelatedNotCompatible,// similar types, not a qualification conversion
    Unrelated,           // not similar: the binding needs a temporary
};

// Defined with the operator-candidate helpers below: the enumeration a
// TYPE node names (through cv, aliases and — when `peel_refs` —
// references), or null.
static const Declaration* enum_decl_of_type_node(const Node* probe,
                                                 bool peel_refs,
                                                 SymbolTable& st,
                                                 const Scope* scope);

RefBinding classify_reference_binding(const Node& arg_type,
                                      const Node& referent,
                                      SymbolTable& st,
                                      const Scope* scope,
                                      const Scope* param_scope) {
    auto peel_cv = [](const Node* x, unsigned& q) {
        q = 0;
        while (x && x->kind == NodeKind::QualifiedType
               && !x->children.empty()) {
            if (x->keyword_id == KeywordId::Const) q |= kCvConst;
            if (x->keyword_id == KeywordId::Volatile) q |= kCvVolatile;
            x = x->children[0].get();
        }
        return x;
    };
    const Node* x = &arg_type;
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    unsigned cv2 = 0, cv1 = 0;
    x = peel_cv(x, cv2);
    const Node* y = peel_cv(&referent, cv1);
    if (!x || !y) return RefBinding::Unknown;
    // [conv.qual]/3 over `T2*` → `T1*`: level 0 is the pointer the
    // binding adds, level 1 the referent itself. At every level j ≥ 1
    // cv1_j ⊇ cv2_j, and where they differ (j ≥ 2) every cv1_k,
    // 0 < k < j, has const.
    bool compatible = true;
    bool const_so_far = true;
    int level = 1;
    for (;;) {
        if ((cv2 & ~cv1) != 0) compatible = false;
        if (level >= 2 && cv1 != cv2 && !const_so_far) compatible = false;
        const_so_far = const_so_far && (cv1 & kCvConst) != 0;
        if (x->kind == NodeKind::PointerType && y->kind == NodeKind::PointerType
            && !x->children.empty() && !y->children.empty()
            && x->children[0] && y->children[0]) {
            x = peel_cv(x->children[0].get(), cv2);
            y = peel_cv(y->children[0].get(), cv1);
            if (!x || !y) return RefBinding::Unknown;
            ++level;
            continue;
        }
        break;
    }
    const bool x_builtin = x->kind == NodeKind::BuiltinType;
    const bool y_builtin = y->kind == NodeKind::BuiltinType;
    if (x->kind == NodeKind::PointerType || y->kind == NodeKind::PointerType) {
        // Pointer depth differs: not similar — provable only when the
        // other side is a fundamental type (an alias NameRef may name
        // a pointer), and only below the referent's own level.
        if (level >= 2 && (x_builtin || y_builtin)) {
            return RefBinding::Unrelated;
        }
        return RefBinding::Unknown;
    }
    if (level == 1) {
        // H6 — an ENUMERATION and a fundamental type are never
        // reference-related ([dcl.init.ref]/4: neither is the same as,
        // nor a base of, the other): `int&`
        // cannot bind an enumerator or an enum lvalue — only a
        // `const int&` binds the promoted temporary (/5.4). Read now
        // that an unscoped enum ranks through its promotion
        // (`conversion_rank`'s enum arm), which would otherwise make
        // the referent conversion look viable for any reference.
        const Declaration* ex =
            enum_decl_of_type_node(x, false, st, scope);
        const Declaration* ey =
            enum_decl_of_type_node(y, false, st,
                                   param_scope ? param_scope : scope);
        // (Two enumerations are not compared: a primary's EnumDecl and
        // its instance copy are two nodes for one type.)
        if ((ex && y_builtin) || (ey && x_builtin)) {
            return RefBinding::Unrelated;
        }
        // No pointer at all: only two fundamental types are read; a
        // class referent binds by derived → base / conversion function.
        if (!x_builtin || !y_builtin) return RefBinding::Unknown;
    } else if (!is_concrete_referent(*x) || !is_concrete_referent(*y)) {
        return RefBinding::Unknown;
    }
    // Identity of the two bottoms through the ranker's own identity
    // arms (alias peels included: `I*&` from `int*`).
    const int r = conversion_rank(*x, *y, st, scope, param_scope,
                                    /*allow_udc=*/false,
                                    refbind::Category::Unknown);   // types
    if (r != kRankExact) return RefBinding::Unrelated;
    return compatible ? RefBinding::Compatible
                      : RefBinding::RelatedNotCompatible;
}

const Declaration* resolve_class_decl(const Node& t,
                                       SymbolTable& st,
                                       const Scope* from);

// Resolve a `Cls<Args…>` TemplateId to the materialised instance's
// Declaration. `resolve_class_decl` can only follow NameRef /
// QualifiedName through ordinary lookup; an instance is keyed in the
// PRIMARY template's owning scope under its canonical spelling, so it
// needs this separate route. Same resolution `resolve_qname_member`
// performs for the head of a `Cls<args>::member` chain.
const Declaration* resolve_templateid_instance(const Node& tid, const target::TargetInfo& ti) {
    if (tid.kind != NodeKind::TemplateId) return nullptr;
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& tmpl_name = *tid.children[0];
    const Declaration* primary = tmpl_name.resolved_decl;
    if (!primary && tmpl_name.kind == NodeKind::QualifiedName
        && !tmpl_name.children.empty() && tmpl_name.children.back()) {
        primary = tmpl_name.children.back()->resolved_decl;
    }
    if (!primary || !primary->owning_scope) return nullptr;
    auto find_instance = [&](const std::string& key) -> const Declaration* {
        if (const auto* bucket = primary->owning_scope->find_direct(key)) {
            for (Declaration* inst : *bucket) {
                if (inst && inst->introduced_scope
                    && inst->kind == DeclKind::Type) {
                    return inst;
                }
            }
        }
        return nullptr;
    };
    std::string canonical;
    if (spell_tid_canonical(tid, canonical, ti)) {
        if (const Declaration* inst = find_instance(canonical)) return inst;
    }
    // #856 — a QUALIFIED template-id (`std::function<int(int)>`) spells
    // its namespace path into the key, but the instantiator files the
    // instance in the primary's OWN owning scope under the bare
    // canonical name (`function<int(int)>`). The scope searched above
    // already IS the qualification, so retry with the path dropped.
    // Without this every `ns::Cls<Args>` spelled with an explicit
    // namespace missed its instance here.
    //
    // Built as a synthetic BARE TemplateId and re-spelled, exactly like
    // the #535 retry in `resolve_qname_member` and the #805 one in
    // `try_member_operator` — never by hand-assembling the
    // `<` / `", "` / `>` key format, which would be a fourth copy of it
    // to drift. The synthetic leaf also carries no `resolved_decl`, so
    // `spell_tid_canonical`'s #657 owner-class prefix cannot re-qualify
    // the name we are deliberately stripping.
    if (tmpl_name.kind == NodeKind::QualifiedName
        && !tmpl_name.children.empty() && tmpl_name.children.back()) {
        Node bare;
        bare.kind = NodeKind::TemplateId;
        auto leaf = std::make_unique<Node>();
        leaf->kind = NodeKind::NameRef;
        leaf->text = tmpl_name.children.back()->text;
        bare.children.push_back(std::move(leaf));
        if (tid.children.size() >= 2 && tid.children[1]) {
            bare.children.push_back(deep_copy(*tid.children[1]));
        }
        std::string bare_canon;
        if (spell_tid_canonical(bare, bare_canon, ti)) {
            return find_instance(bare_canon);
        }
    }
    return nullptr;
}

// The reference / constness shape of a probe argument or parameter
// type *as written* — exactly what `unwrap_type_for_probe` erases.
// Both spellings of const are folded (`const T&` parses as
// ReferenceType(QualifiedType) west and QualifiedType(ReferenceType)
// east).
struct ProbeRefShape {
    bool is_ref = false;
    bool is_rvalue_ref = false;
    bool is_const = false;
};

ProbeRefShape probe_ref_shape(const Node& t) {
    ProbeRefShape s;
    const Node* cur = &t;
    while (cur) {
        if (cur->kind == NodeKind::ReferenceType) {
            s.is_ref = true;
            // Rvalue-ref shape encodes punct_id == LogicalAnd (`&&`).
            if (cur->punct_id == PunctuatorId::LogicalAnd) {
                s.is_rvalue_ref = true;
            }
        } else if (cur->kind == NodeKind::QualifiedType) {
            if (cur->keyword_id == KeywordId::Const) s.is_const = true;
        } else {
            break;
        }
        cur = cur->children.empty() ? nullptr : cur->children[0].get();
    }
    return s;
}

// How well an argument of shape `a` binds to a parameter spelled `p`,
// both naming the SAME class. Lower is better; -1 = cannot bind. This
// is the copy-vs-move tiebreak — the only distinction that matters for
// `is_copy_constructible` (`T, const T&`) vs `is_move_constructible`
// (`T, T&&`) once the class is fixed, and the one conversion_rank
// cannot make on unwrapped types.
int probe_bind_score(const ProbeRefShape& p, const ProbeRefShape& a) {
    const bool arg_is_lvalue = a.is_ref && !a.is_rvalue_ref;
    if (p.is_ref && p.is_rvalue_ref) {
        // `T&&` takes rvalues, and not a const one unless it says so.
        if (arg_is_lvalue) return -1;
        if (a.is_const && !p.is_const) return -1;
        return 0;
    }
    if (p.is_ref) {
        // `const T&` binds anything, but always loses to an exact
        // `T&&` / `T&` match; plain `T&` needs a modifiable lvalue.
        if (p.is_const) return 1;
        if (!arg_is_lvalue || a.is_const) return -1;
        return 0;
    }
    // By-value parameter — one copy away from any argument.
    return 1;
}

// Path (b) of `user_defined_conversion`, over an already-resolved
// target class: a non-explicit constructor of `target_cls` callable
// with ONE argument of type `arg_type` ([over.match.copy]/1.1). Shared
// with `user_conversion_exists` (#1939) so the converting-ctor rule has
// one statement.
//   * `source == nullptr` — the overload-ranking reader: "is ANY
//     non-explicit constructor viable" (a deleted one included — the
//     ranking asks only whether a user conversion sequence exists).
//   * `source != nullptr` — the `is_convertible` reader
//     ([meta.rel]/5, [over.match.copy]/1.1): `arg_type` is the
//     cv/ref-STRIPPED source type and `*source` the value category
//     (`is_ref` = lvalue) and constness of the source EXPRESSION. A
//     reference parameter binds that expression directly when its
//     referent is reference-related to the source ([dcl.init.ref]/5 —
//     `probe_bind_score`: an lvalue never binds `T&&`, a const source
//     never binds `T&`), else it binds a temporary, which a non-const
//     lvalue reference refuses. Deleted constructors TAKE PART in the
//     choice ([dcl.fct.def.delete]/2): true only when one usable
//     candidate is strictly better than every other candidate, deleted
//     or not (a tie is ambiguous — ill-formed — or not provable).
std::vector<const Declaration*> class_constructor_candidates(const Declaration& cls);

bool converting_ctor_accepts(const Declaration& target_cls_ref,
                             const Node& arg_type,
                             SymbolTable& st,
                             const Scope* scope,
                             const ProbeRefShape* source,
                             bool ranking = false,
                             const Declaration** selected = nullptr) {
    if (selected) *selected = nullptr;
    const Declaration* winner = nullptr;
    const Declaration* target_cls = &target_cls_ref;
    int best_usable = kRankIncompat, n_best_usable = 0;
    int best_deleted = kRankIncompat;
    const Declaration* src_cls =
        source ? resolve_class_decl(arg_type, st, scope) : nullptr;
    const bool src_is_class = src_cls && src_cls->kind == DeclKind::Type
        && src_cls->ast_node
        && src_cls->ast_node->kind == NodeKind::ClassDecl;
    {
        for (const Declaration* d : class_constructor_candidates(*target_cls)) {
            if (d->is_explicit && !d->is_template) continue;
            if (!d->ast_node) continue;
            const Node& cd = *d->ast_node;
            if (cd.kind != NodeKind::CtorDecl
                && cd.kind != NodeKind::CtorDef) continue;
            // Children layout: (NameRef, ParamList, [MemInitList?, Block?]).
            if (cd.children.size() < 2) continue;
            const Node& pl = *cd.children[1];
            if (pl.kind != NodeKind::ParamList) continue;

            // Collect ParamDecls and validate "single-effective-
            // arg" requirement: the first ParamDecl is what
            // arg binds to; any later ParamDecls must carry
            // default arguments.
            std::vector<const Node*> params;
            for (const auto& c : pl.children) {
                if (c->kind == NodeKind::ParamDecl) {
                    params.push_back(c.get());
                }
            }
            if (params.empty()) continue;
            if (!callable_with_one_arg(*d)) continue;

            // Compare arg_type against the first ctor param's
            // type. Allow standard conversions (numeric promote,
            // etc.) but NOT further user-defined conversions
            // — recursion is suppressed via `allow_udc=false`.
            const Node& first = *params[0];
            if (first.children.empty()) continue;
            NodePtr substituted_param;
            const Node* param = first.children[0].get();
            if (d->is_template && d->template_decl_node) {
                // Deduction observes the same cv/category as the eventual
                // constructor call. The cast is an unevaluated typed probe.
                Node arguments;
                arguments.kind = NodeKind::ArgList;
                auto expr = std::make_unique<Node>();
                expr->kind = NodeKind::CastExpr;
                NodePtr type = deep_copy(arg_type);
                if (source && source->is_const) {
                    auto cv = std::make_unique<Node>();
                    cv->kind = NodeKind::QualifiedType;
                    cv->keyword_id = KeywordId::Const;
                    cv->children.push_back(std::move(type));
                    type = std::move(cv);
                }
                auto ref = std::make_unique<Node>();
                ref->kind = NodeKind::ReferenceType;
                ref->punct_id = source && source->is_ref && !source->is_rvalue_ref
                    ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
                ref->children.push_back(std::move(type));
                expr->children.push_back(std::move(ref));
                auto zero = std::make_unique<Node>();
                zero->kind = NodeKind::IntegerLit;
                expr->children.push_back(std::move(zero));
                arguments.children.push_back(std::move(expr));
                SubstitutionMap mapping;
                SubstitutionPackMap packs;
                std::vector<NodePtr> storage;
                if (!deduce_template_args(*d->template_decl_node, arguments,
                        st, scope, mapping, packs, storage, true)) continue;
                if (template_specialization_is_explicit(*d->template_decl_node,
                        d->is_explicit, mapping, packs, st.target_info())) continue;
                if (used_template_default_prunes(*d->template_decl_node, mapping,
                        packs, st, scope)
                    || function_template_signature_prunes(*d->template_decl_node,
                        mapping, packs, st, scope)) continue;
                if (d->constraint_expr
                    && !evaluate_constraint(*d->constraint_expr, mapping, packs,
                                            st, scope).satisfied) continue;
                // Expand the whole parameter-type list using the shared
                // pack substituter. The supplied argument may bind the
                // first pack element or a fixed parameter after an empty
                // pack; substituting a bare pack name cannot tell which.
                Node types;
                types.kind = NodeKind::ArgList;
                for (const Node* pd : params) {
                    if (pd->children.empty() || !pd->children[0]) continue;
                    NodePtr type = deep_copy(*pd->children[0]);
                    if (pd->is_pack) {
                        auto expansion = std::make_unique<Node>();
                        expansion->kind = NodeKind::PackExpansion;
                        expansion->children.push_back(std::move(type));
                        type = std::move(expansion);
                    }
                    types.children.push_back(std::move(type));
                }
                auto sub = substitute(types, mapping, packs, st.target_info());
                if (!sub.ok || !sub.tree || sub.tree->children.empty()) continue;
                substituted_param = std::move(sub.tree->children[0]);
                if (!substituted_param) continue;
                param = substituted_param.get();
            }
            const Node& ctor_param_type = *param;
            // The ctor's param-type is spelled in the class's
            // enclosing scope; same scope as the class decl
            // itself lives in.
            const Scope* ctor_param_scope = d->owning_scope;
            // The source EXPRESSION's category, when there is one: the
            // `is_convertible` reader's `declval<From>()` is an lvalue
            // for `From = T&` and an xvalue otherwise — the reading
            // `probe_bind_score` below already applies (a non-lvalue
            // source binds `T&&`). The ranking reader (`source ==
            // nullptr`) asks only "is ANY constructor viable" and has no
            // expression: Unknown.
            const refbind::Category src_cat = !source
                ? refbind::Category::Unknown
                : (source->is_ref && !source->is_rvalue_ref
                       ? refbind::Category::LValue
                       : refbind::Category::XValue);
            int inner = conversion_rank(arg_type, ctor_param_type,
                                          st, scope,
                                          ctor_param_scope,
                                          /*allow_udc=*/false, src_cat);
            if (inner == kRankIncompat) continue;
            if (!source) return true;
            // The binding of the source EXPRESSION to the parameter.
            const ProbeRefShape ps = probe_ref_shape(ctor_param_type);
            int bind = 0;
            if (ps.is_ref) {
                // Reference-related ([dcl.init.ref]/4): the same type up
                // to cv (a rank no worse than a cv adjustment), or a
                // class source reaching the referent by derived → base
                // (no other STANDARD conversion leaves a class).
                // #2172 — asked of the one test, not of the rank band
                // (a qualification adjustment ranks Exact and still
                // does not make `const int*` reference-compatible with
                // `int*`); `Unknown` keeps the band reading.
                const Node& referent =
                    ctor_param_type.kind == NodeKind::ReferenceType
                        && !ctor_param_type.children.empty()
                        && ctor_param_type.children[0]
                    ? *ctor_param_type.children[0] : ctor_param_type;
                const RefBinding rb = classify_reference_binding(
                    arg_type, referent, st, scope, ctor_param_scope);
                const bool related = rb == RefBinding::Compatible
                    || (rb == RefBinding::Unknown
                        && (inner <= kRankCvAdjust || src_is_class));
                if (related) {
                    bind = probe_bind_score(ps, *source);
                } else {
                    // A temporary of the referent type: an rvalue.
                    bind = (ps.is_rvalue_ref || ps.is_const) ? 1 : -1;
                }
                if (bind < 0) continue;
            }
            // [over.ics.rank]/4: two standard conversions of one RANK
            // are indistinguishable (`int` -> `long` vs `int` ->
            // `double`) -- `conversion_rank`'s finer sub-bands are not
            // the standard's, so only the rank band counts here; the
            // reference-binding tiebreak ([over.ics.rank]/3.2.3) is
            // the bind score.
            if (ranking) return true;
            const int score = (inner / 10) * 4 + bind;
            if (d->is_deleted) {
                if (best_deleted == kRankIncompat || score < best_deleted) {
                    best_deleted = score;
                }
            } else if (best_usable == kRankIncompat || score < best_usable) {
                best_usable = score;
                n_best_usable = 1;
                winner = d;
            } else if (score == best_usable) {
                ++n_best_usable;
            }
        }
    }
    if (!source) return false;
    const bool usable = best_usable != kRankIncompat && n_best_usable == 1
        && (best_deleted == kRankIncompat || best_usable < best_deleted);
    // Constructor access belongs to the primary too; callers which compare
    // specializations must also retain their deduced arguments.
    if (usable && selected && winner) *selected = winner;
    return usable;
}

// Check user-defined conversion paths between `arg_type` and
// `param_type`:
//   (a) `arg_type` is a class with `operator <param_type>()` —
//       conversion via the source's conversion operator.
//   (b) `param_type` is a class with a non-explicit constructor
//       accepting `arg_type` (possibly via a standard conversion).
//       Single-non-default-arg constructors only; multi-arg ctors
//       qualify when all-but-the-first param has a default.
//
// Both paths skip `is_explicit` declarations — those are reserved
// for explicit-cast contexts. Returns `kRankUserConversion` on
// match, `kRankIncompat` otherwise.
const Node* alias_target_type(const Node& n, SymbolTable& st,
                              const Scope* scope);

int user_defined_conversion(const Node& arg_type,
                             const Node& param_type,
                             SymbolTable& st,
                             const Scope* scope) {
    if (!scope) return kRankIncompat;

    // Path (a): source-side `operator <param_type>()`.
    if (arg_type.kind == NodeKind::NameRef) {
        LookupRequest req;
        req.path = {arg_type.text};
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.found_any() && !res.is_ambiguous
            && res.candidates.size() == 1) {
            const Declaration* cls = res.candidates.front();
            if (cls->kind == DeclKind::Type && cls->introduced_scope) {
                if (class_converts_to_by_name(*cls->introduced_scope,
                                              strip_const(param_type), st)) {
                    return kRankUserConversion;
                }
            }
        }
    } else {
        // w85 — the same question for a class-template INSTANCE source
        // (`std::string` = `basic_string<char, …>` → `basic_string_view
        // <char, …>` through `operator basic_string_view()`), resolved
        // the way path (b) resolves an instance TARGET, after peeling
        // the source's alias spelling (`std::string`, `string`) — the
        // arm above looks a NameRef up and needs a class, not an alias.
        // Before, such a source never reached its conversion functions,
        // and `sv != str` ([string.view.comparison]'s
        // `type_identity_t<basic_string_view>` operand) was viable only
        // because a materialised `basic_string_view(R&&)`
        // specialisation had lost its `explicit` (instantiate.cpp, w85).
        const Node* src = &strip_const(arg_type);
        for (int hop = 0; hop < 8 && src->kind != NodeKind::TemplateId;
             ++hop) {
            if (src->kind != NodeKind::NameRef
                && src->kind != NodeKind::QualifiedName) {
                break;
            }
            const Node* next = alias_target_type(*src, st, scope);
            if (!next || next == src) break;
            src = &strip_const(*next);
        }
        const Declaration* cls = src->kind == NodeKind::TemplateId
            ? resolve_templateid_instance(*src, st.target_info())
            : nullptr;
        if (cls && cls->kind == DeclKind::Type && cls->introduced_scope
            && class_converts_to_by_name(*cls->introduced_scope,
                                         strip_const(param_type), st)) {
            return kRankUserConversion;
        }
    }

    // Path (b): target-side constructor accepting `arg_type`.
    //
    // A `Cls<Args…>` TemplateId param type takes the instance route:
    // `rank_template_candidate` hands us the SUBSTITUTED param
    // pattern, which for a class-template-typed parameter is still a
    // TemplateId (`__deque_const_iterator<int, allocator<int>>`).
    // Only concrete candidates reach here with the name already
    // reduced to a NameRef, which is why the converting-ctor step
    // used to work for a plain function and silently not for a
    // function template — the function-template half of #516.
    const Node& target_node = strip_const(param_type);
    if (target_node.kind == NodeKind::NameRef
        || target_node.kind == NodeKind::QualifiedName
        || target_node.kind == NodeKind::TemplateId) {
        const Declaration* target_cls =
            target_node.kind == NodeKind::TemplateId
                ? resolve_templateid_instance(target_node, st.target_info())
                : resolve_class_decl(target_node, st, scope);
        if (target_cls && target_cls->introduced_scope
            && target_cls->kind == DeclKind::Type
            && converting_ctor_accepts(*target_cls, arg_type,
                                       st, scope,
                                       /*source=*/nullptr)) {
            return kRankUserConversion;
        }
    }

    return kRankIncompat;
}

// Resolve a class-type-shape node (NameRef / QualifiedName) to its
// underlying Type Declaration. Used to recognise that `Foo` and
// `ns::Foo` denote the same type when spelled from different scopes
// — crucial for ADL where the function's param-type is spelled in
// the function's namespace and the caller's arg-type is spelled
// from the call site's scope.
//
// #2128 — a node the resolver already PINNED to a plain class names
// that class, whatever scope the caller looks from. The name lookup
// below re-resolves the TEXT from `from`, which is right for an
// unpinned spelling and wrong for a substituted one: a template
// argument written as the bare `ValueListBox` inside `namespace ir`
// (`using ValuePayload = std::variant<…, ValueListBox, …>`) reaches
// `__fun2<A, B>`'s instance body as the parameter type of `F(A)` —
// still the bare NameRef, pinned to `ir::ValueListBox` — and looking
// `ValueListBox` up from `std::__variant_detail` finds nothing, so the
// converting constructor was never seen and FUN(ValueListBox) was not
// viable: the `__rank2` instance's answer depended on which request
// spelled its argument first (milestone 2's `v.payload = fields;`
// selected no alternative and threw). `probe_resolve_class_decl`
// already reads the pin first for exactly this reason; this is the
// same rule for the ranker's reader. Deliberately narrow: a NON-
// template class only (a template PRIMARY pin is what an injected-
// class-name in an instance body carries, and the lookup's answer
// there is kept), never an alias (its target is the caller's peel).
const Declaration* resolve_class_decl(const Node& t,
                                       SymbolTable& st,
                                       const Scope* from) {
    {
        const Declaration* pin = nullptr;
        if (t.kind == NodeKind::NameRef) {
            pin = t.resolved_decl;
        } else if (t.kind == NodeKind::QualifiedName) {
            if (!t.children.empty() && t.children.back()) {
                pin = t.children.back()->resolved_decl;
            }
            if (!pin) pin = t.resolved_decl;
        }
        if (pin && pin->kind == DeclKind::Type && !pin->template_decl_node
            && pin->introduced_scope) {
            return pin;
        }
    }
    if (!from) return nullptr;
    std::vector<std::string_view> path;
    if (t.kind == NodeKind::NameRef) {
        path = {t.text};
    } else if (t.kind == NodeKind::QualifiedName) {
        path.reserve(t.children.size());
        for (const auto& c : t.children) {
            if (c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(from);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias) {
            return d;
        }
    }
    return nullptr;
}

// Resolve a NameRef / QualifiedName that names a `using` / `typedef`
// alias to its target type-expression. Returns nullptr if `n` doesn't
// name an alias (or names a primary class / namespace / variable /
// not-a-type). Used at the top of `conversion_rank` so an arg /
// param spelled through a class-scope alias (`size_type` →
// `unsigned long`) gets compared against the canonical underlying
// type — without this, `f(allocator_traits<…>::size_type n)` called
// with a literal `int` arg ranks as incompat because conversion_rank
// stops at "BuiltinType vs. NameRef".
// Resolve a `Cls<args>::member` shape (or `ns::Cls::member`) by
// spelling the head canonically, looking up the materialised
// instance under its namespace, and then looking up `member` in
// the instance's class scope. Returns the member Declaration when
// the chain resolves to a using-alias / typedef.
const Declaration* resolve_qname_member(const Node& qname,
                                          SymbolTable& st,
                                          const Scope* scope) {
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    const Node& leaf = *qname.children.back();
    if (leaf.kind != NodeKind::NameRef) return nullptr;
    // Walk the head (everything except the leaf). The head's
    // last child may be a TemplateId — we resolve to its
    // materialised instance via canonical spelling.
    const Node& head_last = *qname.children[qname.children.size() - 2];
    const Declaration* head_decl = nullptr;
    if (head_last.kind == NodeKind::TemplateId
        && !head_last.children.empty()
        && head_last.children[0]) {
        // Look up the canonical instance name in the head-template's
        // owning namespace.
        const Node& tmpl_name = *head_last.children[0];
        const Declaration* primary = tmpl_name.resolved_decl;
        if (!primary && tmpl_name.kind == NodeKind::QualifiedName
            && !tmpl_name.children.empty()
            && tmpl_name.children.back()) {
            primary = tmpl_name.children.back()->resolved_decl;
        }
        if (!primary || !primary->owning_scope) return nullptr;
        auto take_instance = [&](const std::string& key) {
            if (head_decl || key.empty()) return;
            const auto* bucket = primary->owning_scope->find_direct(key);
            if (!bucket) return;
            for (Declaration* inst : *bucket) {
                if (inst && inst->introduced_scope) {
                    head_decl = inst;
                    break;
                }
            }
        };
        std::string canonical;
        if (!spell_tid_canonical(head_last, canonical, st.target_info())) return nullptr;
        take_instance(canonical);
        // The instantiator keys an instance in its primary's own
        // scope under the template's BARE name (`C<int>`), so a head
        // WRITTEN with its namespace (`ns::C<int>::const_iterator`,
        // the shape a named `std::forward_list<int>::const_iterator`
        // variable's inferred type has) spells a key that is never in
        // that bucket and the nested type stays unresolved — a member
        // template taking `const_iterator` then ranks the argument
        // incompatible and drops out of the candidate set entirely.
        // Retry de-qualified; same fallback `resolve_member_call`
        // applies to a qualified receiver type (CB-106). #535.
        if (!head_decl && tmpl_name.kind == NodeKind::QualifiedName
            && !tmpl_name.children.empty()
            && tmpl_name.children.back()) {
            Node bare;
            bare.kind = NodeKind::TemplateId;
            auto leaf_ptr = std::make_unique<Node>();
            leaf_ptr->kind = NodeKind::NameRef;
            leaf_ptr->text = tmpl_name.children.back()->text;
            bare.children.push_back(std::move(leaf_ptr));
            if (head_last.children.size() >= 2 && head_last.children[1]) {
                bare.children.push_back(deep_copy(*head_last.children[1]));
            }
            std::string bare_canon;
            if (spell_tid_canonical(bare, bare_canon, st.target_info())) {
                take_instance(bare_canon);
            }
        }
        // #1476 — the CB-135 receiver-key retry, missing at this one
        // ladder. The instantiator files an instance under its
        // DEFAULT-FILLED key (`build_mapping` completes the trailing
        // args before registration), so a head written without them —
        // `iterator_traits<Iter>::reference` in `reverse_iterator`'s
        // body, substituted to `iterator_traits<unsigned long*>` while
        // the instance is `iterator_traits<unsigned long*, void>` —
        // spells a key no bucket holds. The member alias then never
        // peels, `*it` stays typed `iterator_traits<…>::reference`,
        // every overload set taking it ranks the argument
        // incompatible, and `auto& bg = *ns[*it];` lowered half-typed.
        // `resolve_class_decl_for_type` (deduce.cpp) and the CB-135
        // outer-class walk already retry with the defaults completed;
        // `scope_walk_fill()` keys the head bare, which is exactly how
        // `take_instance`'s bucket is filed (the #535 case included).
        if (!head_decl) {
            std::string filled;
            if (spell_tid_canonical_fill_defaults(head_last, filled, st.target_info())
                && filled != canonical) {
                take_instance(filled);
            }
        }
    } else if (head_last.kind == NodeKind::NameRef) {
        head_decl = head_last.resolved_decl;
        if (!head_decl) {
            LookupRequest req;
            req.path = {head_last.text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st, req);
            if (res.found_any() && !res.is_ambiguous
                && !res.candidates.empty()) {
                head_decl = res.candidates.front();
            }
        }
    }
    if (!head_decl || !head_decl->introduced_scope) return nullptr;
    // Walk down through TemplateParams to the class body.
    const Scope* member_scope = head_decl->introduced_scope;
    if (member_scope->kind == ScopeKind::TemplateParams) {
        for (Scope* c : member_scope->children) {
            if (c && c->kind == ScopeKind::Class) {
                member_scope = c;
                break;
            }
        }
    }
    const auto* bucket = member_scope->find_direct(leaf.text);
    if (!bucket || bucket->empty()) return nullptr;
    for (Declaration* d : *bucket) {
        if (d && d->ast_node
            && (d->kind == DeclKind::Type
                 || d->kind == DeclKind::TypeAlias)) {
            return d;
        }
    }
    return nullptr;
}

// The target's `std::size_t` as a `BuiltinType` node, so the peel chain
// can terminate at `decltype(sizeof(...))` (the canonical `std::size_t`
// typedef): the `size_type` kind (T2, #2300 — `unsigned long` on LP64,
// `unsigned int` on ILP32), spelled by the ONE `int_kind_type_node`. The
// node depends on the KIND only, so one static node per kind serves every
// target; the static lifetime is fine for ranking purposes —
// `conversion_rank` only inspects the kind / keyword payload.
const Node* size_t_builtin_node(const target::TargetInfo& ti) {
    static NodePtr nodes[target::kIntKindCount];
    const target::IntKind k = ti.size_type;
    NodePtr& slot = nodes[target::TargetInfo::index(k)];
    if (!slot) {
        Node loc;
        slot = semantics::int_kind_type_node(k, loc);
    }
    return slot.get();
}

// Synthesise the `BuiltinType(Nullptr)` sentinel `infer_type` gives a
// `nullptr` argument (deduce.cpp's NullPtrLit case), so the peel chain
// can terminate at `decltype(nullptr)` — the canonical
// `std::nullptr_t` alias ([lex.nullptr]). Same static-lifetime
// rationale as `size_t_builtin_node`.
const Node* nullptr_t_builtin_node() {
    static Node node = []() {
        Node n;
        n.kind = NodeKind::BuiltinType;
        n.keyword_id = KeywordId::Nullptr;
        return n;
    }();
    return &node;
}

const Node* alias_target_type(const Node& n,
                                SymbolTable& st,
                                const Scope* scope) {
    // `decltype(sizeof(…))` terminates at `size_t` (= `unsigned
    // long`). Recognise this shape so the alias-chain peel can
    // unwrap typedef `size_t = decltype(sizeof(0))` down to the
    // underlying integer type — without it the peel ends at the
    // unspecifiable `DecltypeExpr` and `conversion_rank` can't
    // compare an `int` arg against a `size_t` param.
    if (n.kind == NodeKind::DecltypeExpr
        && !n.children.empty()
        && n.children[0]
        && n.children[0]->kind == NodeKind::SizeofExpr) {
        return size_t_builtin_node(st.target_info());
    }
    // #1303 — the same terminator for `using nullptr_t =
    // decltype(nullptr)` (std/cstddef:17, and every hand-rolled
    // twin). Without it the peel ends at the unspecifiable
    // `DecltypeExpr` and a `nullptr` argument — which `infer_type`
    // types as the `BuiltinType(Nullptr)` sentinel — ranks
    // kRankIncompat against a `nullptr_t` PARAMETER, so
    // `operator==(const unique_ptr<T,D>&, nullptr_t)` (std/memory:686)
    // was never a viable candidate: `p == nullptr` silently degraded
    // to a built-in compare over the contextually-converted class.
    if (n.kind == NodeKind::DecltypeExpr
        && !n.children.empty()
        && n.children[0]
        && n.children[0]->kind == NodeKind::NullPtrLit) {
        return nullptr_t_builtin_node();
    }
    // QualifiedName(..., NameRef member) — resolve the chain
    // through canonical-name lookup to land on the underlying
    // type-alias declaration.
    if (n.kind == NodeKind::QualifiedName) {
        if (const Declaration* d = resolve_qname_member(n, st, scope)) {
            if (d->ast_node) {
                const Node& ad = *d->ast_node;
                if (ad.kind == NodeKind::UsingAliasDecl
                    && ad.children.size() >= 2) {
                    return ad.children[1].get();
                }
                if (ad.kind == NodeKind::TypedefDecl
                    && ad.children.size() >= 2) {
                    return ad.children[0].get();
                }
            }
        }
    }
    if (n.kind != NodeKind::NameRef
        && n.kind != NodeKind::QualifiedName) return nullptr;
    // For an unqualified name, prefer the direct-bucket lookup in
    // the immediate `scope` over both `resolved_decl` and the
    // multi-scope `resolve_class_decl` walk. `resolved_decl` is
    // pinned at template-DEFINITION time and points at the primary
    // template's alias (whose target still mentions dependent
    // template params); the immediate class scope of the INSTANCE
    // has a freshly-built alias decl whose target was substituted
    // through the mapping. The instance's substituted form is what
    // `conversion_rank` needs to compare against the concrete
    // argument type.
    const Declaration* d = nullptr;
    if (n.kind == NodeKind::NameRef && scope) {
        const auto* bucket = scope->find_direct(n.text);
        if (bucket) {
            for (Declaration* dd : *bucket) {
                if (!dd || !dd->ast_node) continue;
                if (dd->kind != DeclKind::Type
                    && dd->kind != DeclKind::TypeAlias) continue;
                const NodeKind ak = dd->ast_node->kind;
                if (ak == NodeKind::UsingAliasDecl
                    || ak == NodeKind::TypedefDecl) {
                    d = dd;
                    break;
                }
            }
        }
    }
    if (!d) {
        if (n.resolved_decl
            && (n.resolved_decl->kind == DeclKind::Type
                 || n.resolved_decl->kind == DeclKind::TypeAlias)
            && n.resolved_decl->ast_node) {
            d = n.resolved_decl;
        } else if (n.kind == NodeKind::QualifiedName
                   && !n.children.empty()
                   && n.children.back()
                   && n.children.back()->resolved_decl
                   && (n.children.back()->resolved_decl->kind == DeclKind::Type
                        || n.children.back()->resolved_decl->kind
                                == DeclKind::TypeAlias)
                   && n.children.back()->resolved_decl->ast_node) {
            d = n.children.back()->resolved_decl;
        } else {
            d = resolve_class_decl(n, st, scope);
        }
    }
    if (!d || !d->ast_node) return nullptr;
    if (d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias) {
        return nullptr;
    }
    const Node& ad = *d->ast_node;
    if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
        return ad.children[1].get();
    }
    if (ad.kind == NodeKind::TypedefDecl && ad.children.size() >= 2) {
        return ad.children[0].get();
    }
    return nullptr;
}

// Structural reduction of known `<type_traits>` alias templates.
// `remove_reference_t<U>` is purely a structural op per [meta.trans.ref]
// — strips one ReferenceType layer from U. When the picker compares
// `remove_reference_t<vec<int>&>&&` (return type of `std::move(src)`)
// against `vec&&` / `const vec&`, leaving the alias unresolved forces
// the alias-peel fallback to kRankConversion=30 for every candidate
// — copy and move tie and the picker bails as ambiguous. Reducing
// structurally here yields `vec<int>` directly so the rank ladder
// produces the standard `T&& > const T&` ordering on an rvalue arg.
// Mirrors what real implementations get for free because their
// `<type_traits>` aliases are intrinsic. CB-41.
const Node* reduce_structural_alias(const Node& t) {
    if (t.kind != NodeKind::TemplateId) return nullptr;
    if (t.children.size() != 2) return nullptr;
    const Node& head = *t.children[0];
    std::string_view name;
    if (head.kind == NodeKind::NameRef) {
        name = head.text;
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()
               && head.children.back()->kind == NodeKind::NameRef) {
        name = head.children.back()->text;
    } else {
        return nullptr;
    }
    const Node& args = *t.children[1];
    if (args.kind != NodeKind::TemplateArgList) return nullptr;
    if (args.children.empty() || !args.children[0]) return nullptr;
    const Node& u = *args.children[0];
    if (name == "remove_reference_t" || name == "remove_reference") {
        if (u.kind == NodeKind::ReferenceType && !u.children.empty()) {
            return u.children[0].get();
        }
        return &u;
    }
    if (name == "remove_const_t" || name == "remove_cv_t"
        || name == "remove_volatile_t") {
        if (u.kind == NodeKind::QualifiedType && !u.children.empty()) {
            return u.children[0].get();
        }
        return &u;
    }
    return nullptr;
}

// #658 — the same TYPE DECLARATION spelled two ways: a namespace-
// qualified receiver type (`ns::TI`, a QualifiedName — what
// infer_type hands back from the VarDecl's type slot) vs the bare
// in-scope spelling (`TI`, a NameRef — how the member operator's
// param is written inside the class). Structural `types_equal` can
// never see that identity; the resolver's pins can. Only plain Type
// pins participate — aliases keep going through the existing peel
// machinery, which understands alias→target identity.
const Declaration* pinned_type_decl(const Node& n) {
    const Declaration* d = nullptr;
    if (n.kind == NodeKind::NameRef) {
        d = n.resolved_decl;
    } else if (n.kind == NodeKind::QualifiedName) {
        d = n.resolved_decl;
        if (!d && !n.children.empty() && n.children.back()) {
            d = n.children.back()->resolved_decl;
        }
    }
    if (!d || d->kind != DeclKind::Type) return nullptr;
    return d;
}
bool same_pinned_type(const Node& a, const Node& b) {
    const Declaration* da = pinned_type_decl(a);
    if (!da) return false;
    const Declaration* db = pinned_type_decl(b);
    if (!db) return false;
    if (da == db) return true;
    return da->ast_node && da->ast_node == db->ast_node;
}


// #1454 — `types_equal` (deduce.cpp) is a STRUCTURAL comparison: it
// reads `kind` / `text` / `punct_id` and NEVER the pin, so two classes
// that share a LEAF name in two different namespaces — `a_logic::Match`
// and `b_logic::Match`, both written bare inside their own namespace —
// compare EQUAL. `conversion_rank`'s identity shortcut then handed a
// parameter naming one of them kRankExact against an argument of the
// other, and an already-materialised `commit<a_logic::Match>` (a
// CONCRETE candidate, so it outranks the template it came from) swallowed
// every later `commit(b_logic::Match&)` call: the second instance was
// never requested and the wrong body ran (silently, when the two layouts
// happen to agree — cpplet's own ten `*_logic::Match` structs).
//
// The fix is the rule `provably_different_canonical_type` (#1394)
// already states for NAMED types: two types the registry-key contract
// spells DIFFERENTLY are two types. It is not asked on every identity
// hit, though — the two nodes are structurally identical by
// construction here, so the only thing that can separate them is a
// PIN, and `pins_disagree` is the cheap question that says whether it
// is worth spelling at all.
bool provably_different_canonical_type(const Node& a, const Node& b, const target::TargetInfo& ti);

bool pins_disagree(const Node& a, const Node& b) {
    if (a.resolved_decl != b.resolved_decl) {
        // Two Declarations for the same entity (a forward declaration
        // and its definition) share an `ast_node` only sometimes; the
        // speller is the authority, so merely ASK when the pins differ.
        return true;
    }
    const std::size_t n = std::min(a.children.size(), b.children.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (!a.children[i] || !b.children[i]) continue;
        if (pins_disagree(*a.children[i], *b.children[i])) return true;
    }
    return false;
}

// "These two nodes are structurally equal — is that equality real?"
// Answers false only when the canonical speller PROVES two types;
// anything it cannot establish keeps the historical acceptance.
bool structural_equality_is_type_identity(const Node& a, const Node& b, const target::TargetInfo& ti) {
    if (!pins_disagree(a, b)) return true;
    // The caller has already established that the two nodes are
    // structurally IDENTICAL, so `provably_different_canonical_type`'s
    // named-type-shape gate is not what is needed here (the pair
    // arrives wrapped — `b_logic::Match&` against `a_logic::Match&` —
    // and that gate refuses a `ReferenceType` outright). The contract
    // is the same one, asked of the WHOLE node: the registry key is
    // the speller whose job is "two equivalent spellings produce
    // identical output", so two spellings it produces that DIFFER are
    // two types. Every refusal keeps the historical acceptance —
    // a node the speller declines (an unstamped ReferenceType, #1227)
    // and its two escape hatches included.
    std::string sa;
    if (!canonical::spell(a, sa, ti) || sa.empty()) return true;
    std::string sb;
    if (!canonical::spell(b, sb, ti) || sb.empty()) return true;
    auto unspellable = [](const std::string& s) {
        return s.find("<expr>") != std::string::npos
               || s.find(canonical::kAliasDepthExceeded) != std::string::npos;
    };
    if (unspellable(sa) || unspellable(sb)) return true;
    return sa == sb;
}

// Function pointer conversions compare type identity, not ParamDecl
// syntax (names and top-level cv are absent from a function type).
// The shared speller performs [dcl.fct]/5 adjustment; noexcept is ranked
// separately by the two conversion callers below.
bool same_function_signature(const Node& a, const Node& b,
                             const target::TargetInfo& ti) {
    std::string sa, sb;
    if (canonical::spell(a, canonical::registry_key(ti), sa, canonical::Pos::Arg)
        && canonical::spell(b, canonical::registry_key(ti), sb, canonical::Pos::Arg)
        && sa.find("<expr>") == std::string::npos
        && sb.find("<expr>") == std::string::npos
        && sa.find(canonical::kAliasDepthExceeded) == std::string::npos
        && sb.find(canonical::kAliasDepthExceeded) == std::string::npos) {
        if (a.is_noexcept && sa.size() >= 9) sa.resize(sa.size() - 9);
        if (b.is_noexcept && sb.size() >= 9) sb.resize(sb.size() - 9);
        return sa == sb;
    }
    return a.children.size() >= 2 && b.children.size() >= 2
        && types_equal(*a.children[0], *b.children[0])
        && types_equal(*a.children[1], *b.children[1]);
}

// #1394's resolver, used by the #1396 base walk below; defined after
// `conversion_rank` because its TemplateId leg belongs with the other
// registry probes.
const Declaration* class_decl_of_type(const Node& t, SymbolTable& st,
                                      const Scope* scope);

// #1396 — derived-to-base when the BASE is a class-template
// specialisation. Two things kept the B5 arm below from ever seeing
// that shape: it is gated on BOTH sides being a NameRef /
// QualifiedName, and `Declaration::bases` records a TemplateId base as
// the PRIMARY template's Declaration (scope_builder's CB-211 note), so
// `is_derived_from` could at best answer "derives from SOME `B<…>`",
// never "from `B<int>`". `struct D : B<int>` against a `B<int>`
// parameter therefore ranked Incompat — EVERY candidate did — and
// #1394's fallback pin then handed the call the first-declared
// overload, which is how `g(B<int>&)` came to bind a `const D`.
//
// So walk the base clause in the AST, where the arguments are written
// out, and compare each base type node against the target under the
// ONE canonical-identity rule this file already uses
// (`same_canonical_type`, #1385) — that is what makes `B<int>` match
// `B<int>` and refuse `B<double>`. Intermediate bases (`D : M<int>`,
// `M<T> : B<T>`) are reached by resolving each base node to its class
// Declaration — the INSTANCE for a TemplateId, whose AST carries the
// substituted base clause. Depth- and cycle-guarded; answers only
// "some reachable base spells the target", the same weak verdict
// `is_derived_from` gives (access, ambiguity and virtual bases stay
// deferred, exactly as the B5 comment says).
bool derives_from_spelled_base(const Declaration* derived, const Node& target,
                               SymbolTable& st, int depth,
                               std::unordered_set<const Declaration*>& seen) {
    if (!derived || !derived->ast_node || depth > 8) return false;
    if (!seen.insert(derived).second) return false;
    std::vector<const Node*> specs;
    auto take = [&](const Node& n) {
        if (n.kind == NodeKind::BaseSpec) {
            specs.push_back(&n);
        } else if (n.kind == NodeKind::BaseSpecList) {
            for (const auto& bs : n.children) {
                if (bs && bs->kind == NodeKind::BaseSpec) {
                    specs.push_back(bs.get());
                }
            }
        }
    };
    for (const auto& c : derived->ast_node->children) {
        if (c) take(*c);
    }
    for (const Node* bs : specs) {
        if (bs->children.empty() || !bs->children[0]) continue;
        const Node& base_t = *bs->children[0];
        if (same_canonical_type(base_t, target, st.target_info())) return true;
        const Declaration* bd =
            class_decl_of_type(base_t, st, derived->owning_scope);
        if (bd && derives_from_spelled_base(bd, target, st, depth + 1, seen)) {
            return true;
        }
    }
    return false;
}

// [dcl.init.ref]/5 as ONE predicate — see semantics/ref_binding.h. The
// reference arm of `conversion_rank` below decides through it and maps
// the verdict onto the rank ladder.
//
// `kSubRefBindInvalid` is the historical FINITE penalty of the two
// distrusted bindings — `T&&` from an lvalue, a non-const `T&` from an
// argument not known to be an lvalue — kept ONLY on the `Unknown`
// verdicts the predicate cannot decide (a dependent or aliased referent,
// an unknown category, a class relation it does not read). A binding it
// PROVES forbidden is `NotViable` and rejected outright (refbind S3:
// before, `LvalueToRref` / `RvalueToNonConstLref` paid this penalty and
// the candidate stayed in the set, where it could cross a viable
// sibling's ranks or beat the implicit copy / move).
constexpr int kSubRefBindInvalid = 100;

}  // namespace

namespace refbind {

namespace {

// `CPPLET_DBG_REFBIND` census: one counter per (verdict, reason),
// printed (or appended to a file) once at teardown.
struct RefBindCensus {
    long n[4][static_cast<int>(Reason::Count_)] = {};
    long hard = 0;
    // `Unknown` verdicts whose historical rank is kRankIncompat anyway
    // (no referent conversion and no penalty to add): rejected today.
    long unknown_incompat = 0;
    ~RefBindCensus() {
        const char* env = std::getenv("CPPLET_DBG_REFBIND");
        if (!env || !*env) return;
        long total = 0;
        long per[4] = {0, 0, 0, 0};
        for (int v = 0; v < 4; ++v) {
            for (int r = 0; r < static_cast<int>(Reason::Count_); ++r) {
                per[v] += n[v][r];
            }
            total += per[v];
        }
        if (!total) return;
        std::string line = "[refbind-stat] queries=" + std::to_string(total);
        for (int v = 0; v < 4; ++v) {
            line += " ";
            line += verdict_name(static_cast<Verdict>(v));
            line += "=" + std::to_string(per[v]);
        }
        line += " hard=" + std::to_string(hard);
        line += " Unknown-incompat=" + std::to_string(unknown_incompat);
        for (int v = 0; v < 4; ++v) {
            for (int r = 0; r < static_cast<int>(Reason::Count_); ++r) {
                if (!n[v][r]) continue;
                line += " ";
                line += verdict_name(static_cast<Verdict>(v));
                line += "/";
                line += reason_name(static_cast<Reason>(r));
                line += "=" + std::to_string(n[v][r]);
            }
        }
        line += "\n";
        if (env[0] == '1' && env[1] == '\0') {
            std::fputs(line.c_str(), stderr);
            return;
        }
        if (std::FILE* f = std::fopen(env, "a")) {
            std::fputs(line.c_str(), f);
            std::fclose(f);
        }
    }
};
RefBindCensus g_refbind_census;
const bool kRefBindCensusOn = [] {
    const char* env = std::getenv("CPPLET_DBG_REFBIND");
    return env && *env;
}();

Result tally(Result r) {
    if (kRefBindCensusOn) {
        ++g_refbind_census.n[static_cast<int>(r.verdict)]
                            [static_cast<int>(r.reason)];
        if (r.hard) ++g_refbind_census.hard;
        if (r.verdict == Verdict::Unknown && r.rank == kRankIncompat) {
            ++g_refbind_census.unknown_incompat;
        }
    }
    return r;
}

Result direct(int rank) {
    return tally({Verdict::Direct, Reason::Compatible, rank, false});
}
Result via_temporary(Reason why, int rank) {
    return tally({Verdict::ViaTemporary, why, rank, false});
}
Result refused(Reason why) {
    return tally({Verdict::NotViable, why, kRankIncompat, true});
}
Result unknown(Reason why, int historical_rank) {
    return tally({Verdict::Unknown, why, historical_rank, false});
}

// The relation [dcl.init.ref]/4 asks about, as far as it can be read.
enum class Rel { Compatible, RelatedNotCompatible, Unrelated, Unknown };

// S6 review — every base of `d`, transitively, resolved: scope_builder
// leaves a NULL entry in `Declaration::bases` for a base it could not
// resolve (a dependent or forward-referenced one), and a class whose
// base set is not fully read cannot be proven unrelated to anything.
bool class_bases_fully_read(const Declaration* d) {
    std::unordered_set<const Declaration*> seen;
    std::vector<const Declaration*> work{d};
    while (!work.empty()) {
        const Declaration* c = work.back();
        work.pop_back();
        if (!c) return false;
        if (!seen.insert(c).second) continue;
        for (const Declaration* b : c->bases) {
            if (!b) return false;
            work.push_back(b);
        }
    }
    return true;
}

const Node* peel_ref_and_cv(const Node* x) {
    if (x && x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        x = x->children[0].get();
    }
    return x;
}

// Why a relation stayed unread, from the shape of the two referents.
Reason unknown_reason(const Node& arg_type, const Node& referent) {
    const Node* sides[2] = {peel_ref_and_cv(&arg_type),
                            peel_ref_and_cv(&referent)};
    for (const Node* x : sides) {
        if (!x || x->is_dependent || tree_has_dependent_name_ref(*x)) {
            return Reason::DependentReferent;
        }
    }
    for (const Node* x : sides) {
        if (x->kind != NodeKind::TemplateId || x->children.empty()) continue;
        const Node* h = x->children[0].get();
        if (h && h->kind == NodeKind::QualifiedName && !h->children.empty()) {
            h = h->children.back().get();
        }
        const Declaration* hd = h ? h->resolved_decl : nullptr;
        const Node* dn = hd ? hd->ast_node : nullptr;
        if (dn && dn->kind == NodeKind::TemplateDecl) {
            dn = template_wrapped_decl(*dn);
        }
        if (dn && (dn->kind == NodeKind::UsingAliasDecl
                   || dn->kind == NodeKind::TypedefDecl)) {
            return Reason::AliasTemplate;
        }
    }
    for (const Node* x : sides) {
        if (x->kind == NodeKind::NameRef && !x->resolved_decl) {
            return Reason::DependentReferent;
        }
    }
    return Reason::ClassConversionNotModelled;
}

// The class a type node names (through cv / one reference), or null.
const Declaration* class_of(const Node& t, SymbolTable& st,
                            const Scope* scope) {
    const Node* x = peel_ref_and_cv(&t);
    if (!x) return nullptr;
    // Through an alias spelling (`std::string`), the way
    // `user_defined_conversion` reaches a class-template instance.
    for (int hop = 0; hop < 8 && x->kind != NodeKind::TemplateId; ++hop) {
        if (x->kind != NodeKind::NameRef
            && x->kind != NodeKind::QualifiedName) {
            break;
        }
        const Node* next = alias_target_type(*x, st, scope);
        if (!next || next == x) break;
        x = peel_ref_and_cv(next);
        if (!x) return nullptr;
    }
    const Declaration* d = x->kind == NodeKind::TemplateId
        ? resolve_templateid_instance(*x, st.target_info())
        : resolve_class_decl(*x, st, scope);
    if (!d || d->kind != DeclKind::Type || !d->introduced_scope) {
        return nullptr;
    }
    return d;
}

// Is a user-defined conversion from an argument EXPRESSION of type
// `arg_type` (cv `arg_cv`, category `src_lvalue`) to `referent`
// PROVABLE — a non-explicit conversion function whose implicit object
// parameter takes the argument, or a converting constructor whose
// parameter binds it? `user_conversion_exists` (#1939) is that
// question, one-sided: false means "not provable", never "absent".
//
// Asked for an RVALUE-reference target only, so a class source with a
// conversion function returning an LVALUE reference (`operator int&()`)
// is refused as not provable: [dcl.init.ref]/5.4.1 direct-initialises
// the `int&&` from that lvalue, which /5.4.4 refuses, yet
// `user_conversion_exists` would count it.
// For a NON-class source (`const char*` to `std::string&&`) the target's
// converting constructors decide; `user_conversion_exists` does not read
// constructor TEMPLATES, so when it says no, the pair is still provable
// when no non-template converting constructor of the target takes its
// parameter by `&&` or by non-const `&` — every constructor the
// category-blind rank could have found then takes an lvalue.
bool class_has_lvalue_ref_conversion(const Declaration& cls) {
    for (const auto& kv : cls.introduced_scope->by_name) {
        if (kv.first.size() <= 9 || kv.first.substr(0, 9) != "operator ") {
            continue;
        }
        for (const Declaration* d : kv.second) {
            if (!d || d->kind != DeclKind::Function || !d->ast_node) continue;
            const Node& fn = *d->ast_node;
            if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) {
                continue;
            }
            if (fn.children.empty() || !fn.children[0]) return true;
            const ProbeRefShape rs = probe_ref_shape(*fn.children[0]);
            if (rs.is_ref && !rs.is_rvalue_ref) return true;
        }
    }
    return false;
}

bool ctor_takes_non_lvalue_param(const Declaration& cls, const Node& to) {
    const auto* hit = cls.introduced_scope->find_direct(cls.name);
    if (!hit && to.kind == NodeKind::TemplateId && !to.children.empty()
        && to.children[0]) {
        const Node& h = *to.children[0];
        const std::string_view bare =
            h.kind == NodeKind::QualifiedName && !h.children.empty()
                && h.children.back()
            ? h.children.back()->text
            : h.text;
        if (!bare.empty()) hit = cls.introduced_scope->find_direct(bare);
    }
    if (!hit) return false;
    for (const Declaration* d : *hit) {
        if (!d || d->is_explicit || d->is_template || !d->ast_node) continue;
        const Node& cd = *d->ast_node;
        if (cd.kind != NodeKind::CtorDecl && cd.kind != NodeKind::CtorDef) {
            continue;
        }
        if (cd.children.size() < 2 || !cd.children[1]
            || cd.children[1]->kind != NodeKind::ParamList) {
            continue;
        }
        if (!callable_with_one_arg(*d)) continue;
        for (const auto& c : cd.children[1]->children) {
            if (!c || c->kind != NodeKind::ParamDecl) continue;
            if (c->children.empty() || !c->children[0]) return true;
            const ProbeRefShape ps = probe_ref_shape(*c->children[0]);
            if (ps.is_ref && (ps.is_rvalue_ref || !ps.is_const)) return true;
            break;   // the first parameter is the one the argument binds
        }
    }
    return false;
}

// refbind S3 — may a hard refusal read the referent's spelling at face
// value? Two facts the written shape can hide behind an alias:
//   * that the referent is not itself a reference — `LRef<T>&&` with
//     `using LRef = X&` collapses to `T&` ([dcl.ref]/6) and binds an
//     lvalue (`type_provably_non_reference`: pinned non-template aliases
//     followed, an alias TEMPLATE refused);
//   * for the `RvalueToNonConstLref` refusal also its top-level cv —
//     `CI&` with `using CI = const int` is `const int&`, which binds an
//     rvalue, while `top_cv_quals` reads only written `QualifiedType`s.
//     So that refusal needs the referent spelled WITHOUT any alias: a
//     fundamental type, a pointer / pointer-to-member (its own cv is the
//     written wrapper), or a name / class-template-id pinned straight to
//     a class or enumeration.
bool referent_cv_is_written(const Node& referent) {
    const Node* t = &referent;
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->is_dependent) return false;
    switch (t->kind) {
    case NodeKind::BuiltinType:
        return t->keyword_id != KeywordId::Auto
            && t->keyword_id != KeywordId::Decltype;
    case NodeKind::PointerType:
    case NodeKind::MemberPointerType:
        return true;
    case NodeKind::NameRef:
    case NodeKind::QualifiedName: {
        if (value_category::alias_hop_through_pin(t)) return false;
        const Node* leaf = t;
        if (t->kind == NodeKind::QualifiedName && !t->resolved_decl
            && !t->children.empty() && t->children.back()) {
            leaf = t->children.back().get();
        }
        const Declaration* d = leaf->resolved_decl;
        return d && d->kind == DeclKind::Type && !d->is_dependent
            && d->ast_node
            && (d->ast_node->kind == NodeKind::ClassDecl
                || d->ast_node->kind == NodeKind::EnumDecl);
    }
    case NodeKind::TemplateId:
        return value_category::type_provably_non_reference(t);
    default:
        return false;
    }
}

bool udc_takes_source(const Node& arg_type, unsigned arg_cv,
                      const Node& referent, bool src_lvalue,
                      SymbolTable& st, const Scope* scope,
                      const Scope* param_scope) {
    const Node* from = peel_ref_and_cv(&arg_type);
    const Node* to = peel_ref_and_cv(&referent);
    if (!from || !to) return false;
    const Declaration* from_cls = class_of(*from, st, scope);
    const Declaration* to_cls =
        class_of(*to, st, param_scope ? param_scope : scope);
    if (!from_cls && !to_cls) return false;
    if (from_cls && class_has_lvalue_ref_conversion(*from_cls)) return false;
    if (user_conversion_exists(*from, from_cls, *to, to_cls, st, scope,
                               src_lvalue, (arg_cv & kCvConst) != 0,
                               /*to_lvalue_ref=*/false)) {
        return true;
    }
    return !from_cls && to_cls && !ctor_takes_non_lvalue_param(*to_cls, *to);
}

}  // namespace

static Result ref_binding_unguarded(const Node& arg_type, unsigned arg_cv,
                             Category category, const Node& p,
                             SymbolTable& st, const Scope* scope,
                             const Scope* param_scope, bool allow_udc);

// S6 review — a verdict that asserts a reference-RELATED binding (Direct,
// or a temporary of a related-but-not-compatible type) is only as sound
// as the cv guard behind it. When the argument is more cv-qualified than
// the referent and the guard could not compare them (a referent shape
// `is_concrete_referent` does not read), the verdict is downgraded to
// Unknown with its rank kept: the ranking is unchanged, and no consumer
// (S3's rejection, S4's proofs, the S5 / S6 IR vetoes) may rest on it.
Result ref_binding(const Node& arg_type, unsigned arg_cv, Category category,
                   const Node& p, SymbolTable& st, const Scope* scope,
                   const Scope* param_scope, bool allow_udc) {
    Result r = ref_binding_unguarded(arg_type, arg_cv, category, p, st, scope,
                                     param_scope, allow_udc);
    if (r.verdict != Verdict::Direct
        && !(r.verdict == Verdict::ViaTemporary
             && r.reason == Reason::TempRelatedNotCompat)) {
        return r;
    }
    const Node& pointee = *p.children[0];
    if ((arg_cv & ~top_cv_quals(pointee)) == 0) return r;
    if (is_concrete_referent(arg_type) && is_concrete_referent(pointee)) {
        return r;
    }
    return unknown(Reason::CvNotCompared, r.rank);
}

static Result ref_binding_unguarded(const Node& arg_type, unsigned arg_cv,
                             Category category, const Node& p,
                             SymbolTable& st, const Scope* scope,
                             const Scope* param_scope, bool allow_udc) {
    const Node& pointee = *p.children[0];
    // Every historical rule below reads `!lv` ("not proven an lvalue")
    // as an rvalue; `known_rvalue` — a PROVEN xvalue or prvalue — is
    // what a VERDICT may rely on.
    const bool lv = category == Category::LValue;
    const bool known_rvalue =
        category == Category::XValue || category == Category::PRValue;
    // An unstamped ReferenceType reads as `&` (lower_type.cpp's reading).
    const bool rref = p.punct_id == PunctuatorId::LogicalAnd;
    const unsigned rq = top_cv_quals(pointee);
    // [dcl.init.ref]/5.4: a temporary is bound only by an rvalue
    // reference or an lvalue reference to const non-volatile (/5.2).
    const bool can_temp =
        rref || ((rq & kCvConst) != 0 && (rq & kCvVolatile) == 0);

    // `classify_reference_binding(arg_type, pointee)`, asked once.
    bool rb_done = false;
    RefBinding rb_cached = RefBinding::Unknown;
    auto rb = [&]() {
        if (!rb_done) {
            rb_cached = classify_reference_binding(arg_type, pointee, st,
                                                   scope, param_scope);
            rb_done = true;
        }
        return rb_cached;
    };
    // The relation, read one step further than `classify_reference_
    // binding` does: the same class on both sides (cv aside) is
    // reference-related, and a pair only a USER-DEFINED conversion joins
    // is not ([dcl.init.ref]/4: same type or a base — Exact or
    // derived-to-base ranks, never kRankUserConversion).
    auto relation = [&](int inner) {
        switch (rb()) {
        case RefBinding::Compatible: return Rel::Compatible;
        case RefBinding::RelatedNotCompatible:
            return Rel::RelatedNotCompatible;
        case RefBinding::Unrelated: return Rel::Unrelated;
        case RefBinding::Unknown: break;
        }
        const Node* x = peel_ref_and_cv(&arg_type);
        const Node* y = peel_ref_and_cv(&pointee);
        if (x && y
            && (types_equal_with_identity(*x, *y, st.target_info()) || same_pinned_type(*x, *y)
                || same_canonical_type(*x, *y, st.target_info()))) {
            return Rel::Compatible;   // the cv direction is the guard's
        }
        // refbind S3 — a class referent that is a BASE of the
        // argument's class: reference-related, and reference-compatible
        // up to cv ([dcl.init.ref]/4 — `B*` from `D*` is a standard
        // pointer conversion; the cv direction is again the guard's).
        // Read through the same two derivation readers the ranker's
        // derived-to-base arms use (`is_derived_from`, and
        // `derives_from_spelled_base` for a class-template base);
        // concrete classes only.
        if (x && y && is_concrete_referent(*x) && is_concrete_referent(*y)) {
            const Declaration* xc = class_of(*x, st, scope);
            const Declaration* yc =
                class_of(*y, st, param_scope ? param_scope : scope);
            if (xc && yc && xc != yc) {
                if (is_derived_from(xc, yc)) return Rel::Compatible;
                std::unordered_set<const Declaration*> seen;
                if (y->kind == NodeKind::TemplateId
                    && derives_from_spelled_base(xc, *y, st, 0, seen)) {
                    return Rel::Compatible;
                }
                // S6 review (#2276 item 2) — two DIFFERENT classes, the
                // referent not a base of the argument's class: NOT
                // reference-related ([dcl.init.ref]/4), whatever
                // conversion function or converting constructor joins
                // them. The cv guard compares cv only between related
                // types, so `const C` with `operator X() const` binds
                // `X&&` through a temporary (the UDC path, /5.4.1) —
                // before, the guard read the pair as Unknown and the
                // ranker fell back to `const X&`. Only where the
                // argument's whole base graph is READ (no unresolved
                // base anywhere) and both sides are plain class names:
                // a specialisation's bases may be spelled through
                // template arguments `is_derived_from` does not follow.
                if (x->kind != NodeKind::TemplateId
                    && y->kind != NodeKind::TemplateId
                    && class_bases_fully_read(xc)
                    && xc->ast_node && yc->ast_node
                    && xc->ast_node->kind == NodeKind::ClassDecl
                    && yc->ast_node->kind == NodeKind::ClassDecl) {
                    return Rel::Unrelated;
                }
            }
            // refbind S4 — a fundamental type and a class are never
            // reference-related ([dcl.init.ref]/4: neither is the other
            // nor a base of it). Only the referent conversion — a
            // user-defined one, into a temporary — can join them.
            auto fundamental = [](const Node* n) {
                return n->kind == NodeKind::BuiltinType
                    && n->keyword_id != KeywordId::Auto
                    && n->keyword_id != KeywordId::Decltype;
            };
            if (fundamental(x) && yc) return Rel::Unrelated;
            if (fundamental(y) && xc) return Rel::Unrelated;
        }
        if (inner >= kRankUserConversion) return Rel::Unrelated;
        return Rel::Unknown;
    };

    // [dcl.init.ref]/5: the referent must be at least as cv-qualified
    // as a reference-RELATED initialiser (/5.1 for a direct binding,
    // /5.4.4 for a temporary) — `int&` binding a `const int` lvalue is
    // ill-formed, yet the referent comparison scores it `kRankCvAdjust`
    // because `strip_const` ignores the direction (#337). Concrete
    // referents only: `T&` / `T&&` deduce the const away legitimately.
    // An UNRELATED initialiser's cv constrains nothing: a temporary of
    // the referent type is copy-initialised from it (/5.4.1-2), which
    // an rvalue reference or a `const` non-volatile lvalue reference
    // binds — `const int` to `long&&` or to `const long&` is viable.
    if ((arg_cv & ~rq) != 0 && is_concrete_referent(arg_type)
        && is_concrete_referent(pointee)) {
        switch (relation(kRankIncompat)) {
        case Rel::Compatible:
        case Rel::RelatedNotCompatible:
            return refused(Reason::CvDrop);
        case Rel::Unrelated:
            if (!can_temp) return refused(Reason::NonConstLrefNeedsTemp);
            break;   // binds a temporary: ranked below
        case Rel::Unknown:
            return unknown(unknown_reason(arg_type, pointee),
                           kRankIncompat);
        }
    }
    // [basic.type.qualifier]/2 — cv on an array applies to the ELEMENT
    // type, so `const char (&)[N]` carries its const under the
    // ArrayType rather than on top. Without looking through the array
    // the binding read as a plain `T&` and every non-lvalue-classified
    // argument (a string literal, a materialised temporary array) took
    // the invalid-bind penalty below. #353.
    const Node* const_probe = &pointee;
    if (const_probe->kind == NodeKind::ArrayType
        && !const_probe->children.empty() && const_probe->children[0]) {
        const_probe = const_probe->children[0].get();
    }
    const bool param_const_lvalue_ref =
        !rref && const_probe->kind == NodeKind::QualifiedType
        && const_probe->keyword_id == KeywordId::Const;
    // #1443 — [dcl.init.ref]/5.3-5.4: an rvalue (and a temporary a
    // conversion makes) binds an lvalue reference only to a const
    // NON-volatile type. `f(const volatile int&)` is not viable for `3`.
    // Not-an-lvalue is the ranker's one category input here; a VOLATILE
    // argument keeps the historical penalty path (it is the shape the
    // old comparison let through), so nothing the prefix accepted is
    // refused on an undecided category.
    if (!rref && !lv && (top_cv_quals(*const_probe) & kCvVolatile) != 0
        && (arg_cv & kCvVolatile) == 0) {
        if (known_rvalue) return refused(Reason::VolatileLrefFromRvalue);
        const Rel r = relation(kRankIncompat);
        if (r == Rel::Unrelated || r == Rel::RelatedNotCompatible) {
            return refused(Reason::NonConstLrefNeedsTemp);
        }
        return unknown(Reason::UnknownCategory, kRankIncompat);
    }
    // The historical finite penalties: `T&&` from an lvalue, and a
    // non-const `T&` from an argument not known to be an lvalue.
    int penalty = 0;
    if (rref && lv) {
        penalty = kSubRefBindInvalid;
    } else if (!rref && !lv) {
        penalty = param_const_lvalue_ref ? 0 : kSubRefBindInvalid;
    }
    // The REFERENT conversion: a type-to-type question, no binding.
    const int inner = conversion_rank(arg_type, pointee, st, scope,
                                      param_scope, allow_udc,
                                      category);
    if (inner == kRankIncompat) {
        // An incompatible CONCRETE referent rejects the candidate —
        // `inner + penalty` would turn the -1 sentinel into a small,
        // viable-looking rank (#327); so does an array referent of a
        // different KNOWN extent (`const char (&)[6]` from a `const
        // char[4]`, #353). DEPENDENT referents (a template's `R&&` /
        // `const T&` ranked pre-substitution) keep the historical
        // penalty-not-reject answer: conversion_rank cannot compare
        // them and deduction / constraints decide later — rejecting
        // here broke the ranges transform-closure `operator()<R>(R&&)`.
        auto literal_extent = [](const Node& t) -> const Node* {
            if (t.kind != NodeKind::ArrayType || t.children.size() < 2) {
                return nullptr;
            }
            const Node* sz = t.children[1].get();
            return (sz && sz->kind == NodeKind::IntegerLit) ? sz : nullptr;
        };
        const Node* a = &arg_type;
        while (a->kind == NodeKind::QualifiedType && !a->children.empty()
               && a->children[0]
               && (a->keyword_id == KeywordId::Const
                   || a->keyword_id == KeywordId::Volatile)) {
            a = a->children[0].get();
        }
        const Node* a_ext = literal_extent(*a);
        const Node* p_ext = literal_extent(pointee);
        if (a_ext && p_ext && a_ext->int_value != p_ext->int_value) {
            return refused(Reason::ArrayExtent);
        }
        const Node* pr = &pointee;
        while (pr && pr->kind == NodeKind::QualifiedType
               && !pr->children.empty()) {
            pr = pr->children[0].get();
        }
        const bool concrete_pointee =
            pr && (pr->kind == NodeKind::BuiltinType
                   || (pr->kind == NodeKind::NameRef && !pr->is_dependent
                       && pr->resolved_decl
                       && pr->resolved_decl->kind == DeclKind::Type));
        if (concrete_pointee) return refused(Reason::IncompatibleReferent);
        // Not dependent and not an alias template: a concrete referent
        // shape the reject above does not read (a pointer, a class-
        // template specialisation, a function type).
        const Reason why = unknown_reason(arg_type, pointee);
        return unknown(why == Reason::ClassConversionNotModelled
                           ? Reason::OpaqueReferent
                           : why,
                       inner + penalty);
    }
    // #2172 — a viable REFERENT conversion is not a viable BINDING.
    // When the referent is not reference-compatible with the argument
    // ([dcl.init.ref]/4: `volatile int*` / `const int*` with `int*`,
    // `B*` with `D*`, `long` with `int`), the reference binds a
    // temporary (/5.4) — refused by an lvalue reference to a non-const
    // or volatile type (/5.2), and by an rvalue reference when the two
    // types are reference-RELATED and the argument is an lvalue
    // (/5.4.4). The rank of the referent conversion — Exact for a
    // qualification adjustment — says nothing about this.
    if (rb() == RefBinding::RelatedNotCompatible
        || rb() == RefBinding::Unrelated) {
        if (!rref && ((rq & kCvConst) == 0 || (rq & kCvVolatile) != 0)) {
            return refused(Reason::NonConstLrefNeedsTemp);
        }
        if (rref && lv && rb() == RefBinding::RelatedNotCompatible) {
            return refused(Reason::RelatedLvalueToRref);
        }
    }
    // CB-11 tiebreaker: when the referent comparison fell back to
    // `kRankConversion` (the alias-template-TemplateId fallback — the
    // opaque-type case where we can't tell if `arg` and `pointee` would
    // actually match), charge a 1-tick extra on `const T&` binding a
    // non-lvalue, so `f(T&&)` wins an alias-wrapped xvalue
    // (`f(my_move(x))`) per [over.ics.rank]/3.3 instead of source order
    // picking `f(const T&)`. Confined to the fallback case: a wider
    // const-lref penalty broke the iostream / std-array tests by
    // promoting body-less synth operators over `const T&` overloads.
    int rank = inner;
    if (inner == kRankConversion && param_const_lvalue_ref && !lv) {
        rank += 1;
    }
    const Rel rel = relation(inner);
    const Reason temp_why = rb() == RefBinding::Unknown
        ? Reason::TempUserConversion
        : (rel == Rel::RelatedNotCompatible ? Reason::TempRelatedNotCompat
                                            : Reason::TempUnrelated);
    if (rref && lv) {
        // [dcl.init.ref]/5.4.4 forbids an lvalue initialiser of `T&&`
        // only when the two types are reference-RELATED — refused, so
        // the candidate leaves the set (a referent an alias spelling
        // could collapse to `T&`, [dcl.ref]/6, stays undecided with the
        // historical penalty). An UNRELATED lvalue (`int` to `long&&`, a
        // class to `Other&&` through a converting constructor) is
        // converted into a temporary the reference binds (/5.4.1-2), so
        // `f(long&&)` is viable — and beats the non-viable `f(int&&)`.
        switch (rel) {
        case Rel::Compatible:
            if (!value_category::type_provably_non_reference(&pointee)) {
                return unknown(Reason::AliasedReferent, rank + penalty);
            }
            return refused(Reason::LvalueToRref);
        case Rel::Unrelated:
            // A pair only a USER-DEFINED conversion joins: the referent
            // rank (`user_defined_conversion`) is category-blind, so it
            // also counts a converting ctor taking `P&&` or an
            // `operator long() &&` — neither callable on an lvalue
            // ([over.match.funcs]/4, [dcl.init.ref]/5.4.4 on the ctor's
            // own parameter). Viable only when a conversion that TAKES
            // this lvalue (and its cv) is provable; otherwise the
            // historical answer stands.
            if (rb() == RefBinding::Unknown
                && !udc_takes_source(arg_type, arg_cv, pointee,
                                     /*src_lvalue=*/true, st, scope,
                                     param_scope)) {
                break;
            }
            return via_temporary(temp_why, rank);
        case Rel::RelatedNotCompatible:   // refused above
        case Rel::Unknown:
            break;
        }
        return unknown(unknown_reason(arg_type, pointee), rank + penalty);
    }
    if (penalty) {
        // A non-const `T&` from an argument not known to be an lvalue.
        if (rel != Rel::Compatible) {
            return unknown(rel == Rel::Unknown
                               ? unknown_reason(arg_type, pointee)
                               : Reason::ClassConversionNotModelled,
                           rank + penalty);
        }
        if (known_rvalue) {
            if (!referent_cv_is_written(pointee)) {
                return unknown(Reason::AliasedReferent, rank + penalty);
            }
            return refused(Reason::RvalueToNonConstLref);
        }
        return unknown(Reason::UnknownCategory, rank + penalty);
    }
    if (rel == Rel::Unknown) {
        return unknown(unknown_reason(arg_type, pointee), rank);
    }
    if (rref) {
        // Not known to be an lvalue: an rvalue binds a compatible
        // referent directly and anything else through a temporary; an
        // lvalue binds only an unrelated one (through a temporary).
        if (rel == Rel::Unrelated) return via_temporary(temp_why, rank);
        if (!known_rvalue) return unknown(Reason::UnknownCategory, rank);
        if (rel == Rel::Compatible) return direct(rank);
        return via_temporary(temp_why, rank);
    }
    if (!can_temp) {
        // A non-const / volatile `T&` from an lvalue binds only a
        // compatible referent, directly. A user-defined conversion here
        // is a conversion FUNCTION returning an lvalue (/5.1.2) or
        // nothing at all — not read.
        if (rel == Rel::Compatible) return direct(rank);
        // refbind S4 — a FUNDAMENTAL argument has no conversion function,
        // so an unrelated class referent is reachable only through a
        // converting constructor's temporary, which this reference
        // cannot bind (/5.2): `P&` from an `int` with `P(int)`.
        if (rel == Rel::Unrelated) {
            const Node* x = peel_ref_and_cv(&arg_type);
            if (x && x->kind == NodeKind::BuiltinType
                && x->keyword_id != KeywordId::Auto
                && x->keyword_id != KeywordId::Decltype
                && is_concrete_referent(pointee)
                && class_of(pointee, st, param_scope ? param_scope : scope)) {
                return refused(Reason::NonConstLrefNeedsTemp);
            }
        }
        return unknown(Reason::ClassConversionNotModelled, rank);
    }
    // `const T&`, any category: direct when compatible, else through a
    // temporary.
    if (rel == Rel::Compatible) return direct(rank);
    return via_temporary(temp_why, rank);
}

const char* verdict_name(Verdict v) {
    switch (v) {
    case Verdict::Direct: return "Direct";
    case Verdict::ViaTemporary: return "ViaTemporary";
    case Verdict::NotViable: return "NotViable";
    case Verdict::Unknown: return "Unknown";
    }
    return "?";
}

const char* reason_name(Reason r) {
    switch (r) {
    case Reason::None: return "None";
    case Reason::Compatible: return "Compatible";
    case Reason::TempUnrelated: return "TempUnrelated";
    case Reason::TempRelatedNotCompat: return "TempRelatedNotCompat";
    case Reason::TempUserConversion: return "TempUserConversion";
    case Reason::CvDrop: return "CvDrop";
    case Reason::NonConstLrefNeedsTemp: return "NonConstLrefNeedsTemp";
    case Reason::VolatileLrefFromRvalue: return "VolatileLrefFromRvalue";
    case Reason::RelatedLvalueToRref: return "RelatedLvalueToRref";
    case Reason::LvalueToRref: return "LvalueToRref";
    case Reason::RvalueToNonConstLref: return "RvalueToNonConstLref";
    case Reason::ArrayExtent: return "ArrayExtent";
    case Reason::IncompatibleReferent: return "IncompatibleReferent";
    case Reason::DependentReferent: return "DependentReferent";
    case Reason::AliasTemplate: return "AliasTemplate";
    case Reason::AliasedReferent: return "AliasedReferent";
    case Reason::OpaqueReferent: return "OpaqueReferent";
    case Reason::UnknownCategory: return "UnknownCategory";
    case Reason::ClassConversionNotModelled:
        return "ClassConversionNotModelled";
    case Reason::CvNotCompared:
        return "CvNotCompared";
    case Reason::Count_: break;
    }
    return "?";
}

}  // namespace refbind

namespace {

int conversion_rank(const Node& arg_type, const Node& param_type,
                     SymbolTable& st, const Scope* scope,
                     const Scope* param_scope,
                     bool allow_udc,
                     refbind::Category arg_cat) {
    const bool arg_is_lvalue = arg_cat == refbind::Category::LValue;
    // #816 — the identity shortcut must not outrank the reference
    // BINDING rule. A named rvalue-reference parameter has DECLARED
    // type `T&&` but is an LVALUE ([expr.prim.id.unqual]/2: "the
    // expression is an lvalue if the entity is ... a variable"), so
    // inside `void mid(T&& u)` the argument `u` in `take(u)` infers
    // as `T&&` and `types_equal` handed the `take(T&&)` candidate
    // kRankExact — beating its `take(const T&)` sibling, which only
    // ever reaches kRankCvAdjust. [dcl.init.ref]/5 says the opposite:
    // an rvalue reference binds only to an rvalue, so the const-lvalue
    // overload is the one that must win. That mis-rank is precisely
    // why `template<class U> void store(U&& u){ vec.push_back(u); }`
    // — a deliberate COPY — silently moved, hollowing out an object
    // the caller still owns.
    //
    // Identical SPELLING is not a legal binding; skip the two identity
    // returns for this pair and let the `p.kind == ReferenceType`
    // branch below decide it ([dcl.init.ref]/5.4.4, through
    // `refbind::ref_binding`). Deliberately narrow: only an argument
    // the caller PROVES an lvalue (`arg_cat == LValue`, computed by the
    // ranking entry points through `arg_category`) takes the detour,
    // and the arg's inferred type equals an `&&` param spelling
    // essentially only for a named rvalue-ref variable — an xvalue
    // argument (`std::move(x)`, `static_cast<T&&>(x)`, a prvalue call)
    // is not an lvalue and keeps its kRankExact. The lvalue-vs-`T&&`
    // pairs that already fell through to the branch below (a plain
    // `int x` against `T&&`) were decided there before this guard
    // existed, so their ranks are unchanged.
    const bool rvalue_ref_param_vs_lvalue_arg =
        arg_is_lvalue
        && param_type.kind == NodeKind::ReferenceType
        && param_type.punct_id == PunctuatorId::LogicalAnd;
    if (!rvalue_ref_param_vs_lvalue_arg) {
        // #1454 — structural equality is not type identity when the
        // two spellings pin to different classes (same leaf name, two
        // namespaces).
        if (types_equal_with_identity(arg_type, param_type, st.target_info())) {
            return kRankExact;
        }
        if (same_pinned_type(arg_type, param_type)) return kRankExact;
        // #1385 — one type, two spellings (see `same_canonical_type`).
        if (same_canonical_type(arg_type, param_type, st.target_info())) return kRankExact;
    }
    if (const Node* ra = reduce_structural_alias(arg_type)) {
        return conversion_rank(*ra, param_type, st, scope, param_scope,
                                allow_udc, arg_cat);
    }
    if (const Node* rp = reduce_structural_alias(param_type)) {
        return conversion_rank(arg_type, *rp, st, scope, param_scope,
                                allow_udc, arg_cat);
    }
    // H6 (corpus c5rv-b) — a `decltype(e)` type-specifier denotes the
    // type the ONE decltype authority answers ([dcl.type.decltype]/1),
    // and is ranked as that type. No arm read it: `f(decltype(K0))`
    // (and `f(decltype(i0))` with `int i0`) was never viable, and the
    // by-name fallback happened to pick it only while every sibling was
    // non-viable too — so once an enum argument ranked through its
    // promotion, `f(int)` won over the exact-match `f(decltype(K0))`.
    // Only a TOP-LEVEL DecltypeExpr whose answer is a value
    // (`decltype_answer_not_yet_a_value`: a type-dependent operand
    // answers nothing, an early unpinned-call answer declines); the
    // `sizeof` / `nullptr` terminators of `alias_target_type` are
    // reached first by their own arms below and answer the same type.
    {
        auto reduce_decltype = [&](const Node& t,
                                   const Scope* sc) -> NodePtr {
            if (t.kind != NodeKind::DecltypeExpr || t.is_dependent) {
                return nullptr;
            }
            NodePtr r = infer_decltype_type(t, st, sc);
            if (!r || r->kind == NodeKind::DecltypeExpr
                || decltype_answer_not_yet_a_value(t, r.get())) {
                return nullptr;
            }
            return r;
        };
        if (NodePtr ra = reduce_decltype(arg_type, scope)) {
            return conversion_rank(*ra, param_type, st, scope, param_scope,
                                    allow_udc, arg_cat);
        }
        if (NodePtr rp = reduce_decltype(param_type,
                                         param_scope ? param_scope : scope)) {
            return conversion_rank(arg_type, *rp, st, scope, param_scope,
                                    allow_udc, arg_cat);
        }
    }
    // #1443 — ALL top-level cv, `volatile` included and in any nesting
    // (`const volatile D` is `QualifiedType const (QualifiedType
    // volatile D)`): `strip_const` peels one `const` only, so a
    // `volatile` class operand reached no class arm below at all and
    // `g(volatile B&)` / `g(const volatile B&)` were BOTH non-viable
    // for a `const volatile D` — the call stayed unpinned and the
    // by-name rescue took the first, cv-dropping, declaration. The
    // qualification DIRECTION is still the reference branch's
    // [dcl.init.ref]/5 guard, which reads both bits (`top_cv_quals`).
    auto strip_top_cv_all = [](const Node& t) -> const Node& {
        const Node* x = &t;
        while (x->kind == NodeKind::QualifiedType && !x->children.empty()
               && x->children[0]
               && (x->keyword_id == KeywordId::Const
                   || x->keyword_id == KeywordId::Volatile)) {
            x = x->children[0].get();
        }
        return *x;
    };
    const Node& a = strip_top_cv_all(arg_type);
    const Node& p = strip_top_cv_all(param_type);
    if ((&a != &arg_type || &p != &param_type)
        && ((types_equal_with_identity(a, p, st.target_info()))   // #1454
            || same_pinned_type(a, p)
            // #1385 — one type, two spellings (see
            // `same_canonical_type`). The qualification DIRECTION is
            // enforced by the reference branch's [dcl.init.ref]/5
            // guard, which `is_concrete_referent` now answers for a
            // concrete class-template specialisation too.
            || same_canonical_type(a, p, st.target_info()))) {
        return kRankCvAdjust;
    }
    // Side-channel alias peel — runs only when the surface
    // structural comparison didn't accept the pair. Peels one
    // level of `using` / `typedef` on either side and re-enters
    // `conversion_rank` once per peeled side. Depth-guarded so
    // chained aliases (`size_type` → `__detail::alloc_size_type
    // <A>::type` → `A::size_type` → `size_t` → `unsigned long`)
    // unroll without cycles. The peel is intentionally
    // conservative — it only progresses when `alias_target_type`
    // returns a strictly different node kind / canonical
    // spelling than the input.
    static thread_local int peel_depth = 0;
    auto progressed = [&st](const Node& before, const Node& after) {
        if (before.kind != after.kind) return true;
        std::string s1, s2;
        spell_tid_canonical(before, s1, st.target_info());
        spell_tid_canonical(after, s2, st.target_info());
        return s1 != s2;
    };
    if (peel_depth < 6) {
        if (const Node* peeled_a =
                alias_target_type(arg_type, st, scope)) {
            if (progressed(arg_type, *peeled_a)) {
                ++peel_depth;
                int r = conversion_rank(*peeled_a, param_type, st, scope,
                                          param_scope, allow_udc, arg_cat);
                --peel_depth;
                if (r != kRankIncompat) return r;
            }
        }
        if (const Node* peeled_p =
                alias_target_type(param_type, st,
                                    param_scope ? param_scope : scope)) {
            if (progressed(param_type, *peeled_p)) {
                ++peel_depth;
                int r = conversion_rank(arg_type, *peeled_p, st, scope,
                                          param_scope, allow_udc, arg_cat);
                --peel_depth;
                if (r != kRankIncompat) return r;
            }
        }
        // Same peel, but fed the cv-STRIPPED node. `alias_target_type`
        // only recognises a bare NameRef / QualifiedName, so a
        // cv-qualified alias (`const S&` parameter over `using S =
        // Str`) reaches the peels above wrapped in a `QualifiedType`
        // and neither of them fires — the candidate then scores
        // kRankIncompat and `x == y` on two `const S&` parameters
        // silently degrades to a bitwise BinaryOp on structs (#267,
        // the `equal_to<string>` shape). The unqualified spellings
        // already worked, which is why only the const-reference form
        // was broken.
        //
        // GATE (the a8bd5e4 lesson): these stripped-side re-ranks
        // compare the peeled node against the OTHER side's full
        // spelling — cv/ref information is asymmetrically lost. That
        // is sound only for proving IDENTITY through an alias
        // (Exact / CvAdjust), never for enabling a conversion: the
        // peel turned `seconds` (NameRef) into `duration<…>`
        // (TemplateId), whose shape-mismatch comparison against
        // `const weekday&` fell into the lenient kRankConversion
        // fallback — and chrono's weekday operator- won the pick for
        // two duration operands (the reverted first landing broke
        // the whole chrono/duration_* std cluster this way). An
        // alias peel may reveal that two spellings name one type; it
        // must not manufacture a conversion path.
        if (&a != &arg_type) {
            if (const Node* peeled_a = alias_target_type(a, st, scope)) {
                if (progressed(a, *peeled_a)) {
                    ++peel_depth;
                    int r = conversion_rank(*peeled_a, param_type, st, scope,
                                              param_scope, allow_udc,
                                              arg_cat);
                    --peel_depth;
                    if (r != kRankIncompat && r < kRankConversion) return r;
                    // #1283 — ONE exception to the gate above, and it
                    // is not a leniency: `strip_const` peeled exactly
                    // the ARGUMENT's TOP-LEVEL const (that is what
                    // `&a != &arg_type` means), and a BY-VALUE
                    // parameter copy-initialises from the argument,
                    // which drops precisely that qualifier
                    // ([dcl.init]/(16.6.2); a prvalue of non-class
                    // type is cv-unqualified, [expr.type]/2). So for
                    // a FUNDAMENTAL peeled type against a non-
                    // reference parameter NOTHING is lost and the
                    // full conversion ladder is legal — the gate's
                    // chrono lesson is about a CLASS shape whose
                    // mismatch falls into the lenient
                    // kRankConversion fallback, and both extra
                    // conditions keep that shape out.
                    //
                    // Without this, `const std::uint8_t k = …;
                    // a[k]` found NO viable `array<T,N>::operator[]
                    // (size_type)` — `unsigned char` → `unsigned
                    // long` is an integral CONVERSION, exactly the
                    // rank the gate refuses — so the SubscriptExpr
                    // was never pinned, `infer_type` answered null
                    // and `auto& v = a[k]` stayed the bare `auto`
                    // anchor, i.e. `(Reference ?)`: the half-type
                    // #1283 is about. cpplet's own
                    // `ChildList::insert / erase_tomb /
                    // refresh_kind` are that shape.
                    if (r != kRankIncompat
                        && peeled_a->kind == NodeKind::BuiltinType
                        && param_type.kind != NodeKind::ReferenceType) {
                        return r;
                    }
                }
            }
        }
        if (&p != &param_type) {
            if (const Node* peeled_p =
                    alias_target_type(p, st,
                                        param_scope ? param_scope : scope)) {
                if (progressed(p, *peeled_p)) {
                    ++peel_depth;
                    int r = conversion_rank(arg_type, *peeled_p, st, scope,
                                              param_scope, allow_udc,
                                              arg_cat);
                    --peel_depth;
                    if (r != kRankIncompat && r < kRankConversion) return r;
                }
            }
        }
        // Alias-template TemplateId peel: `remove_reference_t<int&>`
        // resolves to the alias body `typename
        // remove_reference<int&>::type` after binding the alias's
        // template params. `alias_target_type` only handles plain
        // NameRef / QualifiedName aliases; this branch covers the
        // TemplateId case so `conversion_rank` can compare
        // `remove_reference_t<T>&&` against a concrete `int&&` /
        // `int&` param (the std::move return-type shape).
        // Substituted result is owned locally — pass through as
        // `const Node&` to the recursive call.
        auto try_alias_template_expand =
            [&st](const Node& t) -> NodePtr {
            if (t.kind != NodeKind::TemplateId) return nullptr;
            if (t.children.size() < 2) return nullptr;
            const Node& head = *t.children[0];
            // Accept both `NameRef alias_template` and
            // `QualifiedName ns::alias_template` heads — the
            // resolved_decl pin lives on the leaf NameRef in the
            // QualifiedName case.
            const Declaration* d = nullptr;
            if (head.kind == NodeKind::NameRef) {
                d = head.resolved_decl;
            } else if (head.kind == NodeKind::QualifiedName
                       && !head.children.empty()
                       && head.children.back()) {
                d = head.resolved_decl;
                if (!d) d = head.children.back()->resolved_decl;
            }
            if (!d || !d->ast_node) return nullptr;
            if (d->ast_node->kind != NodeKind::UsingAliasDecl) return nullptr;
            if (!d->template_decl_node) return nullptr;
            const Node& tdecl = *d->template_decl_node;
            if (tdecl.kind != NodeKind::TemplateDecl
                || tdecl.children.size() < 2) return nullptr;
            const Node& ad = *d->ast_node;
            if (ad.children.size() < 2 || !ad.children[1]) return nullptr;
            const Node& aparams = *tdecl.children[0];
            const Node& aargs = *t.children[1];
            if (aparams.kind != NodeKind::TemplateParamList
                || aargs.kind != NodeKind::TemplateArgList) return nullptr;
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            for (std::size_t k = 0; k < aparams.children.size(); ++k) {
                const Node& p = *aparams.children[k];
                const Node* nm_node = nullptr;
                if (p.kind == NodeKind::TemplateTypeParam
                    && !p.children.empty()
                    && p.children[0]->kind == NodeKind::NameRef) {
                    nm_node = p.children[0].get();
                } else if (p.kind == NodeKind::TemplateNonTypeParam
                           && p.children.size() >= 2
                           && p.children[1]->kind == NodeKind::NameRef) {
                    nm_node = p.children[1].get();
                }
                if (!nm_node) continue;
                // A pack alias-param (`size_t... I`) binds ALL
                // remaining args as a pack — scalar zip would map
                // only the first element and leave the body's
                // `I...` unexpanded (unspellable shape, #462).
                if (p.is_pack) {
                    std::vector<const Node*>& elems =
                        pack_mapping[nm_node->text];
                    for (std::size_t j = k; j < aargs.children.size();
                         ++j) {
                        elems.push_back(aargs.children[j].get());
                    }
                    break;
                }
                if (k >= aargs.children.size()) break;
                mapping[nm_node->text] = aargs.children[k].get();
            }
            (void)st;
            SubstitutionResult sr =
                substitute(*ad.children[1], mapping, pack_mapping, st.target_info());
            return (sr.ok && sr.tree) ? std::move(sr.tree) : nullptr;
        };
        // Alias-template TemplateId expansion: if either side is a
        // TemplateId pointing at a `using`-template (e.g.
        // `remove_reference_t<int&>` → body `typename
        // remove_reference<int&>::type`), substitute the body once
        // and recurse. When the recursion can't fully resolve the
        // body either (the underlying class instance like
        // `remove_reference<int&>` may not be materialised — cpplet
        // doesn't yet eagerly instantiate templates referenced
        // only through alias bodies), fall back to a conversion-
        // rank tier rather than kRankIncompat: that keeps the
        // candidate viable so the ref-binding penalty above can
        // drive `std::move`-style xvalue / lvalue overload
        // selection cleanly.
        // After a SUCCESSFUL alias expansion, the recursion's
        // kRankIncompat verdict is trustworthy when BOTH compared
        // shapes are fully concrete (no dependent nodes, every
        // NameRef resolved to a non-TemplateParam) — softening it
        // to kRankConversion kept a previously materialised
        // function-template instance viable for EVERY later call
        // with different pack args, and the specialization
        // tie-break then reused it (#352 pack-instance reuse). The
        // softening remains for unresolvable shapes (`typename
        // C<T>::type` bodies whose class instance isn't
        // materialised).
        // NOTE: deliberately ignores the cached `is_dependent` flag —
        // substituted instance trees inherit it verbatim from the
        // dependent primary (see instantiate.cpp's fully-concrete
        // helper); concreteness is re-derived from live
        // `resolved_decl` pins instead. TID HEADS are exempt from
        // the resolution requirement (an intrinsic rewrite like
        // __make_integer_seq creates fresh, never-re-pinned head
        // NameRefs) — distinctness is judged on the ARG LISTS.
        std::function<bool(const Node&)> concrete_shape =
            [&](const Node& n) -> bool {
            if (n.kind == NodeKind::NameRef) {
                if (!n.resolved_decl) return false;
                if (n.resolved_decl->kind == DeclKind::TemplateParam) {
                    return false;
                }
            }
            for (const auto& c : n.children) {
                if (c && !concrete_shape(*c)) return false;
            }
            return true;
        };
        auto tid_leaf_text = [](const Node& t) -> std::string_view {
            if (t.kind != NodeKind::TemplateId || t.children.empty()
                || !t.children[0]) return {};
            const Node* h = t.children[0].get();
            if (h->kind == NodeKind::QualifiedName && !h->children.empty()
                && h->children.back()) h = h->children.back().get();
            return h->kind == NodeKind::NameRef ? h->text
                                                : std::string_view{};
        };
        auto tid_args_concrete = [&](const Node& t) -> bool {
            if (t.kind != NodeKind::TemplateId || t.children.size() < 2
                || !t.children[1]) return false;
            for (const auto& c : t.children[1]->children) {
                if (c && !concrete_shape(*c)) return false;
            }
            return true;
        };
        // Same-head concrete template-ids with different (strip-
        // filled) arg spellings are DISTINCT types ([temp.type]) —
        // the incompat verdict is trustworthy, don't soften it.
        auto distinct_concrete_tids = [&](const Node& x,
                                          const Node& y) -> bool {
            const std::string_view hx = tid_leaf_text(x);
            if (hx.empty() || hx != tid_leaf_text(y)) return false;
            if (!tid_args_concrete(x) || !tid_args_concrete(y)) {
                return false;
            }
            std::string sx, sy;
            if (!spell_tid_canonical_arg_strip_filled(x, sx, st.target_info())
                || !spell_tid_canonical_arg_strip_filled(y, sy, st.target_info())) {
                return false;
            }
            return sx != sy;
        };
        // #2172 — an alias-template-id the ONE alias-reduction walker
        // (`try_reduce_alias_template_id`, instantiate.h — the
        // walker keys and lowering already use) reduces to a
        // CONCRETE type is ranked as that type, and its verdict is
        // final, Incompat included. The private one-layer expansion
        // below substitutes the alias body and nothing more, so an
        // alias whose body goes through a class-template
        // specialisation pick (`cond_t<B, nofun<I>, T>` =
        // `typename cond<B, nofun<I>, T>::type`, std's
        // `conditional_t`) left `cond<…>::type` unresolved, the
        // recursion answered Incompat, the softening made EVERY such
        // parameter a kRankConversion — and two overloads differing
        // only through the alias tied, the first declared winning:
        // `funset<long, char, long>::fun(7L)` over
        // `fun(fp_t<S, 0, T0>)` / `fun(fp_t<S, 1, T1>)` picked
        // `fun(nofun<0>)`. Outside a template the
        // `fold_variable_templates` STEP writes the same reduction
        // into the parameter's AST, so the ranker saw `nofun<0>` /
        // `long` and was right; an instance member's signature keeps
        // the substituted alias-template-id, and this is where the
        // two now agree. A null / dependent / non-progressing answer
        // leaves the expansion below exactly as before — and so does a
        // walk through an UNDECIDED specialisation pick (an NTTP
        // argument the evaluate-first pick could not make a value:
        // `cond_t<sm<T>::value, …>` over an `integral_constant`-style
        // base, an `enum { value }` trait, a constexpr call), whose
        // primary answer is a guess, not a verdict
        // (`try_reduce_alias_template_id_decided`, instantiate.h).
        auto reduce_alias_template_id =
            [&](const Node& t) -> NodePtr {
            if (t.kind != NodeKind::TemplateId) return nullptr;
            NodePtr r = try_reduce_alias_template_id_decided(t, st);
            if (!r || !concrete_shape(*r) || !progressed(t, *r)) {
                return nullptr;
            }
            return r;
        };
        if (NodePtr arg_reduced = reduce_alias_template_id(arg_type)) {
            ++peel_depth;
            int r = conversion_rank(*arg_reduced, param_type, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            return r;
        }
        if (NodePtr param_reduced = reduce_alias_template_id(param_type)) {
            ++peel_depth;
            int r = conversion_rank(arg_type, *param_reduced, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            return r;
        }
        // The same reduction under a cv-qualifier (`const
        // remove_reference_t<T>&`'s referent, a `const fp_t<…>`
        // parameter) is fed the cv-STRIPPED node and held to the
        // stripped-side GATE above: it may prove that the two
        // spellings name one type (Exact → kRankCvAdjust, the answer
        // the strip_const identity arm at the top gives), never
        // enable a conversion.
        if (&p != &param_type) {
            if (NodePtr param_reduced = reduce_alias_template_id(p)) {
                ++peel_depth;
                int r = conversion_rank(arg_type, *param_reduced, st, scope,
                                          param_scope, allow_udc,
                                          arg_cat);
                --peel_depth;
                if (r == kRankExact) return kRankCvAdjust;
                if (r != kRankIncompat && r < kRankConversion) return r;
            }
        }
        if (NodePtr arg_expanded = try_alias_template_expand(arg_type)) {
            ++peel_depth;
            int r = conversion_rank(*arg_expanded, param_type, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            if (r != kRankIncompat) return r;
            if (distinct_concrete_tids(*arg_expanded, param_type)) {
                return kRankIncompat;
            }
            return kRankConversion;
        }
        if (NodePtr param_expanded = try_alias_template_expand(param_type)) {
            ++peel_depth;
            int r = conversion_rank(arg_type, *param_expanded, st, scope,
                                      param_scope, allow_udc, arg_cat);
            --peel_depth;
            if (r != kRankIncompat) return r;
            if (distinct_concrete_tids(arg_type, *param_expanded)) {
                return kRankIncompat;
            }
            return kRankConversion;
        }
    }
    // Different spellings, same type: resolve both names through their
    // scope and compare Declarations. Handles the ADL pattern where the
    // function param-type `Foo` and the caller's arg-type `ns::Foo`
    // refer to the same class.
    if ((a.kind == NodeKind::NameRef || a.kind == NodeKind::QualifiedName)
        && (p.kind == NodeKind::NameRef || p.kind == NodeKind::QualifiedName)) {
        // Augmented class-Decl resolver. The plain `resolve_class_decl`
        // (a) rejects QualifiedNames with a TemplateId component, and
        // (b) returns the first non-Type hit found by ordinary lookup
        // when an inner scope holds a same-named ctor / variable. Two
        // tiered fallbacks handle the CB-81 nested-class shape:
        //
        // (a) QualifiedName head includes a TemplateId
        //     (`outer<int>::iter`): `resolve_qname_member` walks the
        //     TemplateId's canonical instance and looks the leaf up
        //     inside it.
        // (b) NameRef whose ordinary lookup misses the Type
        //     (`iter` from inside `iter`'s own member body): walk
        //     the scope chain manually for Type / TypeAlias hits,
        //     honouring the [class.pre]/3 injected class name.
        const Declaration* da = resolve_class_decl(a, st, scope);
        const Declaration* dp = resolve_class_decl(p, st, param_scope ? param_scope : scope);
        // #1454 — the walk below answers by TEXT, from the CALLER's
        // scope. For a bare `Match` substituted out of
        // `optional<b_logic::Match>` (the argument node was written
        // inside `namespace b_logic`) it answers with whatever `Match`
        // is visible at the CALL SITE: nothing when the only `Match`es
        // live in namespaces, but `::Match` FOR BOTH SIDES the moment a
        // global `Match` exists — so `da == dp` fired and two unrelated
        // classes became ONE type at kRankExact. That is how an
        // already-materialised `commit<a_logic::Match>` swallowed every
        // `commit(b_logic::Match&)` call (the second instance was never
        // requested; silently, when the two layouts agree).
        //
        // The nodes' OWN pins are the resolver's answer, computed in the
        // scope where each name was WRITTEN, so they VETO the walk when
        // they name two different classes. Only a veto — the walk stays
        // in charge otherwise, because the pins legitimately differ for
        // ONE type (a forward declaration beside its definition;
        // reflection's `info`, the shape this arm was written for), and
        // an unpinned side (the CB-81 injected-class-name walk below)
        // vetoes nothing. Two disagreeing pins are therefore not enough
        // on their own: the veto also needs the registry-key speller to
        // PROVE two types (#1394's `provably_different_canonical_type`),
        // so a class reached through two Declarations of the SAME entity
        // keeps its historical kRankExact.
        const Declaration* pin_a = pinned_type_decl(a);
        const Declaration* pin_p = pinned_type_decl(p);
        const bool pins_veto =
            pin_a && pin_p && pin_a->ast_node && pin_p->ast_node
            && pin_a->ast_node != pin_p->ast_node
            && provably_different_canonical_type(a, p, st.target_info());
        // CB-81 fallback: when one side is a `QualifiedName` whose
        // path contains a `TemplateId` component
        // (`outer<int>::iter`), `resolve_class_decl` can't walk it
        // and returns null. `resolve_qname_member` handles the
        // TemplateId head's canonical-instance lookup and reaches
        // the nested-class Decl. Track whether the QualifiedName
        // side resolved via this fallback so we can pair it with
        // an injected-class-name NameRef on the other side without
        // affecting independent NameRef-vs-NameRef comparisons
        // (e.g. reflection's `info` shape where both sides
        // resolve via the normal `resolve_class_decl` path).
        bool da_via_qmember = false;
        bool dp_via_qmember = false;
        if (!da && a.kind == NodeKind::QualifiedName) {
            bool has_tid = false;
            for (const auto& c : a.children) {
                if (c && c->kind == NodeKind::TemplateId) {
                    has_tid = true; break;
                }
            }
            if (has_tid) {
                da = resolve_qname_member(a, st, scope);
                if (da) da_via_qmember = true;
            }
        }
        if (!dp && p.kind == NodeKind::QualifiedName) {
            bool has_tid = false;
            for (const auto& c : p.children) {
                if (c && c->kind == NodeKind::TemplateId) {
                    has_tid = true; break;
                }
            }
            if (has_tid) {
                dp = resolve_qname_member(p, st,
                    param_scope ? param_scope : scope);
                if (dp) dp_via_qmember = true;
            }
        }
        auto inject_lookup = [&](const Node& t,
                                  const Scope* s) -> const Declaration* {
            if (t.kind != NodeKind::NameRef || !s) return nullptr;
            const std::string_view nm = t.text;
            for (const Scope* sc = s; sc; sc = sc->parent) {
                if (sc->kind == ScopeKind::Class
                    && sc->owning_decl
                    && sc->owning_decl->name == nm
                    && sc->owning_decl->kind == DeclKind::Type) {
                    return sc->owning_decl;
                }
            }
            return nullptr;
        };
        // Only apply the injected-class-name NameRef fallback when
        // the OTHER side resolved specifically via the
        // TemplateId-aware `resolve_qname_member` path. CB-81.
        if (!da && a.kind == NodeKind::NameRef && dp_via_qmember) {
            da = inject_lookup(a, scope);
        }
        if (!dp && p.kind == NodeKind::NameRef && da_via_qmember) {
            dp = inject_lookup(p, param_scope ? param_scope : scope);
        }
        if (da && dp && da->ast_node && da->ast_node == dp->ast_node
            && !pins_veto) {                                    // #1454
            // Same canonical class type reached via different spellings
            // (one side is `QualifiedName ns::A`, the other `NameRef A`,
            // or one comes from `resolve_qname_member`'s injected
            // class-name path). When the original arg / param had the
            // same cv-qualifiers, this is an Exact match — the spelling
            // difference is purely a parse-shape artifact, not a type
            // difference. Only charge `kRankCvAdjust` when there's an
            // actual cv-difference between the original arg and param.
            // Without this distinction, `T(A&)` and `T(const A&)` both
            // ranked `kRankCvAdjust` for a `QualifiedName(ns, A)` arg
            // (both reached the `da == dp` path), tied at rank 10, and
            // the picker fell through partial ordering to pick first-
            // viable — making qualified-name calls silently route to
            // the wrong overload. CB-200.
            const bool arg_has_const =
                arg_type.kind == NodeKind::QualifiedType
                && arg_type.keyword_id == KeywordId::Const;
            const bool param_has_const =
                param_type.kind == NodeKind::QualifiedType
                && param_type.keyword_id == KeywordId::Const;
            if (arg_has_const == param_has_const) return kRankExact;
            return kRankCvAdjust;
        }
        // B5 — derived-to-base. Passing a `Derived` value where the
        // param expects `Base` (or any further-base) is a standard
        // conversion. Sub-ranks (private-base, multiple-base
        // ambiguity, virtual bases) are deferred — for our purposes
        // any reachable base is acceptable. The cv tick is
        // [over.ics.rank]/3.2.6 (#1442): `g(B&)` and `g(const B&)` are
        // both derived-to-base for a non-const `D`, and without it they
        // tie and declaration order picks.
        if (da && dp && is_derived_from(da, dp)) {
            return kRankConversion + cv_tick_for_referent(arg_type,
                                                           param_type);
        }
        // Derived-to-base where the BASE param type couldn't be
        // resolved: a constructor/destructor named like the class
        // (`~Base` once `Base` is polymorphic) shadows the injected
        // class-name in the param's lookup scope, so `dp` is null.
        // Fall back to matching the param's spelling against the arg
        // class's transitive base names. Narrow by construction —
        // only fires when `da` actually has a base so spelled, so an
        // unrelated `T == T` whose `dp` merely failed to resolve
        // (e.g. `std::meta::info`, no bases) is untouched. CB-167:
        // makes `D{} == D{}` dispatch the inherited `Base::operator==`
        // even when `Base` has a `virtual ~Base()`.
        if (da && !dp && p.kind == NodeKind::NameRef && !da->bases.empty()) {
            std::vector<const Declaration*> stack(da->bases.begin(),
                                                   da->bases.end());
            std::unordered_set<const Declaration*> seen;
            while (!stack.empty()) {
                const Declaration* b = stack.back();
                stack.pop_back();
                if (!b || !seen.insert(b).second) continue;
                if (b->name == p.text) {
                    return kRankConversion
                        + cv_tick_for_referent(arg_type, param_type);
                }
                for (Declaration* bb : b->bases) stack.push_back(bb);
            }
        }
    }
    // Injected class name: inside the primary's body the bare
    // `vector` in `vector& operator=(const vector& x)` denotes
    // `vector<T, Allocator>`. When `try_member_operator` picks
    // among the primary's operator= overloads against a concrete
    // arg `vector<int, allocator<int>>`, we'd compare TemplateId
    // (arg) vs NameRef (param) and miss. Treat the names as
    // matching when both resolve to the same class-template
    // primary. CB-40.
    if ((a.kind == NodeKind::TemplateId && p.kind == NodeKind::NameRef)
        || (a.kind == NodeKind::NameRef && p.kind == NodeKind::TemplateId)) {
        const Node& tid = (a.kind == NodeKind::TemplateId) ? a : p;
        const Node& nref = (a.kind == NodeKind::NameRef) ? a : p;
        if (!tid.children.empty() && tid.children[0]) {
            const Node& tid_head = *tid.children[0];
            if (tid_head.kind == NodeKind::NameRef
                || tid_head.kind == NodeKind::QualifiedName) {
                const Scope* tid_sc =
                    (&tid == &a) ? scope
                                  : (param_scope ? param_scope : scope);
                const Scope* nref_sc =
                    (&nref == &a) ? scope
                                   : (param_scope ? param_scope : scope);
                const Declaration* d_tid =
                    resolve_class_decl(tid_head, st, tid_sc);
                const Declaration* d_nref =
                    resolve_class_decl(nref, st, nref_sc);
                if (!d_nref && nref.resolved_decl
                    && (nref.resolved_decl->kind == DeclKind::Type
                        || nref.resolved_decl->kind == DeclKind::TypeAlias)) {
                    d_nref = nref.resolved_decl;
                }
                // Injected class name fallback: the bare `vector`
                // inside primary's body resolves to the enclosing
                // class itself. Walk up `nref_sc` looking for a
                // class scope whose owning_decl matches d_tid.
                // A template PARAMETER is never the injected class
                // name — `T` inside `template<class T> class C`
                // names T, not `C`. Without this guard the walk
                // below matched the enclosing class anyway (it only
                // asks "is some enclosing scope d_tid's class?",
                // never "does this name spell it?"), so a concrete
                // member `C& operator+=(T)` scored Exact against
                // ANY `C<X>` argument and out-ranked the member
                // template `operator+=(const C<X>&)` that actually
                // matches it. CB-107 / #108.
                if (!d_nref && d_tid && d_tid->ast_node) {
                    for (const Scope* s = nref_sc; s; s = s->parent) {
                        if (s->kind == ScopeKind::Class
                            && s->owning_decl
                            && s->owning_decl->name == nref.text
                            && s->owning_decl->ast_node
                                == d_tid->ast_node) {
                            d_nref = s->owning_decl;
                            break;
                        }
                    }
                }
                if (d_tid && d_nref && d_tid->ast_node
                    && d_tid->ast_node == d_nref->ast_node) {
                    const bool arg_has_const =
                        (arg_type.kind == NodeKind::QualifiedType
                         && arg_type.keyword_id == KeywordId::Const);
                    const bool param_has_const =
                        (param_type.kind == NodeKind::QualifiedType
                         && param_type.keyword_id == KeywordId::Const);
                    return arg_has_const == param_has_const
                            ? kRankExact : kRankCvAdjust;
                }
            }
        }
    }
    // TemplateId comparison: `ns::Cls<Args>` arg vs `Cls<Args>` param.
    // After param-side substitution the head spellings often differ
    // (qualified on the arg side, unqualified on the param side), but
    // both resolve to the same primary template Declaration and the
    // arg lists structurally match. Without this branch ADL'd templated
    // `operator==(const Cls<T>&, const Cls<T>&)` ranks Incompat against
    // its own deduction site.
    if (a.kind == NodeKind::TemplateId && p.kind == NodeKind::TemplateId
        && a.children.size() >= 2 && p.children.size() >= 2) {
        auto head_decl = [&](const Node& tid, const Scope* sc) -> const Declaration* {
            const Node& head = *tid.children[0];
            if (head.kind != NodeKind::NameRef
                && head.kind != NodeKind::QualifiedName) return nullptr;
            if (const Declaration* d = resolve_class_decl(head, st, sc)) {
                return d;
            }
            // #794 — `resolve_class_decl` is a NAME lookup from `sc`,
            // so a head whose spelling isn't visible unqualified at
            // that scope resolves to nothing even when the resolver
            // already pinned it. The canonical producer of such a head
            // is `infer_type`'s braced-init-list case (deduce.cpp): it
            // SYNTHESIZES `initializer_list<E>` with a bare NameRef
            // head and pins it to `std::initializer_list` precisely so
            // consumers don't have to see the name unqualified (#495).
            // Without this fallback the pin was dropped here, the
            // branch bailed, and `f({1,2,3})` against a
            // `std::initializer_list<T>` parameter ranked Incompat —
            // no instance, Placeholder at run time. Deduction itself
            // had already succeeded; only this identity check failed.
            // One-sided: fires only where the lookup found NOTHING, and
            // the arg-list comparison below still has to agree, so a
            // pin can never merge two different specialisations.
            const Declaration* pinned = head.resolved_decl;
            if (!pinned && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back()) {
                pinned = head.children.back()->resolved_decl;
            }
            if (pinned && (pinned->kind == DeclKind::Type
                           || pinned->kind == DeclKind::TypeAlias)) {
                return pinned;
            }
            return nullptr;
        };
        const Declaration* da = head_decl(a, scope);
        const Declaration* dp = head_decl(p, param_scope ? param_scope : scope);
        // Compare two TemplateArgLists allowing one side to be
        // shorter when the primary template has defaults for the
        // missing trailing positions. Substitute primary's
        // earlier params (`allocator<T>` → `allocator<int>` once
        // T=int is bound at position 0) so the filled-in defaults
        // are concrete before structural comparison. Without
        // this, `vector<int>` (user-side, allocator defaulted)
        // mismatches `vector<int, allocator<int>>` (substituted
        // param) and copy-assign / member-call dispatch rejects
        // every candidate whose param carries the fully-spelled
        // form. CB-40.
        //
        // This IS the "identity through default template arguments"
        // criterion #364 asks for (`string_view` →
        // `basic_string_view<char>` vs a parameter spelled
        // `basic_string_view<char, char_traits<char>>`), and every
        // one of its four conditions is load-bearing against SILENT
        // OVER-MERGE — dropping any of them makes two distinct types
        // compare equal and no existing test would notice:
        //   (a) both heads must resolve to the SAME primary, by
        //       pointer identity of the decl (`da->ast_node ==
        //       dp->ast_node` at the call site below), never by name;
        //   (b) the shorter list must be a PREFIX — positions are
        //       compared element-wise, not as a set;
        //   (c) each extra trailing argument must equal the
        //       primary's OWN default for that position AFTER
        //       substituting the earlier bindings, so `char_traits
        //       <CharT>` with CharT=char has to come out as
        //       `char_traits<char>` and a non-default trailing
        //       argument (`View<char, Other>`) can never match;
        //   (d) the comparison is structural (`types_equal`) and
        //       every step that cannot be answered structurally —
        //       no `template_decl_node`, no default at that
        //       position, a substitution that fails — returns
        //       false, i.e. "not identical", never "probably".
        // Behavioural canary for both directions:
        // tests/unit/tree_interp/template_default_arg_identity.in.
        auto args_equal_with_defaults = [&](const Node& la,
                                              const Node& lp,
                                              const Declaration* primary) -> bool {
            if (la.kind != NodeKind::TemplateArgList
                || lp.kind != NodeKind::TemplateArgList) return false;
            // Quick path — already equal structurally.
            if (types_equal(la, lp)) return true;
            const Node* tdecl = (primary && primary->template_decl_node)
                ? primary->template_decl_node : nullptr;
            const Node* params_list = nullptr;
            if (tdecl && tdecl->kind == NodeKind::TemplateDecl
                && !tdecl->children.empty()
                && tdecl->children[0]
                && tdecl->children[0]->kind == NodeKind::TemplateParamList) {
                params_list = tdecl->children[0].get();
            }
            if (!params_list) return false;
            // Build the longer-side mapping (primary param name →
            // bound arg) up to the position of the shorter side's
            // entries. For positions where the shorter side has
            // nothing, take primary's default and substitute via
            // the mapping built so far.
            const Node* longer = la.children.size() >= lp.children.size()
                ? &la : &lp;
            const Node* shorter = (longer == &la) ? &lp : &la;
            // `longer` must have at least as many args as primary
            // has params; otherwise no fill makes sense.
            if (longer->children.size() > params_list->children.size()) {
                return false;
            }
            // Build mapping from primary param names to longer's
            // args. Used both for default-fill and for the shorter-
            // side fill below.
            SubstitutionMap mapping;
            std::vector<NodePtr> storage;
            auto bind_param = [&](std::size_t i, const Node* bound) {
                if (i >= params_list->children.size()) return;
                const Node& pp = *params_list->children[i];
                if (pp.kind != NodeKind::TemplateTypeParam
                    && pp.kind != NodeKind::TemplateNonTypeParam) return;
                const std::string_view nm =
                    ast_helpers::template_param_name(pp);
                if (!nm.empty()) mapping[nm] = bound;
            };
            for (std::size_t i = 0; i < longer->children.size(); ++i) {
                bind_param(i, longer->children[i].get());
            }
            // Synthesise the shorter side's "as-if defaults
            // filled" args and compare position-by-position. Each
            // tail default gets substituted with the mapping so
            // `allocator<T>` becomes `allocator<int>` etc.
            const std::size_t cmp_n = longer->children.size();
            for (std::size_t i = 0; i < cmp_n; ++i) {
                const Node* short_arg = i < shorter->children.size()
                    ? shorter->children[i].get() : nullptr;
                const Node* long_arg = longer->children[i].get();
                if (!short_arg) {
                    // Pull primary's default at position i, then
                    // substitute via mapping.
                    if (i >= params_list->children.size()) return false;
                    const Node& pp = *params_list->children[i];
                    const Node* default_node =
                        ast_helpers::template_param_default(pp);
                    if (!default_node) return false;
                    SubstitutionResult sr =
                        substitute(*default_node, mapping, st.target_info());
                    if (!sr.ok || !sr.tree) return false;
                    if (!types_equal(*sr.tree, *long_arg)) {
                        storage.push_back(std::move(sr.tree));
                        return false;
                    }
                    storage.push_back(std::move(sr.tree));
                } else {
                    if (!types_equal(*short_arg, *long_arg)) return false;
                }
            }
            return true;
        };
        if (da && dp && da->ast_node && da->ast_node == dp->ast_node
            && a.children[1] && p.children[1]
            && args_equal_with_defaults(*a.children[1], *p.children[1], da)) {
            // Distinguish exact match from cv-adjust match: if the
            // OUTER types (before strip_const) agree on top-level
            // const-ness, this is an exact match. Otherwise charge
            // the cv-adjust tick so a `const T&` overload doesn't
            // tie with `T&` on a non-const lvalue arg.
            const bool arg_has_const =
                (arg_type.kind == NodeKind::QualifiedType
                 && arg_type.keyword_id == KeywordId::Const);
            const bool param_has_const =
                (param_type.kind == NodeKind::QualifiedType
                 && param_type.keyword_id == KeywordId::Const);
            return arg_has_const == param_has_const ? kRankExact
                                                     : kRankCvAdjust;
        }
    }
    // #1396 — derived-to-base where either side is a class-template
    // specialisation, the case the B5 arm above cannot reach (see
    // `derives_from_spelled_base`). Runs AFTER both TemplateId
    // identity arms so an exact / cv-adjust match is never downgraded
    // to a conversion, and only when at least one side is a TemplateId
    // — a plain NameRef-vs-NameRef pair is B5's, unchanged.
    // [dcl.init.ref]/5 is NOT re-stated here: the reference branch
    // below already rejects a const argument against a non-const
    // referent before it ever asks for this rank, which is precisely
    // what makes `g(const B<int>&)` the only viable candidate for a
    // `const D` once the conversion itself is modelled at all.
    if ((a.kind == NodeKind::TemplateId || p.kind == NodeKind::TemplateId)
        && (a.kind == NodeKind::TemplateId || a.kind == NodeKind::NameRef
            || a.kind == NodeKind::QualifiedName)
        && (p.kind == NodeKind::TemplateId || p.kind == NodeKind::NameRef
            || p.kind == NodeKind::QualifiedName)) {
        if (const Declaration* da = class_decl_of_type(a, st, scope)) {
            std::unordered_set<const Declaration*> seen;
            if (derives_from_spelled_base(da, p, st, 0, seen)) {
                // The same [over.ics.rank]/3.2.6 tick the non-template
                // B5 arm charges (#1442) — the template twin ties the
                // same way without it.
                return kRankConversion + cv_tick_for_referent(arg_type,
                                                               param_type);
            }
        }
    }
    if (a.kind == NodeKind::PointerType && p.kind == NodeKind::PointerType
        && !a.children.empty() && !p.children.empty()) {
        // `T* → void*` per [conv.ptr]/2 is a standard pointer
        // conversion. Ranks at Conversion with a dedicated sub-rank
        // worse than ordinary derived-to-base pointer conversions
        // but better than boolean conversion. Stripping const so a
        // `const T*` arg ranks the same against `void*` (only the
        // pointee identity matters for this sub-rank decision).
        const Node& a_pointee = strip_const(*a.children[0]);
        const Node& p_pointee = strip_const(*p.children[0]);
        if (is_void_builtin(p_pointee) && !is_void_builtin(a_pointee)) {
            // #885 — [conv.ptr]/2 converts "pointer to cv T" to
            // "pointer to cv void" with the SAME cv: the stripping above
            // is for the identity test only, and a `const S*` reaching
            // `void*` drops a qualifier, which no standard conversion
            // does ([conv.qual] only ADDS). Read as written; an alias
            // pointee answers 0 bits and keeps the conversion.
            if ((top_cv_quals(*a.children[0]) & ~top_cv_quals(*p.children[0]))
                != 0) {
                return kRankIncompat;
            }
            return kRankConversion + kSubConvPointerToVoid;
        }
        // Function-pointer compare: `R(*)(Args) [noexcept]` requires
        // signature-identical pointee; noexcept asymmetry is the only
        // [conv.fctptr] allowed conversion.
        if (a_pointee.kind == NodeKind::FunctionType
            && p_pointee.kind == NodeKind::FunctionType) {
            // Signature identity includes parameter adjustments.
            if (same_function_signature(a_pointee, p_pointee, st.target_info())) {
                if (a_pointee.is_noexcept == p_pointee.is_noexcept) {
                    return kRankExact;
                }
                // Allowed direction: noexcept arg → non-noexcept param.
                if (a_pointee.is_noexcept && !p_pointee.is_noexcept) {
                    return kRankCvAdjust + kSubCvFnPtrDropNoexcept;
                }
                // Reverse (non-noexcept → noexcept) is not a valid
                // standard conversion per [conv.fctptr]/1.
                return kRankIncompat;
            }
            return kRankIncompat;
        }
        // [conv.ptr]: object-pointer conversions are limited to
        // cv-qualification adjustment, derived→base, and T*→void*.
        // For BUILTIN pointees, a keyword/modifier mismatch is NOT
        // convertible — `int*` must not rank viable for `long*` by
        // recursing into an int→long numeric conversion (#335).
        // Class pointees keep the recursion (derived→base ranks
        // there); a void pointee falls through so T*→void* keeps
        // whatever handling the recursion has.
        {
            auto strip_cv = [](const Node* x) {
                while (x && x->kind == NodeKind::QualifiedType
                       && !x->children.empty()) {
                    x = x->children[0].get();
                }
                return x;
            };
            const Node* ab = strip_cv(a.children[0].get());
            const Node* pb = strip_cv(p.children[0].get());
            if (ab && pb
                && ab->kind == NodeKind::BuiltinType
                && pb->kind == NodeKind::BuiltinType
                && pb->keyword_id != KeywordId::Void
                && !(ab->keyword_id == pb->keyword_id
                      && builtin_identity_modifiers(ab->keyword_id,
                                                    ab->type_modifiers)
                             == builtin_identity_modifiers(
                                    pb->keyword_id, pb->type_modifiers))) {
                return kRankIncompat;
            }
        }
        // [conv.qual]: a qualification conversion may only ADD
        // cv-qualifiers to the pointee. `const int* → int*` drops
        // one, which is not a conversion at all — but the pointee
        // recursion lands on `conversion_rank`'s symmetric
        // strip_const branch and scores it `kRankCvAdjust`, making
        // the candidate viable and letting it beat correct
        // overloads (#337). Reject the const-removing direction;
        // only for concrete pointees, since a dependent pointee is
        // ranked before substitution.
        {
            const Node& a_pointee = *a.children[0];
            const Node& p_pointee = *p.children[0];
            if ((top_cv_quals(a_pointee) & ~top_cv_quals(p_pointee)) != 0
                && is_concrete_referent(a_pointee)
                && is_concrete_referent(p_pointee)) {
                return kRankIncompat;
            }
            // #2172 — the ADDING direction is a qualification
            // adjustment, Exact Match rank ([conv.qual],
            // [over.ics.scs]/3), for `volatile` as for `const`. The
            // recursion below reaches the symmetric `strip_const` arm,
            // which peels ONE `const` only, so `int* → volatile int*`
            // / `const volatile int*` fell to the lenient fallback and
            // tied with — or lost to — a boolean conversion (`k(&iv)`
            // picked `k(bool)`). One level only: the pointees must be
            // the same type once their OWN top-level cv is peeled
            // (`int*` → `const int**` keeps the recursion).
            if (is_concrete_referent(a_pointee)
                && is_concrete_referent(p_pointee)) {
                auto strip_top_cv = [](const Node& x) -> const Node& {
                    const Node* y = &x;
                    while (y->kind == NodeKind::QualifiedType
                           && !y->children.empty() && y->children[0]) {
                        y = y->children[0].get();
                    }
                    return *y;
                };
                const Node& au = strip_top_cv(a_pointee);
                const Node& pu = strip_top_cv(p_pointee);
                if ((types_equal_with_identity(au, pu, st.target_info()))
                    || same_pinned_type(au, pu)) {
                    // [over.ics.rank]/3.2.5: of two such adjustments
                    // the one adding a proper subset of the other's
                    // qualifiers is better — `int* → const int*` (or
                    // `volatile int*`) beats `const volatile int*`;
                    // adding one qualifier keeps the historical
                    // kRankCvAdjust exactly.
                    const unsigned added = top_cv_quals(p_pointee)
                                           & ~top_cv_quals(a_pointee);
                    if (added == 0) return kRankExact;
                    return added == (kCvConst | kCvVolatile)
                               ? kRankCvAdjust + 1 : kRankCvAdjust;
                }
            }
        }
        return conversion_rank(*a.children[0], *p.children[0],
                                st, scope, param_scope, allow_udc,
                                refbind::Category::Unknown);   // pointees
    }
    // Function-to-pointer decay: bare function arg `f` (typed as
    // `FunctionType`) matches a `PointerType<FunctionType>` param
    // per [conv.func]. Standard ranks this as Exact Match.
    if (a.kind == NodeKind::FunctionType
        && p.kind == NodeKind::PointerType
        && !p.children.empty()
        && p.children[0]->kind == NodeKind::FunctionType) {
        const Node& a_fn = a;
        const Node& p_fn = *p.children[0];
        if (same_function_signature(a_fn, p_fn, st.target_info())) {
            if (a_fn.is_noexcept == p_fn.is_noexcept) return kRankExact;
            if (a_fn.is_noexcept && !p_fn.is_noexcept) {
                return kRankCvAdjust + kSubCvFnPtrDropNoexcept;
            }
            return kRankIncompat;
        }
    }
    // Array-to-pointer decay: `T[N]` argument matches a `T*` param
    // via the lvalue transformation from [conv.array]. Standard
    // ranks this as Exact Match per [over.ics.scs].
    if (a.kind == NodeKind::ArrayType && p.kind == NodeKind::PointerType
        && !a.children.empty() && !p.children.empty()) {
        const Node& a_pointee = strip_const(*a.children[0]);
        const Node& p_pointee = strip_const(*p.children[0]);
        if (is_void_builtin(p_pointee) && !is_void_builtin(a_pointee)) {
            // #885 — the element's cv must survive, as above.
            if ((top_cv_quals(*a.children[0]) & ~top_cv_quals(*p.children[0]))
                != 0) {
                return kRankIncompat;
            }
            return kRankConversion + kSubConvPointerToVoid;
        }
        return conversion_rank(*a.children[0], *p.children[0],
                                st, scope, param_scope, allow_udc,
                                refbind::Category::Unknown);   // pointees
    }
    // ArrayType-vs-ArrayType same-extent comparison with element-cv
    // adjust. Reaches here under a reference-binding parent (`const T
    // (&)[N]` substituted vs `int[5]` arg lvalue): element types
    // differ only by a `const` on the param side. Recurse into element
    // types so the cv-adjust is charged uniformly with non-array
    // ref-binding (`const T&` from `T` lvalue). Both sides must have
    // the same extent (or one be incomplete) per [conv.qual]/3.
    if (a.kind == NodeKind::ArrayType && p.kind == NodeKind::ArrayType
        && !a.children.empty() && !p.children.empty()) {
        const bool a_has_size = a.children.size() >= 2;
        const bool p_has_size = p.children.size() >= 2;
        if (a_has_size && p_has_size) {
            const Node& a_sz = *a.children[1];
            const Node& p_sz = *p.children[1];
            if (a_sz.kind == NodeKind::IntegerLit
                && p_sz.kind == NodeKind::IntegerLit
                && a_sz.int_value != p_sz.int_value) {
                return kRankIncompat;
            }
        }
        return conversion_rank(*a.children[0], *p.children[0],
                                st, scope, param_scope, allow_udc,
                                refbind::Category::Unknown);   // pointees
    }
    // `nullptr` → `T*` / `T (C::*)` per [conv.ptr]/1 and [conv.mem]/1
    // is a standard conversion. `infer_type` synthesises the
    // `BuiltinType(Nullptr)` sentinel for NullPtrLit args; match
    // that here and rank at Conversion's best sub-band — null
    // pointer constants are intentionally cheap so `f(T*)` wins
    // over `f(int)` etc. on `f(nullptr)` calls.
    if (a.kind == NodeKind::BuiltinType
        && a.keyword_id == KeywordId::Nullptr
        && (p.kind == NodeKind::PointerType
             || p.kind == NodeKind::MemberPointerType)) {
        return kRankConversion + kSubConvSignPreserving;
    }
    // `T* → bool` and any-numeric → bool per [conv.bool]. Ranked as
    // the worst sub-band of Conversion — [over.ics.rank]/3.3
    // explicitly says a sequence ending in boolean conversion is
    // worse than one that doesn't.
    if (is_bool_builtin(p)
        && (a.kind == NodeKind::PointerType
             || a.kind == NodeKind::MemberPointerType
             || (is_numeric_builtin(a) && !is_bool_builtin(a)))) {
        return kRankConversion + kSubConvBoolean;
    }
    if (p.kind == NodeKind::ReferenceType && !p.children.empty()) {
        // Reference binding: [dcl.init.ref]/5 is ONE predicate,
        // `refbind::ref_binding` (semantics/ref_binding.h), and this arm
        // only maps its verdict onto the rank ladder:
        //   * Direct / ViaTemporary — the referent conversion's rank;
        //   * NotViable — rejected (refbind S3: no forbidden binding
        //     stays viable at a finite penalty any more);
        //   * Unknown — the historical answer, verbatim (where the old
        //     rule distrusted the binding, `kSubRefBindInvalid` on it).
        // The arg type is passed UN-stripped: top-level const on the
        // argument is meaningful when binding a reference.
        const refbind::Result bound = refbind::ref_binding(
            arg_type, top_cv_quals(arg_type),
            arg_cat, p, st, scope, param_scope, allow_udc);
        switch (bound.verdict) {
        case refbind::Verdict::Direct:
        case refbind::Verdict::ViaTemporary:
        case refbind::Verdict::Unknown:
            return bound.rank;
        case refbind::Verdict::NotViable:
            break;
        }
        return kRankIncompat;
    }
    // Peel a single ReferenceType wrapper off the arg side too. With M4
    // structured-binding reference semantics, a `auto& [a, b] = arr;`
    // binding's `a` carries `ReferenceType(T)`; matching it against a
    // by-value param `f(T)` requires the implicit lvalue-to-rvalue
    // adjustment that this peel models. Mirrors the param-side peel
    // above; cv-tracking sub-ranks are deferred.
    if (a.kind == NodeKind::ReferenceType && !a.children.empty()) {
        // `param_type` is not a reference here (the arm above
        // returned): the category no longer decides anything.
        return conversion_rank(*a.children[0], param_type,
                                st, scope, param_scope, allow_udc,
                                refbind::Category::Unknown);
    }
    // H6 (#2123 #1739) — an argument of UNSCOPED enumeration type
    // against a non-enumeration parameter: [conv.prom]/3-4 + [conv.integral]
    // / [conv.fpint] / [conv.bool]. The enum converts exactly as its
    // underlying type does, with the identity step read as a PROMOTION:
    //  * no fixed underlying type — `enum_promotion_type` answers the
    //    first of int / unsigned / long holding every value of the
    //    range, which IS the [conv.prom]/3 promoted type (not the
    //    storage type, #2314): to it a promotion, to any other
    //    arithmetic type what that type's own conversion is;
    //  * a fixed underlying type U (/4) — to U a promotion, to U's own
    //    promoted type (`unsigned char` → `int`) a promotion one tick
    //    worse ([over.ics.rank]/4.2: the conversion to U is better),
    //    otherwise U's conversion.
    // Before this no arm read an enum argument at an arithmetic
    // parameter at all: `F(c)` with `F(int)` / `F(...)` took the
    // ellipsis, and `f(UC)` with `f(int)` / `f(long)` had no viable
    // candidate. A SCOPED enum has no implicit conversion ([conv.prom]
    // names unscoped ones only) and keeps the arms below. Only a
    // STANDARD conversion of U is taken (the user-defined leg stays the
    // enum's own, below), and an enum whose values do not fold has no
    // answer (no guessed `int`). The enum is read through cv and
    // aliases by the same reader the operator candidates use.
    if (const Declaration* ed = enum_decl_of_type_node(&a, false, st, scope);
        ed && ed->ast_node && ed->ast_node->kind == NodeKind::EnumDecl
        && ed->ast_node->keyword_id != KeywordId::Class
        && ed->ast_node->keyword_id != KeywordId::Struct
        && !enum_decl_of_type_node(&p, false, st,
                                   param_scope ? param_scope : scope)) {
        NodePtr storage;
        const Node* u = semantics::enum_promotion_type(*ed->ast_node, storage, st.target_info());
        if (u) {
            const bool fixed =
                ast_helpers::enum_decl_parts(*ed->ast_node).base != nullptr;
            const Scope* u_scope = ed->owning_scope ? ed->owning_scope : scope;
            const int r = conversion_rank(*u, param_type, st, u_scope,
                                          param_scope, /*allow_udc=*/false,
                                          refbind::Category::Unknown);
            if (r != kRankIncompat && r < kRankUserConversion) {
                if (r < kRankPromotion) return kRankPromotion;
                if (r < kRankConversion) {
                    return fixed ? kRankPromotion + 1 : r;
                }
                return r;
            }
        }
    }
    if (is_numeric_builtin(a) && is_numeric_builtin(p)) {
        if (is_integral_promotion(a, p, st.target_info()) || is_floating_promotion(a, p)) {
            return kRankPromotion;
        }
        // Sub-rank within `kRankConversion`:
        //  * integer ↔ integer where signedness is preserved →
        //    `kSubConvSignPreserving` (the "best" sub-band).
        //  * integer ↔ integer where signedness changes →
        //    `kSubConvSignChanging` — one tick worse, breaking
        //    ties against the sign-preserving alternative
        //    ([conv.rank] preserved-sign rule).
        //  * crossing the int↔float family → `kSubConvCrossFamily`,
        //    the worst sub-band — preferred only as a last resort
        //    over a UDC.
        const bool a_int = is_integer_builtin(a);
        const bool p_int = is_integer_builtin(p);
        if (a_int && p_int) {
            const bool a_unsigned = is_unsigned_int(a, st.target_info());
            const bool p_unsigned = is_unsigned_int(p, st.target_info());
            const int sub = (a_unsigned == p_unsigned)
                ? kSubConvSignPreserving
                : kSubConvSignChanging;
            return kRankConversion + sub;
        }
        return kRankConversion + kSubConvCrossFamily;
    }
    // User-defined conversion. Suppressed when we're already inside
    // a UDC computation (no chains of user conversions allowed —
    // standard conversion + UDC + standard conversion is fine, but
    // UDC + UDC is not).
    if (allow_udc) {
        if (arg_cat != refbind::Category::Unknown) {
            const Declaration* from = refbind::class_of(a, st, scope);
            const Declaration* to = refbind::class_of(p, st,
                param_scope ? param_scope : scope);
            return user_conversion_exists(a, from, p, to, st, scope,
                arg_cat == refbind::Category::LValue,
                (top_cv_quals(arg_type) & kCvConst) != 0, false, false,
                nullptr, /*ranking=*/true) ? kRankUserConversion : kRankIncompat;
        }
        int udc = user_defined_conversion(a, p, st, scope);
        // Retry from the PARAMETER's own scope. A parameter typed with
        // a class nested in the candidate's class (`const_iterator`
        // inside `forward_list<T>`) is spelled there, not at the call
        // site, so the call-site lookup above cannot see it and the
        // converting constructor is missed. Concrete candidates reach
        // this with the two scopes already coinciding; template
        // candidates do not. #516.
        if (udc == kRankIncompat && param_scope && param_scope != scope) {
            udc = user_defined_conversion(a, p, st, param_scope);
        }
        if (udc != kRankIncompat) return udc;
    }
    return kRankIncompat;
}

// Sum the per-position conversion ranks for an arg sequence against
// a candidate's declared params. Returns kRankIncompat if any
// position is incompatible; otherwise the sum. Un-inferable arg
// positions contribute 0 (and don't disqualify).
// `pre_arg_types` (#638): per-CALL-SITE cache of the args' inferred
// types, computed once by pick_best and shared across every candidate
// of that call. Without it this function re-ran infer_type (a deep
// AST copy per arg) for EACH candidate — N call sites against an
// N-strong overload set paid N² infer_type walks PER RESOLVE ROUND,
// the measured ~x²·⁰ frontend blowup on large overload sets. A null
// entry in the cache means "uninferable" and keeps the historical
// kRankIncompat rejection for concrete candidates.
// w73 — defined with the [over.over] selector below.
int rank_function_set_argument(const Node& arg, const Node& param_type,
                               SymbolTable& st, const Scope* param_scope,
                               const Scope* call_scope);

// A braced argument has no type of its own ([over.ics.list]). Rank it
// against the destination, keeping post-selection errors separate from
// conversion viability. Unknown candidates must not disappear from a set.
struct ListConversion {
    int rank = kRankIncompat;
    bool known = true;
    const char* error = nullptr;
};
std::vector<const Declaration*> member_call_candidates(
    const std::vector<Declaration*>& hit_set, bool is_dtor_call);
const Node* list_type_core(const Node* t, SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry);
const Node* initializer_list_element(const Node& type, SymbolTable& st,
                                    const Scope* scope,
                                    const InstanceRegistry* registry);
ListConversion copy_class_conversion(const Node& arg, const Node& target,
    SymbolTable& st, const Scope* scope, const Scope* target_scope,
    const InstanceRegistry* registry);

std::vector<const Declaration*> class_constructor_candidates(const Declaration& cls) {
    std::vector<Declaration*> raw;
    for (const auto& bucket : cls.introduced_scope->by_name) {
        for (Declaration* d : bucket.second) {
            if (d && d->ast_node && semantics::is_ctor_node(*d->ast_node))
                raw.push_back(d);
        }
    }
    // A generated member-template specialisation is not an additional
    // overload. Use the ordinary member-call set's #1231 normalization,
    // so earlier constructor calls cannot change this call's candidates.
    return member_call_candidates(raw, /*is_dtor_call=*/false);
}

ListConversion list_conversion(const Node& list, const Node& target,
                               SymbolTable& st, const Scope* scope,
                               const Scope* target_scope,
                               const InstanceRegistry* registry);

// Every candidate at one braced-argument position uses this scale:
// standard conversions precede user-defined conversions, then ellipsis.
// Within either conversion category, initializer_list wins before rank.
int list_argument_rank(int rank, bool initializer_list) {
    if (rank == kRankEllipsis) return 400;
    return (rank >= kRankUserConversion ? 200 : 0)
        + (initializer_list ? 0 : 100)
        + (rank >= kRankUserConversion ? rank - kRankUserConversion : rank);
}

// #1523 — is the argument `arg` (whose type `infer_type` answered as
// `inferred`) an lvalue? The shape rule, plus the one shape it cannot
// judge: a CALL no pin names yet. A member call on a class-template
// instance (`v.front()` with `vector<S> v`) is picked by the LOWERER, so
// here it carries no pin and the shape rule answers "prvalue"; then
// `a = v.front()` / `back()` / `at(0)` bound the MOVE assignment and
// emptied the live element. `infer_type` already answered the call's
// DECLARED return type (`reference`, `using reference = value_type&;`),
// and `return_type_category` reads it through the alias.
bool arg_is_lvalue(const Node& arg, const Node* inferred) {
    if (value_category::is_lvalue_expr_shape(arg)) return true;
    const Node* x = &arg;
    while (x->kind == NodeKind::ParenExpr && !x->children.empty()
           && x->children[0]) {
        x = x->children[0].get();
    }
    if (x->kind != NodeKind::CallExpr || !inferred) return false;
    // Only a call NOTHING pins: where the shape rule had the callee's
    // declaration it already read the declared return type, and its
    // answer (a `decltype((S{}.m))` xvalue, say) is better than the
    // inferred type's.
    if (x->resolved_decl) return false;
    if (!x->children.empty() && x->children[0]) {
        const Node& callee = *x->children[0];
        if (callee.resolved_decl) return false;
        if (callee.kind == NodeKind::MemberAccess
            && callee.children.size() == 2 && callee.children[1]
            && callee.children[1]->resolved_decl) {
            return false;
        }
    }
    return value_category::return_type_category(inferred)
        == value_category::OpCallCategory::LValue;
}

// refbind S2 — the argument EXPRESSION's value category as far as it
// is PROVABLE, for `conversion_rank`'s reference arm: `LValue` by
// `arg_is_lvalue`; an rvalue only on a proof — `is_rvalue_expr_shape_
// proven` (literals, enumerators, `this`, a pinned call / cast to `T&&`
// or to a provable non-reference, a user-defined operator whose return
// type says so) plus two built-in shapes it does not read: the
// built-in address-of (`&i`, a pointer prvalue — a user-defined
// `operator&` answers through `operator_call_result_category` first,
// and the inferred type must be a pointer), and a functional cast /
// braced temporary of a class (`P{}`, `P()`: a CallExpr whose callee
// names a TYPE that is provably not a reference). Everything else is
// `Unknown` — "not known to be an lvalue", which the ranker reads as
// it always read `false`.
refbind::Category proven_rvalue_category(const Node& arg,
                                         const Node* inferred) {
    using value_category::OpCallCategory;
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    switch (value_category::operator_call_result_category(*e)) {
    case OpCallCategory::XValue: return refbind::Category::XValue;
    case OpCallCategory::PRValue: return refbind::Category::PRValue;
    case OpCallCategory::LValue: return refbind::Category::Unknown;
    case OpCallCategory::Builtin: break;
    }
    if (value_category::is_rvalue_expr_shape_proven(*e)) {
        // An xvalue is a call or cast to `T&&`; every other proven
        // rvalue shape is a prvalue.
        const Node* t = nullptr;
        if (e->kind == NodeKind::CallExpr) {
            const Declaration* d = e->resolved_decl;
            if (!d && !e->children.empty() && e->children[0]) {
                d = e->children[0]->resolved_decl;
            }
            if (d && d->kind == DeclKind::Function && d->ast_node) {
                t = value_category::decl_return_slot(*d);
            }
        } else if ((e->kind == NodeKind::NamedCast
                    || e->kind == NodeKind::CastExpr)
                   && !e->children.empty()) {
            t = e->children[0].get();
        }
        return t && value_category::return_type_category(t)
                        == OpCallCategory::XValue
            ? refbind::Category::XValue
            : refbind::Category::PRValue;
    }
    if (e->kind == NodeKind::UnaryOp && e->punct_id == PunctuatorId::Amp
        && e->children.size() == 1 && inferred
        && inferred->kind == NodeKind::PointerType) {
        return refbind::Category::PRValue;
    }
    // The call node may carry the class (or the picked constructor) as
    // its pin; a FUNCTION pin that is not a constructor is a real call,
    // answered above.
    const Declaration* call_pin = e->resolved_decl;
    if (e->kind == NodeKind::CallExpr
        && (!call_pin || call_pin->kind == DeclKind::Type
            || (call_pin->kind == DeclKind::Function && call_pin->ast_node
                && semantics::is_ctor_node(*call_pin->ast_node)))
        && e->children.size() == 2 && e->children[0]
        && (e->children[0]->kind == NodeKind::NameRef
            || e->children[0]->kind == NodeKind::QualifiedName)
        && e->children[1]
        && (e->children[1]->kind == NodeKind::InitList
            || e->children[1]->kind == NodeKind::ArgList)) {
        const Node& callee = *e->children[0];
        const Declaration* d = callee.resolved_decl;
        if (!d && callee.kind == NodeKind::QualifiedName
            && !callee.children.empty() && callee.children.back()) {
            d = callee.children.back()->resolved_decl;
        }
        if (d && d->kind == DeclKind::Type && !d->is_dependent && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl
            && value_category::type_provably_non_reference(&callee)) {
            return refbind::Category::PRValue;
        }
    }
    return refbind::Category::Unknown;
}

refbind::Category arg_category(const Node& arg, const Node* inferred,
                               SymbolTable& st, const Scope* scope,
                               int depth = 0);

// refbind S3 review — the category of a built-in member access `E.m` or
// subscript `E.arr[i]`, which `is_lvalue_expr_shape` reads as an lvalue
// whatever `E` is. [expr.ref]/6.2: `E.m` for a non-static data member
// of non-reference type is an lvalue when `E` is an lvalue and an XVALUE
// otherwise (a prvalue `E` is materialised, [class.temporary]/2.6); a
// member of reference type and a static member are lvalues ([expr.ref]
// /6.1, /6.2's static case); `E->m` is an lvalue. [expr.sub]/2: an
// array subscript follows the array operand's category (a pointer
// operand: an lvalue). `answered` is false when `e` is not such a shape
// (the caller keeps the general answer). Unknown whenever the object's
// category or the member's declaration cannot be read — never an lvalue
// verdict on an object not proven to be one, which `ref_binding` would
// turn into a hard `LvalueToRref` refusal (`g(A{}.m)` with `g(M&&)` ran
// a `g(char*)` sibling on an `M`).
refbind::Category member_access_category(const Node& e, SymbolTable& st,
                                         const Scope* scope, int depth,
                                         bool& answered) {
    using refbind::Category;
    answered = false;
    if (value_category::operator_call_result_category(e)
        != value_category::OpCallCategory::Builtin) {
        return Category::Unknown;   // a user-defined operator: not ours
    }
    auto peel = [](const Node* x) {
        while (x && x->kind == NodeKind::ParenExpr && !x->children.empty()) {
            x = x->children[0].get();
        }
        return x;
    };
    if (e.kind == NodeKind::MemberAccess) {
        if (e.punct_id != PunctuatorId::Dot || e.is_destructor_name
            || e.children.size() != 2 || !e.children[0] || !e.children[1]) {
            return Category::Unknown;   // `->` etc.: the shape rule's
        }
        answered = true;
        const Node& obj = *e.children[0];
        // A call object (`v.front().m`) needs its inferred type: an
        // unpinned call's category is read off its declared return type.
        NodePtr obj_t;
        if (peel(&obj) && peel(&obj)->kind == NodeKind::CallExpr) {
            obj_t = infer_operand_type(obj, st, scope);
        }
        const Category oc =
            arg_category(obj, obj_t.get(), st, scope, depth + 1);
        if (oc == Category::LValue) return Category::LValue;
        const Node& mem = *e.children[1];
        const Declaration* d = mem.resolved_decl;
        if (!d && mem.kind == NodeKind::NameRef && !mem.text.empty()) {
            NodePtr ot = infer_operand_type(obj, st, scope);
            const Declaration* cls =
                ot ? refbind::class_of(*ot, st, scope) : nullptr;
            if (cls && cls->introduced_scope) {
                if (const auto* hit = cls->introduced_scope->find_direct(mem.text);
                    hit && hit->size() == 1) {
                    d = hit->front();
                }
            }
        }
        if (!d) return Category::Unknown;
        if (d->kind != DeclKind::Variable) {
            answered = false;   // a member function: not a data member
            return Category::Unknown;
        }
        if (d->is_static_member) return Category::LValue;
        const Node* decl = d->ast_node;
        const Node* t = decl && !decl->children.empty()
            ? decl->children[0].get() : nullptr;
        if (!t || !decl || (decl->kind != NodeKind::FieldDecl
                            && decl->kind != NodeKind::BitFieldDecl
                            && decl->kind != NodeKind::VarDecl)) {
            return Category::Unknown;
        }
        if (value_category::is_lvalue_ref_type(t)) return Category::LValue;
        {
            const Node* r = t;
            while (r && r->kind == NodeKind::QualifiedType
                   && !r->children.empty()) {
                r = r->children[0].get();
            }
            if (r && r->kind == NodeKind::ReferenceType) {
                return Category::LValue;   // `T&&` member: /6.1 too
            }
        }
        if (!value_category::type_provably_non_reference(t)
            && t->kind != NodeKind::ArrayType) {
            return Category::Unknown;   // an alias may name a reference
        }
        if (oc == Category::XValue || oc == Category::PRValue) {
            return Category::XValue;
        }
        return Category::Unknown;
    }
    if (e.kind == NodeKind::SubscriptExpr) {
        if (e.children.empty() || !e.children[0]) return Category::Unknown;
        const Node* base = peel(e.children[0].get());
        if (!base || (base->kind != NodeKind::MemberAccess
                      && base->kind != NodeKind::SubscriptExpr)) {
            return Category::Unknown;   // a named array / a pointer: lvalue
        }
        answered = true;
        const Category bc = arg_category(*base, nullptr, st, scope, depth + 1);
        if (bc == Category::LValue) return Category::LValue;
        NodePtr bt = infer_operand_type(*base, st, scope);
        const Node* b = bt.get();
        if (b && b->kind == NodeKind::ReferenceType && !b->children.empty()) {
            b = b->children[0].get();
        }
        while (b && b->kind == NodeKind::QualifiedType && !b->children.empty()) {
            b = b->children[0].get();
        }
        if (b && b->kind == NodeKind::PointerType) return Category::LValue;
        if (b && b->kind == NodeKind::ArrayType
            && (bc == Category::XValue || bc == Category::PRValue)) {
            return Category::XValue;
        }
        return Category::Unknown;
    }
    return Category::Unknown;
}

refbind::Category arg_category(const Node& arg, const Node* inferred,
                               SymbolTable& st, const Scope* scope,
                               int depth) {
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    if (depth < 16
        && (e->kind == NodeKind::MemberAccess
            || e->kind == NodeKind::SubscriptExpr)) {
        bool answered = false;
        const refbind::Category c =
            member_access_category(*e, st, scope, depth, answered);
        if (answered) return c;
    }
    if (arg_is_lvalue(arg, inferred)) return refbind::Category::LValue;
    return proven_rvalue_category(arg, inferred);
}

int rank_args_vec(const Declaration& cand,
                   const std::vector<const Node*>& args,
                   SymbolTable& st,
                   const Scope* scope,
                   std::vector<int>* out_ranks = nullptr,
                   const std::vector<NodePtr>* pre_arg_types = nullptr,
                   const InstanceRegistry* registry = nullptr,
                   bool* undecided = nullptr) {
    int total = 0;
    // Param types are spelled in the candidate's owning_scope. That's
    // the right scope to resolve them through for the cross-scope
    // name-equivalence check inside conversion_rank.
    const Scope* param_scope = cand.owning_scope;
    // Positions at or past the last declared param are matched by a
    // trailing `...`, if the candidate has one. They convert at
    // `kRankEllipsis` and are never type-checked ([expr.call]/12 only
    // applies default argument promotions).
    const bool c_ellipsis = decl_has_c_ellipsis(cand);
    const int fixed_params = param_count(cand);
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (c_ellipsis && fixed_params >= 0
            && i >= static_cast<std::size_t>(fixed_params)) {
            const int rank = args[i]->kind == NodeKind::InitList
                ? list_argument_rank(kRankEllipsis, false) : kRankEllipsis;
            if (out_ranks) out_ranks->push_back(rank);
            total += rank;
            continue;
        }
        // w73 — an overload-set argument at a function-pointer
        // parameter converts by [over.over], not by its (absent) type.
        if (const Node* pt = param_type_at(cand, static_cast<int>(i))) {
            const int set_rank =
                rank_function_set_argument(*args[i], *pt, st,
                                           param_scope ? param_scope : scope,
                                           scope);
            if (set_rank == kRankIncompat) return kRankIncompat;
            if (set_rank == kRankExact) {
                if (out_ranks) out_ranks->push_back(kRankExact);
                continue;
            }
        }
        if (args[i]->kind == NodeKind::InitList) {
            const Node* pt = param_type_at(cand, static_cast<int>(i));
            if (!pt) return kRankIncompat;
            const ListConversion seq = list_conversion(*args[i], *pt, st,
                scope, param_scope, registry);
            if (!seq.known && undecided) *undecided = true;
            if (!seq.known || seq.rank == kRankIncompat) return kRankIncompat;
            const bool il = initializer_list_element(*pt, st, param_scope, registry);
            const int r = list_argument_rank(seq.rank, il);
            if (out_ranks) out_ranks->push_back(r);
            total += r;
            continue;
        }
        NodePtr inferred_local;
        const Node* inferred_view = nullptr;
        if (pre_arg_types && i < pre_arg_types->size()) {
            inferred_view = (*pre_arg_types)[i].get();
        } else {
            inferred_local = infer_operand_type(*args[i], st, scope);
            inferred_view = inferred_local.get();
        }
        if (!inferred_view) {
            // Arg's type can't be inferred — overwhelmingly because
            // it references a still-dependent template parameter
            // during primary-template-body resolution. A *concrete*
            // candidate (this function ranks only concretes; templates
            // route through `rank_template_candidate`) with concrete
            // param types cannot legally match an unknown-typed arg,
            // so reject the candidate. Without this rejection the
            // primary-walk would silently pick whichever concrete
            // ranked best by the remaining args, and the substitute
            // step would carry the wrong `resolved_decl` into the
            // instance — see e.g. `array<T,N>::operator==`'s inner
            // `x[i] == y[i]` resolving to `exception_ptr`'s defaulted
            // `operator==` because that's a concrete candidate with
            // no work to do when both args have unknown type. CB-30.
            return kRankIncompat;
        }
        const Node* param_type = param_type_at(cand, static_cast<int>(i));
        if (!param_type) return kRankIncompat;
        // [temp.deduct.call]/2 — an array-reference parameter
        // suppresses the string literal's array-to-pointer decay. This
        // also keeps an already-materialised `f<char, 6>` instance
        // from swallowing a `f("abc")` call: ranked as `const char*`
        // the decayed arg looks compatible with EVERY extent, so the
        // first instance would win every later call site. #353.
        if (NodePtr undecayed =
                undecayed_string_literal_arg(*args[i], *param_type)) {
            inferred_local = std::move(undecayed);
            inferred_view = inferred_local.get();
        }
        const refbind::Category cat = arg_category(*args[i], inferred_view, st, scope);
        const Node* rank_arg = inferred_view;
        const Node* rank_param = param_type;
        by_value_param_views(rank_arg, rank_param);   // #1818
        int r = conversion_rank(*rank_arg, *rank_param, st, scope,
                                  param_scope,
                                  /*allow_udc=*/true, cat);
        if (r == kRankIncompat) return kRankIncompat;
        if (out_ranks) out_ranks->push_back(r);
        total += r;
    }
    return total;
}

// Result of overload picking. Exactly one of `concrete` / `template_decl`
// is set on success; both null means no winner. Template wins carry the
// deduced SubstitutionMap and lifetime storage so the caller can
// materialise the instance via `instantiate_on_demand`.
//
// This split contract is the slice-C3 design: the picker analyses
// candidates and produces a verdict, but does not mutate the symbol
// table. Materialisation is the caller's responsibility — keeps
// pick_best pure and side-effect-free.
struct PickResult {
    const Declaration* concrete = nullptr;
    const Declaration* template_decl = nullptr;
    SubstitutionMap template_mapping;
    SubstitutionPackMap template_pack_mapping;
    std::vector<NodePtr> mapping_storage;
};

// #1394 — what a caller needs to tell "this call has no viable
// candidate" from "this call was not decidable here". `pick_best`
// answers only with a winner, and a null winner conflates four very
// different things: nothing matched the ARITY (that shape keeps its
// own #294-family diagnostic), an argument had no readable type (the
// ranker had nothing to rank — silence), every candidate ranked
// `kRankIncompat` (the real verdict), and an ambiguity (already
// reported by `validate_ambiguous_calls`). The probe carries the two
// facts the pin site cannot recompute for free: how many candidates
// passed the arity gate, and the per-argument inferred types the
// ranker actually read.
struct PickProbe {
    bool undecided = false;
    int arity_matches = 0;   // candidates that passed the arity gate
    int viable = 0;          // candidates the ranker did NOT refuse
    int braced_non_deduced = 0; // proved missing bindings, not ranker gaps
    // #2043 r2 — the pick returned "no unique best" because two maximal
    // candidates' conversion vectors cross ([over.match.best]/2).
    bool ambiguous = false;
    bool reference_ambiguity = false; // proven in identity-reference comparison
    bool namespace_ambiguity = false; // tied candidates denote distinct namespace entities
    std::vector<NodePtr> arg_types;
};

// #847 — "does this explicit template argument unambiguously name a
// TYPE?" Used below to keep a type argument out of a NON-TYPE
// parameter slot (`get<E1>` must not bind `E1` to
// `template<size_t I>`).
//
// Deliberately ONE-SIDED: a name we cannot classify (still dependent,
// not yet resolved, an unresolved qualified path) answers false and
// the candidate stays viable exactly as it did before. Only a pin we
// can prove — a type-only syntactic shape, or a `resolved_decl` that
// really is a class / enum / alias / type template-parameter —
// rejects.
bool decl_is_type_like(const Declaration* d) {
    if (!d) return false;
    if (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias) {
        return true;
    }
    // A template parameter is a type only when its own declaration is
    // a `TemplateTypeParam`; `TemplateParam` covers NTTPs too, and an
    // NTTP name IS a legal non-type argument.
    return d->kind == DeclKind::TemplateParam && d->ast_node
        && d->ast_node->kind == NodeKind::TemplateTypeParam;
}

bool explicit_arg_names_type(const Node& arg) {
    switch (arg.kind) {
        // Type-only syntax: nothing spelled this way is a value.
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::MemberPointerType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
        case NodeKind::QualifiedType:
        case NodeKind::FunctionType:
        case NodeKind::DecltypeExpr:
        case NodeKind::ConstrainedAutoType:
            return true;
        case NodeKind::NameRef:
            return decl_is_type_like(arg.resolved_decl);
        case NodeKind::QualifiedName: {
            if (arg.resolved_decl) return decl_is_type_like(arg.resolved_decl);
            // The pin often lands on the trailing segment instead of
            // the QualifiedName node itself.
            for (std::size_t i = arg.children.size(); i > 0; --i) {
                const Node* seg = arg.children[i - 1].get();
                if (seg) return decl_is_type_like(seg->resolved_decl);
            }
            return false;
        }
        case NodeKind::TemplateId: {
            // A class / alias template specialisation is a type; a
            // FUNCTION template-id (`&f<int>`) is a value, and its
            // head pins to a Function declaration.
            if (arg.children.empty() || !arg.children[0]) return false;
            return decl_is_type_like(arg.children[0]->resolved_decl);
        }
        default:
            return false;
    }
}

// Rank a template candidate against an arg vector via deduce + synth
// + standard rank ladder.
//
// On success returns a non-incompat rank and populates `out_mapping`
// (with backing storage in `out_storage`). On deduction failure or
// any post-substitution param-incompat returns kRankIncompat and the
// out-params are unspecified.
//
// The synth-and-rank approach: after deduction, for each param we
// substitute(param_type, mapping) → hypothetical concrete param-type,
// then call `conversion_rank` against the inferred arg-type. The
// hypothetical concrete signature lives only on the stack — we never
// register it in the symbol table.
// #742: unfold an alias-template id ONE step — `enable_if_t<X, int>`
// → the alias body `typename enable_if<X, int>::type` with the alias's
// own parameters bound positionally (defaults fill the tail). The
// registry-level reducer (`try_reduce_alias_template_id`) is the
// wrong tool here: it reduces all the way to the member's TYPE and
// returns null whenever the underlying class instance is not yet
// materialised — which at overload-ranking time is always. Null when
// the head is not an alias template or the arguments do not bind.
NodePtr unfold_alias_template_once(const Node& tid, SymbolTable& st,
                                   const Scope* scope) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d) {
        LookupRequest req;
        if (head.kind == NodeKind::NameRef) {
            req.path = {head.text};
        } else if (head.kind == NodeKind::QualifiedName) {
            for (const auto& c : head.children) {
                if (!c || c->kind != NodeKind::NameRef) return nullptr;
                req.path.push_back(c->text);
            }
        } else {
            return nullptr;
        }
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::TypeOnly;
        LookupResult res = lookup(st, req);
        for (const Declaration* c : res.candidates) {
            if (c && c->is_template && c->template_decl_node
                && (c->kind == DeclKind::Type
                    || c->kind == DeclKind::TypeAlias)) {
                const Node* w = template_wrapped_decl(*c->template_decl_node);
                if (w && w->kind == NodeKind::UsingAliasDecl) {
                    d = c;
                    break;
                }
            }
        }
    }
    // An alias template registers as `DeclKind::Type` (scope_builder
    // files typedef / using-alias under Type); the wrapped-node shape
    // below is the real discriminator.
    if (!d || (d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias)
        || !d->is_template || !d->template_decl_node) {
        return nullptr;
    }
    const Node& tdecl = *d->template_decl_node;
    const Node* wrapped = template_wrapped_decl(tdecl);
    if (!wrapped || wrapped->kind != NodeKind::UsingAliasDecl
        || wrapped->children.size() < 2 || !wrapped->children[1]
        || tdecl.children.empty() || !tdecl.children[0]
        || tdecl.children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node& params = *tdecl.children[0];
    const Node& args = *tid.children[1];
    SubstitutionMap m;
    SubstitutionPackMap pm;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        const Node* tp = params.children[i].get();
        if (!tp) return nullptr;
        if (tp->is_pack) {
            // #2150 — a TRAILING type pack (`template<class T, class...
            // Ts> using sel_t = …`) binds every remaining argument, as
            // long as each is a concrete argument (an unexpanded
            // `Us...` would be a pack of unknown length).
            if (i + 1 != params.children.size()
                || tp->kind != NodeKind::TemplateTypeParam
                || tp->children.empty() || !tp->children[0]
                || tp->children[0]->kind != NodeKind::NameRef) {
                return nullptr;
            }
            std::vector<const Node*>& elems = pm[tp->children[0]->text];
            for (std::size_t k = i; k < args.children.size(); ++k) {
                const Node* a = args.children[k].get();
                if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
                elems.push_back(a);
            }
            break;
        }
        const Node* name = nullptr;
        const Node* dflt = nullptr;
        if (tp->kind == NodeKind::TemplateTypeParam) {
            if (!tp->children.empty() && tp->children[0]
                && tp->children[0]->kind == NodeKind::NameRef) {
                name = tp->children[0].get();
                if (tp->children.size() >= 2) dflt = tp->children[1].get();
            }
        } else if (tp->kind == NodeKind::TemplateNonTypeParam) {
            if (tp->children.size() >= 2 && tp->children[1]
                && tp->children[1]->kind == NodeKind::NameRef) {
                name = tp->children[1].get();
                if (tp->children.size() >= 3) dflt = tp->children[2].get();
            }
        }
        if (!name) return nullptr;
        const Node* value = i < args.children.size() ? args.children[i].get()
                                                     : dflt;
        if (!value) return nullptr;
        m[name->text] = value;
    }
    SubstitutionResult sub = substitute(*wrapped->children[1], m, pm, st.target_info());
    if (!sub.ok || !sub.tree) return nullptr;
    return std::move(sub.tree);
}

// #2138 — armed (depth counter) only while `used_template_default_prunes`
// probes a USED default template argument; see leg 1 below.
static thread_local int g_type_trait_default_probe = 0;

// Does `d` (a class template primary or specialisation) derive from
// anything? Read from both the semantic `bases` list and the class's own
// AST, because the former is not filled for every specialisation. A
// declaration whose AST is not a ClassDecl answers yes (unknown = may).
static bool class_has_any_base(const Declaration* d) {
    if (!d) return true;
    if (!d->bases.empty()) return true;
    const Node* n = d->ast_node;
    if (n && n->kind == NodeKind::TemplateDecl) n = template_wrapped_decl(*n);
    if (!n || n->kind != NodeKind::ClassDecl) return true;
    for (const auto& c : n->children) {
        if (c && (c->kind == NodeKind::BaseSpec
                  || c->kind == NodeKind::BaseSpecList)) {
            return true;
        }
    }
    return false;
}

// A specialisation-pattern argument `select_specialization` is known to
// match: names, builtins, template-ids of such, and pointer / reference /
// cv wrappers of such. Function, array and member-pointer types and packs
// are not (the review's `Tr<R(*)(A...)>`, `Tr<T[N]>` fell to the primary).
static bool simple_spec_pattern(const Node& n, int depth) {
    if (depth > 8) return false;
    switch (n.kind) {
        case NodeKind::NameRef:
        case NodeKind::BuiltinType:
            return !n.is_pack;
        case NodeKind::QualifiedName:
        case NodeKind::TemplateArgList:
        case NodeKind::TemplateId:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
            for (const auto& c : n.children) {
                if (!c || !simple_spec_pattern(*c, depth + 1)) return false;
            }
            return true;
        default:
            return false;
    }
}

static bool verdict_keep_trait(bool dbg, const Node* leaf) {
    if (dbg) {
        std::fprintf(stderr, "sfinae-probe   type-trait leg: a base or an "
                     "unhandled pattern may supply ::%s: keep\n",
                     std::string(leaf->text).c_str());
    }
    return false;
}

// #742: [temp.deduct]/8 — a substitution failure in the candidate's
// SIGNATURE (return type, parameter types, template-parameter types)
// REMOVES the candidate from the overload set, silently. The failure
// shape covered here is a qualified name whose member PROVABLY does not
// exist once the deduced arguments are bound:
//   typename enable_if<false, int>::type   (primary declares no `type`)
//   typename Plain::value_type             (concrete class, no member)
//   int::value_type                        (not a class at all)
// One-sided by construction: every shape the probe cannot introspect
// passes, so it can only ever drop a candidate that a conforming
// compiler drops too. The first leg is the former #606 gate, which
// used to run on NTTP types only.
bool qualified_member_provably_missing(const Node& qn,
                                       const SubstitutionMap& mapping,
                                       const SubstitutionPackMap& pack_mapping,
                                       SymbolTable& st,
                                       const Scope* scope) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() != 2) {
        return false;
    }
    const Node* qual = qn.children[0].get();
    const Node* leaf = qn.children[1].get();
    if (!qual || !leaf || leaf->kind != NodeKind::NameRef) return false;
    // CPPLET_DBG_SFINAE=1: one line per probe — what the qualifier is,
    // what the deduction bound it to, and the verdict.
    static const bool dbg = std::getenv("CPPLET_DBG_SFINAE") != nullptr;
    auto verdict = [&](const char* leg, const Node* bound, bool missing) {
        if (dbg) {
            std::fprintf(stderr,
                         "sfinae-probe %s ::%s qual=%d bound=%d -> %s\n", leg,
                         std::string(leaf->text).c_str(),
                         static_cast<int>(qual->kind),
                         bound ? static_cast<int>(bound->kind) : -1,
                         missing ? "PRUNE" : "keep");
        }
        return missing;
    };

    // Leg 1 — `Tmpl<A, …>::leaf` where the PRIMARY of `Tmpl` declares
    // no `leaf`: the member can only come from a specialisation, and
    // the leading argument is the selector (`enable_if<B, T>`).
    // Evaluate it through the constraint evaluator, which fails OPEN
    // on shapes it can't fold, so an unrecognised selector never
    // rejects.
    auto template_id_lacks_member = [&](const Node& tid) -> bool {
        if (tid.kind != NodeKind::TemplateId
            || tid.children.size() < 2 || !tid.children[0]
            || !tid.children[1]) return false;
        const Node& args_list = *tid.children[1];
        if (args_list.kind != NodeKind::TemplateArgList
            || args_list.children.empty()
            || !args_list.children[0]) return false;
        const Node* hn = tid.children[0].get();
        if (hn->kind == NodeKind::QualifiedName
            && !hn->children.empty() && hn->children.back()) {
            hn = hn->children.back().get();
        }
        if (!hn || hn->kind != NodeKind::NameRef) return false;
        const Declaration* prim = hn->resolved_decl;
        if (!prim) {
            // Qualified heads (`std::enable_if<…>`) resolve through the
            // concept-side resolver, which walks the qualifier path.
            prim = resolve_class_decl_for_concept(*tid.children[0], st,
                                                  scope);
        }
        if (!prim) {
            LookupRequest req;
            req.path = {hn->text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::TypeOnly;
            LookupResult res = lookup(st, req);
            for (const Declaration* d : res.candidates) {
                if (d && d->kind == DeclKind::Type) { prim = d; break; }
            }
        }
        if (!prim || !prim->is_template || !prim->introduced_scope) {
            return false;
        }
        // The class body of `d` (a primary or a specialisation)
        // provably declares no `leaf`: its own bucket has none and no
        // base can supply one.
        auto class_provably_lacks_leaf = [&](const Declaration* d) -> bool {
            if (!d || !d->introduced_scope) return false;
            const Scope* member_scope = d->introduced_scope;
            if (member_scope->kind == ScopeKind::TemplateParams) {
                for (Scope* c : member_scope->children) {
                    if (c && c->kind == ScopeKind::Class) {
                        member_scope = c;
                        break;
                    }
                }
            }
            if (member_scope->kind != ScopeKind::Class) return false;
            const auto* hit = member_scope->find_direct(leaf->text);
            if (hit && !hit->empty()) return false;
            return !bases_may_hide_member(member_scope);
        };
        if (!class_provably_lacks_leaf(prim)) return false;
        // #2150 r3 — `specializations_of` lists only specialisations
        // whose head is a bare TemplateId; one declared through a
        // QUALIFIED head (a member template's out-of-class partial
        // spec `template<class T> struct O::in<false, T> { … };`, a
        // namespace template's `template<> struct N::X<int>`) is not
        // in it. The list is then incomplete — nothing below is a
        // proof, unless every such specialisation of the same leaf
        // name (whichever template it belongs to — an
        // over-approximation) is written on the literal `true` in
        // position 0 and so cannot match the decided `false` below.
        bool unlisted_spec_may_match = false;
        for (const Node* sa : st.qualified_specializations_named(prim->name)) {
            const Node* p0 = (sa && !sa->children.empty())
                                 ? sa->children[0].get() : nullptr;
            while (p0 && p0->kind == NodeKind::ParenExpr
                   && p0->children.size() == 1) {
                p0 = p0->children[0].get();
            }
            if (!(p0 && p0->kind == NodeKind::BoolLit
                  && p0->keyword_id == KeywordId::True)) {
                unlisted_spec_may_match = true;
            }
        }
        if (unlisted_spec_may_match) {
            if (dbg) {
                std::fprintf(stderr, "sfinae-probe   a qualified "
                             "specialisation of %s may supply ::%s\n",
                             std::string(prim->name).c_str(),
                             std::string(leaf->text).c_str());
            }
            return false;
        }
        // No specialisation at all: nothing can supply the member,
        // whatever the arguments are (`Box2<int>::missing`) — not even
        // an unlisted one on `true` (that one waits for the selector).
        if (st.specializations_of(prim).empty()
            && st.qualified_specializations_named(prim->name).empty()) {
            if (dbg) {
                std::fprintf(stderr, "sfinae-probe   no-spec prim=%s is_template=%d\n",
                             std::string(prim->name).c_str(), (int)prim->is_template);
            }
            return true;
        }
        // #2138 — a trait whose arguments are all TYPES (`Tr<T>::type`
        // with `type` only in `template<> struct Tr<int>` or a partial
        // `Tr<T*>`) has no bool selector to decide: the pick below, on
        // the substituted arguments, is the whole proof. A PRUNE must be a
        // positive proof, so this leg is deliberately narrow:
        //   * only for a USED default template argument
        //     (`used_template_default_prunes` arms it) — return and
        //     parameter types keep the old selector-only proof;
        //   * the primary has (non-pack) type parameters only, so the
        //     pick never folds an NTTP expression;
        //   * no class it can select has a base (`bases_may_hide_member`
        //     does not see a specialisation's bases — `template<> struct
        //     Tr<int> : B {}` supplies B's `type`);
        //   * every specialisation pattern is one the matcher is known
        //     to handle (`simple_spec_pattern`): no function / array /
        //     member-pointer type, no pack.
        // Anything else KEEPS the candidate.
        bool all_type_params = g_type_trait_default_probe > 0
            && prim->template_decl_node
            && !prim->template_decl_node->children.empty()
            && prim->template_decl_node->children[0]
            && !class_has_any_base(prim);
        if (all_type_params) {
            for (const auto& tp : prim->template_decl_node->children[0]->children) {
                if (!tp || tp->kind != NodeKind::TemplateTypeParam || tp->is_pack) {
                    all_type_params = false;
                    break;
                }
            }
        }
        if (all_type_params) {
            for (const Declaration* spec : st.specializations_of(prim)) {
                const Node* sa = spec ? spec->specialization_args : nullptr;
                if (!sa || sa->kind != NodeKind::TemplateArgList
                    || class_has_any_base(spec)) {
                    return verdict_keep_trait(dbg, leaf);
                }
                for (const auto& a : sa->children) {
                    if (!a || !simple_spec_pattern(*a, 0)) {
                        return verdict_keep_trait(dbg, leaf);
                    }
                }
            }
        }
        ConstraintResult cr;
        cr.satisfied = true;
        if (!all_type_params) {
            cr = evaluate_constraint(*args_list.children[0], mapping,
                                     pack_mapping, st, scope);
            if (cr.satisfied) return false;
        }
        // #2150 r2 — a DECIDED `false` leading argument proves the member
        // missing only when no class it can select supplies `leaf`.
        // The primary lacks it (above); a specialisation written on the
        // literal `true` in that position cannot match a `false` there
        // (the enable_if shape); any other specialisation — on `false`,
        // on a parameter (`B`), on a pack — MAY be the one selected, and
        // counts only when its own body provably lacks `leaf` too
        // (`pick<false, T, Ts...>` supplying `type` is no proof). The
        // evaluator's `satisfied` is fail-open, so only its `false` is
        // read, never its `true`.
        bool may_supply = false;
        for (const Declaration* spec : st.specializations_of(prim)) {
            const Node* sa = spec ? spec->specialization_args : nullptr;
            const Node* p0 = (sa && sa->kind == NodeKind::TemplateArgList
                              && !sa->children.empty())
                                 ? sa->children[0].get() : nullptr;
            while (p0 && p0->kind == NodeKind::ParenExpr
                   && p0->children.size() == 1) {
                p0 = p0->children[0].get();
            }
            if (p0 && p0->kind == NodeKind::BoolLit
                && p0->keyword_id == KeywordId::True) {
                continue;                       // cannot match `false`
            }
            if (class_provably_lacks_leaf(spec)) continue;
            may_supply = true;
        }
        if (!may_supply) return true;
        // A specialisation that supplies `leaf` may match: ask THE pick
        // (`select_specialization`, the instantiator's own) on the
        // substituted arguments — every one concrete, none left to a
        // default (a default may name an earlier parameter). The class
        // `Tmpl<args>` names is then the one the instantiation would
        // build: a specialisation supplying `leaf` → present; the
        // primary (or a specialisation lacking it) → missing. Anything
        // the pick cannot be asked → keep.
        SubstitutionResult sub_tid = substitute(tid, mapping, pack_mapping, st.target_info());
        bool askable = sub_tid.ok && sub_tid.tree
            && !tree_has_dependent_name_ref(*sub_tid.tree)
            && sub_tid.tree->children.size() >= 2 && sub_tid.tree->children[1]
            && prim->template_decl_node
            && !prim->template_decl_node->children.empty()
            && prim->template_decl_node->children[0];
        if (askable) {
            std::size_t required = 0;
            for (const auto& tp : prim->template_decl_node->children[0]->children) {
                if (tp && !tp->is_pack) ++required;
            }
            for (const auto& a : sub_tid.tree->children[1]->children) {
                if (!a || a->kind == NodeKind::PackExpansion) askable = false;
            }
            if (sub_tid.tree->children[1]->children.size() < required) {
                askable = false;
            }
        }
        if (!askable) {
            if (dbg) {
                std::fprintf(stderr, "sfinae-probe   a specialisation that may "
                             "match supplies ::%s: selector undecided\n",
                             std::string(leaf->text).c_str());
            }
            return false;
        }
        std::vector<const Node*> requested;
        for (const auto& a : sub_tid.tree->children[1]->children) {
            requested.push_back(a.get());
        }
        // The leading argument is DECIDED false above: hand the pick
        // that value (`nttp_value` compares by value, so a `false`
        // reaches a specialisation written `0` too), not an expression
        // its own evaluation may not fold.
        const Node* tp0 =
            prim->template_decl_node->children[0]->children.empty()
                ? nullptr
                : prim->template_decl_node->children[0]->children[0].get();
        Node decided_false;
        if (tp0 && tp0->kind == NodeKind::TemplateNonTypeParam
            && !requested.empty()) {
            decided_false.kind = NodeKind::BoolLit;
            decided_false.keyword_id = KeywordId::False;
            decided_false.int_value = 0;
            decided_false.start_loc = tid.start_loc;
            decided_false.end_loc = tid.end_loc;
            requested[0] = &decided_false;
        }
        SpecMatch sm = select_specialization(st, *const_cast<Declaration*>(prim),
                                             requested);
        if (sm.ambiguous) return false;
        const bool missing = !sm.spec || class_provably_lacks_leaf(sm.spec);
        if (dbg) {
            std::fprintf(stderr, "sfinae-probe   pick -> %s: %s\n",
                         sm.spec ? "specialisation" : "primary",
                         missing ? "lacks" : "supplies");
        }
        return missing;
    };
    if (qual->kind == NodeKind::TemplateId) {
        return verdict("tid", nullptr, template_id_lacks_member(*qual));
    }

    // Leg 2 — `T::leaf` where `T` is a template parameter: look the
    // member up on what the deduction bound `T` to.
    // H2 (#1573) — or a qualifier ALREADY substituted to a non-class
    // type (`char::nope`: `used_template_default_prunes` and the
    // partial-spec viability check substitute first and probe with an
    // empty mapping) — the same `int::leaf` verdict as a bound one.
    const bool substituted_scalar = (
        qual->kind == NodeKind::BuiltinType
        || qual->kind == NodeKind::PointerType
        || qual->kind == NodeKind::ArrayType
        || qual->kind == NodeKind::MemberPointerType
        || qual->kind == NodeKind::QualifiedType
        || qual->kind == NodeKind::ReferenceType);
    if (qual->kind != NodeKind::NameRef && !substituted_scalar) return false;
    // A head that is not a template parameter of this candidate is
    // already concrete (the caller substituted first, or the source
    // spelled a concrete class): probe it as itself.
    auto it = qual->kind == NodeKind::NameRef ? mapping.find(qual->text)
                                              : mapping.end();
    const Node* bound = (it != mapping.end() && it->second) ? it->second
                                                             : qual;
    while (bound
           && (bound->kind == NodeKind::QualifiedType
               || bound->kind == NodeKind::ReferenceType)
           && !bound->children.empty()) {
        bound = bound->children[0].get();
    }
    if (!bound) return false;
    switch (bound->kind) {
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
            // `int::leaf` — nothing that can hold a member.
            return verdict("scalar", bound, true);
        case NodeKind::TemplateId:
            return verdict("bound-tid", bound, template_id_lacks_member(*bound));
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
            break;
        default:
            return verdict("other", bound, false);
    }
    const Declaration* cls = resolve_class_decl_for_concept(*bound, st, scope);
    if (!cls || cls->kind != DeclKind::Type || cls->is_template
        || !cls->introduced_scope) {
        return verdict("no-class", bound, false);
    }
    const Scope* member_scope = cls->introduced_scope;
    if (member_scope->kind != ScopeKind::Class) return verdict("no-scope", bound, false);
    const auto* hit = member_scope->find_direct(leaf->text);
    if (hit && !hit->empty()) return verdict("found", bound, false);
    return verdict("class", bound, !bases_may_hide_member(member_scope));
}

// Walk a signature TYPE down through its wrappers (`const`, `*`, `&`,
// `[]`, `C::*`) to the qualified name at its core and ask the probe.
// A `decltype(...)` core is expression SFINAE and goes to
// `expression_well_formed` with the candidate's (substituted)
// parameter list, so an operand naming a parameter (`decltype(t.m)`)
// can be typed — `param_list` is the candidate's ParamList, null when
// the caller has none. Array bounds are not probed.
bool signature_type_prunes(const Node& t,
                           const SubstitutionMap& mapping,
                           const SubstitutionPackMap& pack_mapping,
                           SymbolTable& st,
                           const Scope* scope,
                           const Node* param_list = nullptr) {
    switch (t.kind) {
        case NodeKind::QualifiedName:
            return qualified_member_provably_missing(t, mapping, pack_mapping,
                                                     st, scope);
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
            return !t.children.empty() && t.children[0]
                && signature_type_prunes(*t.children[0], mapping, pack_mapping,
                                         st, scope, param_list);
        case NodeKind::DecltypeExpr: {
            // #747 — expression SFINAE in a PARAMETER type:
            // `decltype(&T::foo)* = nullptr`, the detection idiom's
            // probe parameter. Substitute the deduced arguments into
            // the operand and ask the same one-sided oracle the
            // trailing-decltype leg (#681) uses; it passes every shape
            // it cannot introspect.
            if (t.children.size() != 1 || !t.children[0]) return false;
            SubstitutionResult sub =
                substitute(*t.children[0], mapping, pack_mapping, st.target_info());
            if (!sub.ok || !sub.tree) return true;
            // The operand may name the function's own parameters
            // (`decltype(t.m)`); hand the oracle the substituted
            // parameter list so it can type them — exactly what the
            // trailing-decltype leg (#681) does. Without it the
            // oracle cannot type `t`, judges the access ill-formed,
            // and a VIABLE arm is dropped.
            SubstitutionResult subbed_params;
            if (param_list) {
                subbed_params = substitute(*param_list, mapping, pack_mapping, st.target_info());
            }
            return !expression_well_formed(
                *sub.tree, st, scope,
                (param_list && subbed_params.ok) ? subbed_params.tree.get()
                                                  : nullptr);
        }
        case NodeKind::TemplateId: {
            // The alias-template spelling: `std::enable_if_t<P, int>`
            // is `typename enable_if<P, int>::type` behind an alias.
            // Substitute the deduced arguments in, unfold the alias
            // one step, and probe what it names. Everything already
            // substituted: the recursive probe gets an empty mapping.
            SubstitutionResult sub = substitute(t, mapping, pack_mapping, st.target_info());
            if (!sub.tree) return false;
            // H2 (#1763) — a template-id whose ARGUMENT is a provably
            // ill-formed type names nothing: [temp.alias]/2 + CWG1558,
            // an alias template's arguments are substituted even when
            // its body does not use them (`void_t<typename T::type>`
            // is the detection idiom's whole point), and a class
            // template-id with an ill-formed argument is ill-formed
            // outright. Asked BEFORE the unfold, which discards them.
            // #2135 — the arguments AS WRITTEN, under the caller's mapping:
            // what a binding brings in is the use site's own (valid)
            // argument and is never re-judged (`same<decltype(fo(1)),
            // int>` matched `same<A, A>` and the bound `decltype` was
            // probed — and refused — as if the pattern had written it).
            if (t.children.size() >= 2 && t.children[1]
                && t.children[1]->kind == NodeKind::TemplateArgList) {
                for (const auto& a : t.children[1]->children) {
                    if (a && a->kind != NodeKind::PackExpansion
                        && signature_type_prunes(*a, mapping, pack_mapping,
                                                 st, scope, param_list)) {
                        return true;
                    }
                }
            }
            if (!sub.ok) return false;
            NodePtr unfolded = unfold_alias_template_once(*sub.tree, st, scope);
            if (!unfolded) return false;
            // The alias body may itself be a wrapped type or another
            // alias; recurse with an empty mapping (all substituted).
            return signature_type_prunes(*unfolded, SubstitutionMap{},
                                         SubstitutionPackMap{}, st, scope,
                                         param_list);
        }
        default:
            return false;
    }
}

}  // namespace

// #2150 — the signature oracle on an already-substituted TYPE, for a
// requires-expression's type requirement (`typename sel_t<T, Ts...>;`,
// [expr.prim.req.type]): an alias-template-id whose expansion is
// provably ill-formed names no type.
bool type_provably_ill_formed(const Node& type, SymbolTable& st,
                              const Scope* scope) {
    return signature_type_prunes(type, SubstitutionMap{},
                                 SubstitutionPackMap{}, st, scope);
}

bool type_provably_ill_formed_under(const Node& pattern,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st, const Scope* scope) {
    return signature_type_prunes(pattern, mapping, pack_mapping, st, scope);
}

// #2150 — [temp.deduct]/5: a default template argument that is USED
// (an UNNAMED type parameter — nothing can deduce it; given explicitly,
// the argument in its slot) is substituted into the declaration, and a provably
// ill-formed result — `class = decltype(Q::f(x))`, or an alias template
// naming one, with no viable `f` — is a substitution failure that
// removes the template from the candidate set (SFINAE). The verdict is
// the signature's one oracle (`signature_type_prunes`), one-sided: a
// default still naming a parameter, or any shape it cannot prove,
// keeps the candidate.
// Does any NameRef in `n`'s subtree spell `name`? Over-approximates a
// "may deduce" test (a shadowing inner name also counts), which is the
// safe direction for the caller below.
static bool subtree_mentions_name(const Node& n, std::string_view name) {
    if (n.kind == NodeKind::NameRef && n.text == name) return true;
    for (const auto& c : n.children) {
        if (c && subtree_mentions_name(*c, name)) return true;
    }
    return false;
}

bool used_template_default_prunes(const Node& template_decl,
                                  const SubstitutionMap& mapping,
                                  const SubstitutionPackMap& pack_mapping,
                                  SymbolTable& st, const Scope* scope,
                                  const Node* explicit_template_args) {
    if (template_decl.kind != NodeKind::TemplateDecl
        || template_decl.children.empty() || !template_decl.children[0]) {
        return false;
    }
    const Node* wrapped = template_wrapped_decl(template_decl);
    const Node* pl = nullptr;
    if (wrapped) {
        const std::size_t pl_idx =
            (wrapped->kind == NodeKind::CtorDef
             || wrapped->kind == NodeKind::CtorDecl) ? 1 : 2;
        if (wrapped->children.size() > pl_idx && wrapped->children[pl_idx]
            && wrapped->children[pl_idx]->kind == NodeKind::ParamList) {
            pl = wrapped->children[pl_idx].get();
        }
    }
    const std::size_t explicit_count =
        (explicit_template_args
         && explicit_template_args->kind == NodeKind::TemplateArgList)
            ? explicit_template_args->children.size() : 0;
    std::size_t index = 0;
    for (const auto& tp : template_decl.children[0]->children) {
        const std::size_t this_index = index++;
        if (!tp || tp->kind != NodeKind::TemplateTypeParam) continue;
        // Unnamed with a default: `[default]` (see the CB-42 loop in
        // `rank_template_candidate` for the shapes). #2138 — or NAMED
        // with a default, `[name, default]`, when no function parameter
        // mentions the name: nothing can deduce it, so the default is
        // used exactly as for the unnamed spelling (`class Q = typename
        // Tr<T>::type`). A mention anywhere in the parameter list keeps
        // the old skip — one-sided.
        if (tp->is_pack || tp->children.empty() || !tp->children[0]) continue;
        const Node* dflt = nullptr;
        if (tp->children.size() == 1
            && tp->children[0]->kind != NodeKind::NameRef) {
            dflt = tp->children[0].get();
        } else if (tp->children.size() == 2
                   && tp->children[0]->kind == NodeKind::NameRef
                   && tp->children[1] && pl
                   && !subtree_mentions_name(*pl, tp->children[0]->text)) {
            dflt = tp->children[1].get();
        }
        if (!dflt) continue;
        // Given explicitly, the ARGUMENT is what is substituted (and an
        // ill-formed one fails deduction the same way); a call's list
        // may also carry the default padded in by an earlier
        // instantiation (substitute.h: the input AST is mutated).
        const Node* used = dflt;
        if (this_index < explicit_count) {
            used = explicit_template_args->children[this_index].get();
            if (!used || used->kind == NodeKind::PackExpansion) continue;
        }
        SubstitutionResult sd = substitute(*used, mapping, pack_mapping, st.target_info());
        // H2 (#1573) — `ok == false` is substitute()'s own "a qualifier
        // slot holds a non-name" mark (`char::nope`); it still returns
        // the tree, and the probe below decides what that shape means
        // (a scalar qualifier is ill-formed, `const C::x` is not), so a
        // marked tree is PROBED rather than skipped.
        if (!sd.tree || tree_has_dependent_name_ref(*sd.tree)) {
            continue;
        }
        ++g_type_trait_default_probe;
        const bool prunes = signature_type_prunes(
            *sd.tree, SubstitutionMap{}, SubstitutionPackMap{}, st, scope, pl);
        --g_type_trait_default_probe;
        if (prunes) return true;
    }
    return false;
}

namespace {

int rank_template_candidate(const Declaration& cand,
                             const std::vector<const Node*>& args,
                             SymbolTable& st,
                             const Scope* scope,
                             const Node* explicit_template_args,
                             SubstitutionMap& out_mapping,
                             SubstitutionPackMap& out_pack_mapping,
                             std::vector<NodePtr>& out_storage,
                             std::vector<int>* out_ranks = nullptr,
                             const InstanceRegistry* registry = nullptr,
                             bool* undecided = nullptr,
                             bool* braced_non_deduced_failure = nullptr) {
    if (!cand.template_decl_node) return kRankIncompat;
    const Node& template_decl = *cand.template_decl_node;
    if (template_decl.kind != NodeKind::TemplateDecl) return kRankIncompat;
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return kRankIncompat;
    const Node& wrapped = *wrapped_p;
    // #1821 — a member-template CONSTRUCTOR is ranked by the same
    // code as a function template (`pick_ctor_template` below): its
    // shape is `(NameRef, ParamList, …)` — no return type, the
    // ParamList in slot 1.
    const bool is_ctor = wrapped.kind == NodeKind::CtorDef
                         || wrapped.kind == NodeKind::CtorDecl;
    if (!is_ctor
        && wrapped.kind != NodeKind::FuncDef
        && wrapped.kind != NodeKind::FuncDecl) return kRankIncompat;
    const std::size_t pl_idx = is_ctor ? 1 : 2;
    if (wrapped.children.size() <= pl_idx) return kRankIncompat;
    const Node& param_list = *wrapped.children[pl_idx];
    if (param_list.kind != NodeKind::ParamList) return kRankIncompat;
    const Node* ret_type = is_ctor ? nullptr : wrapped.children[0].get();

    // Pre-seed the mapping from the user's explicit template args
    // (`f<A, B>(x)`). Args bind to the template's params in declared
    // order; any positions left unfilled are subsequently deduced
    // from the call args. Non-deducible NTTPs (`f<0>(x)` where `I`
    // is a `template<int I>` param) MUST be supplied this way —
    // deduction can't recover them from the call args.
    // Reject the candidate up front when the explicit-arg kind
    // doesn't match the template-param kind (`f<0>` against a
    // `template<class T>` overload, or `f<int>` against
    // `template<int N>`). Without this, by-type overloads of a
    // function template stay viable for an explicit non-type arg,
    // tie the rank with the by-index overloads, and the picker
    // gives up on ambiguity.
    if (explicit_template_args
        && explicit_template_args->kind == NodeKind::TemplateArgList
        && template_decl.children.size() >= 1
        && template_decl.children[0]->kind == NodeKind::TemplateParamList) {
        const Node& tps = *template_decl.children[0];
        std::size_t filled = 0;
        for (const auto& tp : tps.children) {
            if (filled >= explicit_template_args->children.size()) break;
            const Node* name_node = nullptr;
            const bool tp_is_type = (tp->kind == NodeKind::TemplateTypeParam);
            const bool tp_is_value =
                (tp->kind == NodeKind::TemplateNonTypeParam);
            if (tp_is_type && !tp->children.empty()) {
                name_node = tp->children[0].get();
            } else if (tp_is_value && tp->children.size() >= 2) {
                name_node = tp->children[1].get();
            }
            const Node& arg =
                *explicit_template_args->children[filled];
            // Kind check: type slot wants a type-shaped node;
            // value slot wants an integer-literal-shaped node.
            if (tp_is_type) {
                if (arg.kind == NodeKind::IntegerLit
                    || arg.kind == NodeKind::BoolLit
                    || arg.kind == NodeKind::FloatLit
                    || arg.kind == NodeKind::CharLit) {
                    return kRankIncompat;
                }
            } else if (tp_is_value) {
                // #847 — the mirror rule. Rejecting only `BuiltinType`
                // let every USER-DEFINED type name (a class, an enum,
                // an alias, `S*`) bind to a `size_t` NTTP slot, so
                // `std::get<E1>(v)` / `emplace<S1>()` crowned the
                // BY-INDEX overload with `I = E1` and an EMPTY
                // deduced pack — the instance's body then folded to
                // Placeholders ("call target unresolved", or a
                // `variant_alternative_t<E1, …>` that never resolves).
                // Every non-scalar variant alternative died this way.
                if (explicit_arg_names_type(arg)) {
                    return kRankIncompat;
                }
            }
            if (!name_node || name_node->kind != NodeKind::NameRef) {
                // #2235 — an UNNAMED pack (`template<class...>`) has no
                // substitution-map key, but it still consumes every
                // remaining explicit arg ([temp.arg.explicit]/3).
                if (tp->is_pack) {
                    filled = explicit_template_args->children.size();
                    break;
                }
                ++filled;
                continue;
            }
            // A template parameter PACK takes every remaining explicit
            // arg ([temp.arg.explicit]/3), and it binds through
            // `out_pack_mapping` — the scalar map is keyed for one
            // node per name and `materialize_one` spells the instance
            // from the pack map for a pack param. Dropping the args in
            // the scalar map left the pack empty, so `f<N5>()` on a
            // `template<class... T>` materialised (and pinned to) an
            // `f<>` instance whose body still held the unexpanded
            // fold/`sizeof...` — a Placeholder at run time.
            if (tp->is_pack) {
                std::vector<const Node*>& pack =
                    out_pack_mapping[name_node->text];
                for (std::size_t k = filled;
                     k < explicit_template_args->children.size(); ++k) {
                    pack.push_back(
                        explicit_template_args->children[k].get());
                }
                filled = explicit_template_args->children.size();
                break;
            }
            // An explicit `decltype(expr)` argument is bound as the
            // type it DENOTES — the type the key and the instance body
            // already use (`reduce_decltype_template_arg`). Ranked
            // as the raw DecltypeExpr, `fw<decltype(x)>(x)` against
            // `template<class T> T&& fw(T&)` saw the parameter
            // `decltype(x)&`, which no argument type matches, so the
            // candidate was dropped: the call stayed unpinned, its
            // type unknown, and an enclosing `f(fw<decltype(x)>(x))`
            // picked `f(int&&)` for an lvalue — silently.
            const Node* bound = &arg;
            if (arg.kind == NodeKind::DecltypeExpr) {
                if (NodePtr r = reduce_decltype_template_arg(arg, st)) {
                    out_storage.push_back(std::move(r));
                    bound = out_storage.back().get();
                }
            }
            out_mapping[name_node->text] = bound;
            ++filled;
        }
        // #2235 — explicit args left over once every parameter is
        // filled make the candidate non-viable ([temp.deduct]/2: more
        // explicit arguments than parameters fails deduction). An
        // explicit PackExpansion (`f<Ts...>`) has no fixed length, so
        // a list carrying one is never judged here.
        if (filled < explicit_template_args->children.size()) {
            bool has_expansion = false;
            for (const auto& a : explicit_template_args->children) {
                if (a && a->kind == NodeKind::PackExpansion) {
                    has_expansion = true;
                    break;
                }
            }
            if (!has_expansion) return kRankIncompat;
        }
    }

    Node synth_args;
    synth_args.kind = NodeKind::ArgList;
    synth_args.children.reserve(args.size());
    for (const Node* a : args) {
        synth_args.children.push_back(deep_copy(*a));
    }

    // #549-review: remember how many pack slots the EXPLICIT template
    // args pre-seeded. Deduction below walks every pack-position call
    // arg and appends one entry each, but per [temp.arg.explicit]/9
    // the first K call args land in the already-fixed explicit slots —
    // only the spill extends the pack. Without the trim,
    // `cnt<int>(1, 2.0)` deduced {int, int, double}.
    std::vector<std::pair<std::string, std::size_t>> preseeded_packs;
    for (const auto& [pname, pvec] : out_pack_mapping) {
        if (!pvec.empty()) preseeded_packs.emplace_back(pname, pvec.size());
    }

    // `ignore_non_deduced_params`: [temp.deduct.call]/4 keeps a
    // parameter that mentions no deducible template parameter out of
    // deduction entirely — it is matched by ordinary implicit
    // conversion, user-defined converting constructors included. Safe
    // to enable here because `rank_pos` below ranks EVERY position
    // through `conversion_rank` and rejects the candidate on the
    // first incompat, so nothing viability-related is lost. #516.
    if (!deduce_template_args(template_decl, synth_args, st, scope,
                               out_mapping, out_pack_mapping, out_storage,
                               /*ignore_non_deduced_params=*/true,
                               braced_non_deduced_failure)) {
        return kRankIncompat;
    }

    for (const auto& [pname, k] : preseeded_packs) {
        auto it = out_pack_mapping.find(pname);
        if (it == out_pack_mapping.end()) continue;
        auto& pack = it->second;
        if (pack.size() <= k) continue;
        const std::size_t appended = pack.size() - k;
        const std::size_t drop = std::min(k, appended);
        pack.erase(pack.begin() + static_cast<std::ptrdiff_t>(k),
                   pack.begin() + static_cast<std::ptrdiff_t>(k + drop));
    }

    // C++20 concepts: if the candidate has a constraint expression,
    // evaluate it against the deduced mapping. The evaluator
    // substitutes per-atom, so a failing sub-expression inside a
    // disjunction or negation doesn't kill the whole constraint
    // unnecessarily. SFINAE-style: unsatisfied → drop the candidate
    // (kRankIncompat), no hard error.
    if (cand.constraint_expr) {
        ConstraintResult cr = evaluate_constraint(*cand.constraint_expr,
                                                    out_mapping,
                                                    out_pack_mapping,
                                                    st, scope);
        if (cr.undecided && std::getenv("CPPLET_DBG_CONSTRAINT")) {
            std::fprintf(stderr, "[constraint] undecided template clause at %u:%u sat=%d\n",
                         cand.constraint_expr->start_loc.line,
                         cand.constraint_expr->start_loc.column, (int)cr.satisfied);
        }
        if (!cr.satisfied) return kRankIncompat;
    }
    // #2150 — a USED default template argument that is provably
    // ill-formed after substitution removes the candidate.
    if (used_template_default_prunes(template_decl, out_mapping,
                                     out_pack_mapping, st, scope,
                                     explicit_template_args)) {
        return kRankIncompat;
    }
    // C++17 SFINAE via default template arg: `template<class T,
    // class = enable_if_t<P<T>>> f(T)`. After binding T, evaluate
    // each `enable_if_t<X>` default — if X folds to false the
    // candidate must be dropped (substitution into the default
    // would yield `typename enable_if<false, T>::type` which has
    // no `type` member, the canonical SFINAE failure shape). CB-42.
    {
        const Node& tps = *template_decl.children[0];
        for (const auto& tp : tps.children) {
            if (!tp || tp->kind != NodeKind::TemplateTypeParam) continue;
            const Node* default_n = nullptr;
            const Node* nm = nullptr;
            // TemplateTypeParam shape:
            //   [name, default]                      named, with default
            //   [name]                               named, no default
            //   [default]                            unnamed, with default
            //                                        — name slot omitted
            if (tp->children.size() >= 2
                && tp->children[0]
                && tp->children[0]->kind == NodeKind::NameRef) {
                nm = tp->children[0].get();
                default_n = tp->children[1].get();
            } else if (tp->children.size() == 1
                       && tp->children[0]
                       && tp->children[0]->kind != NodeKind::NameRef) {
                default_n = tp->children[0].get();
            }
            if (!default_n) continue;
            // Recognise `enable_if_t<X>` shape (alias template,
            // TemplateId with single arg). Both qualified (`std::
            // enable_if_t`) and unqualified are accepted.
            if (default_n->kind != NodeKind::TemplateId) continue;
            if (default_n->children.size() != 2) continue;
            const Node& head = *default_n->children[0];
            std::string_view alias_name;
            if (head.kind == NodeKind::NameRef) {
                alias_name = head.text;
            } else if (head.kind == NodeKind::QualifiedName
                       && !head.children.empty()
                       && head.children.back()
                       && head.children.back()->kind == NodeKind::NameRef) {
                alias_name = head.children.back()->text;
            }
            if (alias_name != "enable_if_t") continue;
            const Node& args_list = *default_n->children[1];
            if (args_list.kind != NodeKind::TemplateArgList) continue;
            if (args_list.children.empty() || !args_list.children[0]) continue;
            // Evaluate the bool predicate via the constraint
            // evaluator. It already handles concept-ids, logical
            // ops, var-templates folding to literal bools, and
            // intrinsic atoms via the same `substitute` path.
            ConstraintResult cr = evaluate_constraint(*args_list.children[0],
                                                      out_mapping,
                                                      out_pack_mapping,
                                                      st, scope);
            if (!cr.satisfied) return kRankIncompat;
            (void)nm;
        }
    }
    // Same idiom, the other spelling: the gate rides the TYPE of a
    // NON-type parameter rather than a defaulted type parameter —
    // `template<class T, typename enable_if<P<T>, int>::type = 0>`.
    // Substituting the bound `T` yields `enable_if<false, int>::type`,
    // which selects the EMPTY primary; [temp.deduct] makes that missing
    // member a substitution failure that REMOVES the candidate, not a
    // hard error (#606). The probe is `qualified_member_provably_missing`
    // above; #742 made it the one oracle for the whole signature.
    {
        const Node& tps = *template_decl.children[0];
        for (const auto& tp : tps.children) {
            if (!tp || tp->kind != NodeKind::TemplateNonTypeParam) continue;
            if (tp->children.empty() || !tp->children[0]) continue;
            if (signature_type_prunes(*tp->children[0], out_mapping,
                                      out_pack_mapping, st, scope,
                                      &param_list)) {
                return kRankIncompat;
            }
        }
    }
    // #742: the same failure in the RETURN TYPE and the PARAMETER
    // TYPES — `typename enable_if<P<T>, int>::type f(T)`,
    // `int f(T, typename T::value_type* = nullptr)`,
    // `typename T::value_type f(T)`. Before this, only the NTTP
    // spelling above and the trailing-decltype spelling below were
    // inspected, so the disabled arm won on declaration order and a
    // call whose ONLY candidate is disabled was accepted and run.
    if (ret_type
        && signature_type_prunes(*ret_type, out_mapping,
                                 out_pack_mapping, st, scope, &param_list)) {
        return kRankIncompat;
    }
    for (const auto& c : param_list.children) {
        if (!c || c->kind != NodeKind::ParamDecl
            || c->children.empty() || !c->children[0]) continue;
        if (signature_type_prunes(*c->children[0], out_mapping,
                                  out_pack_mapping, st, scope, &param_list)) {
            return kRankIncompat;
        }
    }

    // Expression SFINAE in the RETURN TYPE. A trailing
    // `-> decltype(expr)` is part of the signature, so [temp.deduct]/8
    // makes a substitution failure inside it REMOVE the candidate from
    // the overload set — silently, not as a hard error. The classic
    // detection idiom `-> decltype(T().mem(), int())` relies on
    // exactly this: for a `T` with no `mem`, the substituted
    // expression is ill-formed and only the `(...)` fallback stays
    // viable. Nothing downstream noticed before — the decltype is
    // never evaluated for a call that already picked its callee — so
    // the disabled arm won on declaration order. #681.
    //
    // The oracle is `expression_well_formed`, the same one-sided
    // member-existence walker that decides a requires-expression's
    // simple requirements: it rejects only provably-ill-formed member
    // access and passes every shape it can't introspect, so an
    // unrecognised decltype never drops a viable candidate.
    if (ret_type
        && ret_type->kind == NodeKind::DecltypeExpr
        && ret_type->children.size() == 1
        && ret_type->children[0]) {
        SubstitutionResult sub = substitute(*ret_type->children[0],
                                             out_mapping, out_pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree) return kRankIncompat;
        // The decltype may name the function's own parameters
        // (`-> decltype(t.mem(), int())`); substitute the parameter
        // list too so the oracle can type them.
        SubstitutionResult subbed_params =
            substitute(param_list, out_mapping, out_pack_mapping, st.target_info());
        // #2240 — judged from the template's own scope: access in a
        // trailing `decltype` is part of substitution, a SFINAE failure.
        if (!expression_well_formed(*sub.tree, st, scope,
                                     subbed_params.ok
                                         ? subbed_params.tree.get()
                                         : nullptr,
                                     cand.owning_scope)) {
            return kRankIncompat;
        }
    }

    std::vector<const Node*> param_decls;
    bool c_ellipsis = false;
    for (const auto& c : param_list.children) {
        if (c->kind == NodeKind::ParamDecl) param_decls.push_back(c.get());
        else if (c->kind == NodeKind::VariadicEllipsis) c_ellipsis = true;
    }
    // Find pack position (if any) — supports mid-list.
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < param_decls.size(); ++i) {
        if (param_decls[i]->is_pack) { pack_idx = i; break; }
    }
    const std::size_t head_count =
        (pack_idx == SIZE_MAX) ? param_decls.size() : pack_idx;
    const std::size_t tail_count =
        (pack_idx == SIZE_MAX) ? 0 : (param_decls.size() - pack_idx - 1);
    if (pack_idx == SIZE_MAX) {
        // Trailing defaulted params let the caller pass fewer args than
        // the template declares — same rule as for concrete candidates
        // in `pick_best`. Count contiguous trailing ParamDecls that
        // carry an `Init` slot (3-child shape) and accept any arg count
        // in `[size - trailing_defaults, size]`.
        std::size_t trailing_defaults = 0;
        for (auto it = param_decls.rbegin(); it != param_decls.rend(); ++it) {
            if ((*it)->children.size() >= 3) ++trailing_defaults;
            else break;
        }
        const std::size_t min_args = param_decls.size() - trailing_defaults;
        // A trailing `...` lifts the upper bound: every arg past the
        // fixed params is matched by the ellipsis.
        if (args.size() < min_args
            || (!c_ellipsis && args.size() > param_decls.size())) {
            return kRankIncompat;
        }
    } else {
        if (args.size() < head_count + tail_count) return kRankIncompat;
    }

    const Scope* param_scope = cand.owning_scope;
    int total = 0;
    auto rank_pos = [&](std::size_t param_i, std::size_t arg_i) -> int {
        const Node& pd = *param_decls[param_i];
        if (pd.children.empty()) return kRankIncompat;
        const Node& pattern = *pd.children[0];
        // #1943 / #1515 — [dcl.init.ref]/5.4.4: an rvalue reference
        // never binds an lvalue, so a parameter declared `X&&` whose
        // `X` is not a bare template parameter (not a forwarding
        // reference, [temp.deduct.call]/3) makes the candidate NOT
        // VIABLE for an lvalue argument. `conversion_rank` only
        // charges the pair a penalty, which let the [ostream.rvalue]
        // inserter `operator<<(basic_ostream<C, T>&&, const U&)` win
        // `os << x` for an lvalue `os`, materialising a copy of the
        // stream. A forwarding reference keeps the old path (the
        // deduction already collapsed it for an lvalue); the test is
        // deduction's own `reference_param_kind` (w59-r3/r4), which
        // sees through aliases and reference collapsing (`Id<T>&&` is
        // forwarding, `LRef<T>&&` with `using LRef = X&` is `T&` and
        // binds the lvalue) and refuses `const T&&` and an enclosing
        // class's `T&&`.
        if (reference_param_kind(&template_decl, pattern)
                == ReferenceParamKind::RValue
            && value_category::is_lvalue_expr_shape(*args[arg_i])) {
            return kRankIncompat;
        }

        SubstitutionResult sub = substitute(pattern, out_mapping, out_pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree) return kRankIncompat;
        // #1846 — the substituted parameter type is the type the
        // instance will have ([temp.deduct]/7): `typename tr<int*>::type`
        // is read through whichever specialisation `tr<int*>` selects.
        // As written, `conversion_rank` could read it only through a
        // MATERIALISED instance (`resolve_qname_member`) — none exists
        // before the pick — so the position ranked incompatible and the
        // CB-55 fallback below made it a user-defined conversion:
        // `f(T, tr_t<T>)` lost an exact match to `f(T, long)`. When the
        // parameter's core (below cv / reference / pointer) IS such a
        // member of a class-template id, or an alias-template id, reduce
        // it through the one instance-free walker
        // (`reduce_inferred_alias_ids`), whose member leg selects the
        // specialisation with `select_specialization` over the
        // default-COMPLETED argument list — the list and the selector
        // the materialising path uses, so the answer is the instance's
        // (void_t detection partials and explicit specialisations
        // included). It commits only a fully reduced shape; anything
        // else stays as written and ranks as before. Other parameters
        // are not touched — reducing every parameter re-spelled
        // `storage<…, std::string, …>&` and lost std::visit's `vrun`.
        {
            const Node* core = sub.tree.get();
            while (core
                   && (core->kind == NodeKind::QualifiedType
                       || core->kind == NodeKind::ReferenceType
                       || core->kind == NodeKind::PointerType)
                   && !core->children.empty()) {
                core = core->children[0].get();
            }
            const bool member_of_tid =
                core && core->kind == NodeKind::QualifiedName
                && core->children.size() >= 2
                && core->children[core->children.size() - 2]
                && core->children[core->children.size() - 2]->kind
                       == NodeKind::TemplateId;
            if (member_of_tid
                || (core && template_id_names_alias_template(*core))) {
                reduce_inferred_alias_ids(sub.tree, st);
            }
        }

        if (args[arg_i]->kind == NodeKind::InitList) {
            const ListConversion seq = list_conversion(*args[arg_i], *sub.tree,
                st, scope, param_scope, registry);
            if (!seq.known && undecided) *undecided = true;
            if (!seq.known || seq.rank == kRankIncompat) return kRankIncompat;
            const bool il = initializer_list_element(*sub.tree, st, param_scope, registry);
            return list_argument_rank(seq.rank, il);
        }
        NodePtr inferred = infer_operand_type(*args[arg_i], st, scope);
        // [temp.deduct.call]/2 — an array-reference parameter
        // suppresses the string literal's array-to-pointer decay.
        // Deduction already binds `N` from the literal's length; rank
        // against the same un-decayed `const char[N]` or the
        // substituted `const char (&)[N]` param looks incompatible and
        // the candidate is dropped, leaving the call with no instance
        // at all. #353.
        if (NodePtr undecayed =
                undecayed_string_literal_arg(*args[arg_i], *sub.tree)) {
            inferred = std::move(undecayed);
        }
        int r = 0;
        if (inferred) {
            const refbind::Category cat =
                arg_category(*args[arg_i], inferred.get(), st, scope);
            const Node* rank_arg = inferred.get();
            const Node* rank_param = sub.tree.get();
            by_value_param_views(rank_arg, rank_param);   // #1818
            r = conversion_rank(*rank_arg, *rank_param, st, scope, param_scope,
                                 /*allow_udc=*/true, cat);
            // Trait-member-typed param fallback: substituting
            // `typename C<T>::member` doesn't reduce the
            // QualifiedName to its underlying type, so the
            // `conversion_rank` may bail on a perfectly viable
            // call (e.g. `std::next(it, 3)` — second param is
            // `typename iterator_traits<InputIt>::difference_type`,
            // which is `ptrdiff_t` post-spec but stays as a
            // QualifiedName here). Accept the arg with a
            // user-conversion rank so the candidate stays viable;
            // a more-specialised concrete overload, if any,
            // outranks it on tiebreak. CB-55.
            if (r == kRankIncompat) {
                const Node* probe = sub.tree.get();
                // Peel `const` / reference wrappers; the
                // problematic shape is the inner QualifiedName.
                while (probe
                       && (probe->kind == NodeKind::QualifiedType
                            || probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::PointerType)) {
                    if (probe->children.empty()) { probe = nullptr; break; }
                    probe = probe->children[0].get();
                }
                if (probe && probe->kind == NodeKind::QualifiedName
                    && !probe->children.empty()
                    && probe->children[0]
                    && probe->children[0]->kind == NodeKind::TemplateId) {
                    r = kRankUserConversion;
                }
                // CB-105 — same trait-member shape, but reached
                // through a class-scope `using const_iterator =
                // typename allocator_traits<A>::const_pointer;`
                // alias. After substitute the param-type slot is a
                // bare NameRef pointing at the instance's alias
                // decl, not the QualifiedName itself; peel through
                // the alias and re-check for the same wildcard
                // shape so e.g. `vector::insert(const_iterator,
                // InputIt, InputIt)` stays viable against a
                // `(const int*, int*, int*)` call.
                if (r == kRankIncompat) {
                    auto local_unwrap_step = [](const Node* n) -> const Node* {
                        if (!n) return n;
                        if (n->kind != NodeKind::NameRef
                            && n->kind != NodeKind::QualifiedName) return n;
                        const Declaration* d = n->resolved_decl;
                        if (!d || !d->ast_node) return n;
                        const Node& decl = *d->ast_node;
                        if (decl.kind == NodeKind::UsingAliasDecl
                            && decl.children.size() >= 2) {
                            return decl.children[1].get();
                        }
                        if (decl.kind == NodeKind::TypedefDecl
                            && !decl.children.empty()) {
                            return decl.children[0].get();
                        }
                        return n;
                    };
                    const Node* peeled = sub.tree.get();
                    for (int depth = 0; depth < 8 && peeled; ++depth) {
                        const Node* next = local_unwrap_step(peeled);
                        if (!next || next == peeled) break;
                        peeled = next;
                    }
                    if (peeled && peeled != sub.tree.get()) {
                        const Node* inner = peeled;
                        while (inner
                               && (inner->kind == NodeKind::QualifiedType
                                    || inner->kind == NodeKind::ReferenceType
                                    || inner->kind == NodeKind::PointerType)) {
                            if (inner->children.empty()) { inner = nullptr; break; }
                            inner = inner->children[0].get();
                        }
                        if (inner && inner->kind == NodeKind::QualifiedName
                            && !inner->children.empty()
                            && inner->children[0]
                            && inner->children[0]->kind == NodeKind::TemplateId) {
                            r = kRankUserConversion;
                        } else {
                            // The alias may peel all the way to a
                            // concrete structural type (`const int*`
                            // after `const_iterator → const_pointer
                            // → pointer → int*`). Re-rank against
                            // that.
                            int r2 = conversion_rank(*inferred, *peeled,
                                                      st, scope, param_scope,
                                                      /*allow_udc=*/true, cat);
                            if (r2 != kRankIncompat) r = r2;
                        }
                    }
                }
            }
        }
        out_storage.push_back(std::move(sub.tree));
        return r;
    };

    // For shorter-than-declared (defaulted-tail) calls, only rank the
    // supplied positions; the trailing defaults add zero cost.
    const std::size_t ranked_count = (pack_idx == SIZE_MAX)
        ? std::min(head_count, args.size())
        : head_count;
    for (std::size_t i = 0; i < ranked_count; ++i) {
        int r = rank_pos(i, i);
        if (r == kRankIncompat) return kRankIncompat;
        if (out_ranks) out_ranks->push_back(r);
        total += r;
    }
    // #2206 — an explicitly bound pack can accept a braced argument,
    // which must receive the same list-conversion rank as a fixed
    // parameter. Pointer-pattern packs also need concrete per-element
    // conversion checks: deduction alone does not validate T*& binding.
    if (pack_idx != SIZE_MAX) {
        const std::size_t pack_end = args.size() - tail_count;
        bool has_braced_pack_arg = false;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            if (args[i] && args[i]->kind == NodeKind::InitList)
                has_braced_pack_arg = true;
        }
        const Node* pack_pattern = param_decls[pack_idx]->children.empty()
            ? nullptr : param_decls[pack_idx]->children[0].get();
        while (pack_pattern && (pack_pattern->kind == NodeKind::ReferenceType
                               || pack_pattern->kind == NodeKind::QualifiedType)
               && !pack_pattern->children.empty())
            pack_pattern = pack_pattern->children[0].get();
        const bool pointer_pack = pack_pattern && pack_pattern->kind == NodeKind::PointerType;
        if (has_braced_pack_arg || pointer_pack) {
            // The shared FunctionType substitution arm expands each
            // ParamDecl pack into concrete parameter slots. A bare
            // ParamList substitution does not perform that expansion.
            Node signature;
            signature.kind = NodeKind::FunctionType;
            signature.children.push_back(deep_copy(param_list));
            SubstitutionResult expanded = substitute(signature, out_mapping,
                                                      out_pack_mapping, st.target_info());
            std::vector<const Node*> params;
            if (expanded.ok && expanded.tree
                && !expanded.tree->children.empty()
                && expanded.tree->children[0]) {
                for (const auto& pd : expanded.tree->children[0]->children) {
                    if (pd && pd->kind == NodeKind::ParamDecl)
                        params.push_back(pd.get());
                }
            }
            if (params.size() != args.size()) {
                if (undecided) *undecided = true;
                return kRankIncompat;
            }
            for (std::size_t i = head_count; i < pack_end; ++i) {
                int r = kRankExact;
                if (args[i] && args[i]->kind == NodeKind::InitList) {
                    if (params[i]->children.empty() || !params[i]->children[0]) {
                        if (undecided) *undecided = true;
                        return kRankIncompat;
                    }
                    const Node& pt = *params[i]->children[0];
                    const ListConversion seq = list_conversion(*args[i], pt,
                        st, scope, param_scope, registry);
                    if (!seq.known && undecided) *undecided = true;
                    if (!seq.known || seq.rank == kRankIncompat)
                        return kRankIncompat;
                    r = list_argument_rank(seq.rank,
                        initializer_list_element(pt, st, param_scope, registry));
                } else if (pointer_pack) {
                    if (params[i]->children.empty() || !params[i]->children[0])
                        return kRankIncompat;
                    auto inferred = infer_operand_type(*args[i], st, scope);
                    if (!inferred) return kRankIncompat;
                    const refbind::Category cat = arg_category(*args[i], inferred.get(), st, scope);
                    const Node* at = inferred.get();
                    const Node* pt = params[i]->children[0].get();
                    by_value_param_views(at, pt);
                    r = conversion_rank(*at, *pt, st, scope, param_scope, true, cat);
                    if (r == kRankIncompat) return kRankIncompat;
                }
                if (out_ranks) out_ranks->push_back(r);
                total += r;
            }
            out_storage.push_back(std::move(expanded.tree));
        } else if (out_ranks) {
            // Ordinary deduced pack positions carry the same historical
            // exact rank as their scalar total, but must occupy a slot
            // in the per-argument vector used for pairwise comparison.
            for (std::size_t i = head_count; i < pack_end; ++i)
                out_ranks->push_back(kRankExact);
        }
    }
    if (tail_count > 0) {
        const std::size_t tail_arg_base = args.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            int r = rank_pos(pack_idx + 1 + k, tail_arg_base + k);
            if (r == kRankIncompat) return kRankIncompat;
            if (out_ranks) out_ranks->push_back(r);
            total += r;
        }
    }
    // Args past the fixed params of a `...` candidate cost
    // `kRankEllipsis` each — the worst conversion sequence, so any
    // other viable overload outranks this one.
    if (c_ellipsis && pack_idx == SIZE_MAX && args.size() > head_count) {
        for (std::size_t i = head_count; i < args.size(); ++i) {
            const int rank = args[i]->kind == NodeKind::InitList
                ? list_argument_rank(kRankEllipsis, false) : kRankEllipsis;
            if (out_ranks) out_ranks->push_back(rank);
            total += rank;
        }
    }
    // Other pack-position args retain the historical zero cost once
    // deduction has bound them.
    return total;
}

// Materialise a PickResult into a concrete Declaration. If the pick
// is already concrete, returns it as-is. If it's a template win,
// triggers on-demand instantiation and returns the resulting
// specialization's Declaration. Returns nullptr on materialisation
// failure (depth limit, malformed) or when the pick is empty.
const Declaration* materialise_pick(PickResult& pick,
                                     SymbolTable& st,
                                     InstanceRegistry& registry,
                                     Diagnostics& diagnostics) {
    if (pick.concrete) return pick.concrete;
    // time7 — an instantiation is no operator site's business.
    OperandTypeMemoSuspend operand_memo_off;
    if (pick.template_decl && pick.template_decl->template_decl_node) {
        // #1201 — the picker is the request root that raised 75 701 of
        // the 75 701 refused requests on the unit corpus: this call is
        // being resolved inside an UNINSTANTIATED PRIMARY body, so the
        // deduced mapping binds the primary's own parameters
        // (`declval<U>`, `swap<T1>`, `__swap_fn::operator()<U>`). There
        // is no answer to materialise yet — the per-instance resolve
        // picks the same call again with concrete arguments. Ask the
        // gate's own predicate here rather than letting the gate refuse
        // us, so a dependent key reaching `materialize_one` can be the
        // internal-invariant assertion it now is.
        if (request_key_is_dependent(pick.template_mapping,
                                     pick.template_pack_mapping)) {
            return nullptr;
        }
        return instantiate_on_demand(
            *pick.template_decl->template_decl_node,
            pick.template_mapping,
            pick.template_pack_mapping,
            st, registry, diagnostics);
    }
    return nullptr;
}

// #2127 — the class-template INSTANCE that declares the member template
// `tmpl` a pick materialises, when that class is a BASE of the
// RECEIVER's instance `outer` (`Base<int, long>` reached from
// `D<int, long>`). `tmpl` picked out of an instance's own class scope
// (the `Base<int, long>` clone a derived object inherits) belongs to
// that instance; `tmpl` picked out of a PRIMARY's class scope (a base
// walk that met the primary CB-211 records in `bases`, a
// using-declaration resolved in the primary) belongs to an instance of
// that primary among the receiver's bases — and WHICH one is a
// member-name-lookup question ([class.member.lookup]) with ONE answer
// or NONE: walking from the receiver, a class whose using-declaration
// names the member through an instance of the template
// (`using B<long>::operator+=;`) answers with the instance its
// qualifier NAMES and hides its own bases; otherwise every instance
// of the template among the bases (`class_template_base_instance_
// scopes` — all BaseSpecs, never the first) is a declaring class.
// Exactly one distinct instance is the answer; two (`DT<long> :
// B<char>, B<long>` with no using-declaration — ill-formed, the
// lookup is ambiguous — or a using-declaration this layer cannot
// spell next to a second instance), an instance not filed yet, or a
// clone of an instance the lookup does not reach, answer NULL: the
// caller keeps its outer, as before #2127 — a first match or a
// base-order preference would bind the body to the wrong subobject's
// class silently. Null too when `tmpl` belongs to the receiver's OWN
// class — in whatever guise: a user-written specialisation PATTERN
// (`template<> struct S<void>`) whose filed instance is the receiver
// is not a base, and its methods must stay with the instance the IR
// binds them to —, or to a non-template class.
static const Declaration* declaring_class_instance(
        SymbolTable& st, const Declaration* tmpl, const Declaration* outer) {
    const Scope* s = tmpl ? tmpl->owning_scope : nullptr;
    if (!s || s->kind != ScopeKind::Class) return nullptr;
    const Declaration* o = s->owning_decl;
    if (!o || !outer || !outer->is_specialization || o == outer) {
        return nullptr;
    }
    // `tmpl` is a member of the class `o` names: a filed instance (its
    // clone's scope) or a primary class template.
    const bool from_instance = o->is_specialization;
    if (from_instance && !(o->specialization_of && o->introduced_scope)) {
        return nullptr;
    }
    // The class template whose instances can declare `tmpl`, and the
    // TemplateParams wrapper its `introduced_scope` is re-pointed at.
    const Declaration* primary = from_instance ? o->specialization_of : o;
    const Scope* primary_params =
        from_instance ? primary->introduced_scope : s->parent;
    auto names_primary = [&](const Declaration* d) {
        return d && (d == primary
                     || (d->introduced_scope && primary_params
                         && d->introduced_scope == primary_params));
    };
    if (!from_instance && names_primary(outer->specialization_of)) {
        return nullptr;
    }
    std::vector<const Declaration*> found;
    bool unknown = false;
    auto note = [&](const Declaration* inst) {
        if (!inst || !inst->is_specialization || !inst->introduced_scope) {
            unknown = true;
            return;
        }
        if (std::find(found.begin(), found.end(), inst) == found.end()) {
            found.push_back(inst);
        }
    };
    std::vector<const Declaration*> level{outer};
    std::unordered_set<const Declaration*> visited{outer};
    for (int depth = 0; depth < 16 && !level.empty(); ++depth) {
        std::vector<const Declaration*> next;
        for (const Declaration* cur : level) {
            std::vector<Scope*> named;
            using_declared_instance_scopes(st, cur, tmpl->name, primary,
                                           named);
            if (!named.empty()) {
                for (const Scope* ns : named) note(ns->owning_decl);
                continue;
            }
            for (const Declaration* b : cur->bases) {
                if (!b) continue;
                if (b->is_specialization && names_primary(b->specialization_of)) {
                    note(b);
                    continue;
                }
                std::vector<Scope*> insts;
                class_template_base_instance_scopes(cur, b, insts);
                if (names_primary(b)) {
                    // An instance of the template declares the member
                    // itself; its own bases are hidden behind it.
                    if (insts.empty()) unknown = true;
                    for (const Scope* is : insts) note(is->owning_decl);
                    continue;
                }
                if (insts.empty()) {
                    if (visited.insert(b).second) next.push_back(b);
                }
                for (const Scope* is : insts) {
                    const Declaration* step = is->owning_decl;
                    if (step && visited.insert(step).second) {
                        next.push_back(step);
                    }
                }
            }
        }
        level = std::move(next);
    }
    if (unknown || found.size() != 1) return nullptr;
    if (from_instance && found.front() != o) return nullptr;
    return found.front();
}

const Declaration* materialise_pick_with_outer(
    PickResult& pick,
    const Declaration* outer_class_inst,
    SymbolTable& st,
    InstanceRegistry& registry,
    Diagnostics& diagnostics) {
    if (pick.concrete) return pick.concrete;
    if (pick.template_decl && pick.template_decl->template_decl_node) {
        // #2127 — the outer of a member template is the instance that
        // DECLARES it. Every caller names the RECEIVER's instance, which
        // for a member inherited from a class-template base (`D<int,
        // long>` reaching `Base<int, long>::operator=<T>`, directly or
        // through `using Base<Types...>::operator=;`) is the derived
        // class: the body's members (`v`) and the base's own
        // parameters were then looked up in the wrong class.
        if (const Declaration* own =
                declaring_class_instance(st, pick.template_decl,
                                         outer_class_inst)) {
            outer_class_inst = own;
        }
        // #1201 — same root, same question (see `materialise_pick`).
        // The outer instance binds the ENCLOSING class's parameters;
        // it does not make the picked member template's own deduced
        // arguments concrete.
        if (request_key_is_dependent(pick.template_mapping,
                                     pick.template_pack_mapping)) {
            return nullptr;
        }
        return instantiate_on_demand(
            *pick.template_decl->template_decl_node,
            pick.template_mapping,
            pick.template_pack_mapping,
            outer_class_inst,
            st, registry, diagnostics);
    }
    return nullptr;
}

// Filter out raw template Declarations from a candidate list. Used by
// callsites that don't (yet) support member-function or UDL templates
// — keeps pick_best in concrete-only mode for those paths.
std::vector<const Declaration*> drop_templates(
    const std::vector<const Declaration*>& in) {
    std::vector<const Declaration*> out;
    out.reserve(in.size());
    for (const Declaration* d : in) {
        if (!d->is_template) out.push_back(d);
    }
    return out;
}

// Run the slice-8 rank-and-tie-break selection over a candidate set
// and an arg vector. Returns a PickResult describing the winner. The
// caller materialises template wins via `instantiate_on_demand`.
// When the caller supplied `f<args>(call_args)` with explicit
// template args, previously-instantiated specs whose own
// `specialization_args` don't structurally match should be
// dropped — both `get<0>(t)` and `get<1>(t)` rank identically
// against the call args (each takes a `Wrap&`), so without
// filtering the spec set becomes ambiguous and pick_best returns
// nothing.
bool spec_args_match(const Declaration& spec, const Node& explicit_args, const target::TargetInfo& ti) {
    if (!spec.specialization_args) return false;
    const Node& spec_args = *spec.specialization_args;
    if (spec_args.kind != NodeKind::TemplateArgList) return false;
    if (explicit_args.kind != NodeKind::TemplateArgList) return false;
    if (spec_args.children.size() != explicit_args.children.size()) return false;
    // #1859 — STRUCTURAL equality is not identity: a local class of a
    // function template is one class per instance of its enclosing
    // function, so `cnt<Z*>()` in `f<int>` and in `f<char>` write the
    // same `Z*` text over two different `Z`s (keys `cnt<f<int>()::Z*>`
    // and `cnt<f<char>()::Z*>`). Compared by `types_equal` alone, the
    // first instance's bare-name alias matched the second call too and
    // swallowed it — `f<char>` called `f<int>`'s counter. The pin-aware
    // check (#1454) asks the canonical speller only when the pins
    // differ, so every other spec keeps its historical answer.
    for (std::size_t i = 0; i < spec_args.children.size(); ++i) {
        if (!types_equal_with_identity(*spec_args.children[i],
                                       *explicit_args.children[i], ti)) {
            return false;
        }
    }
    return true;
}

// Method ref-qualifier from the FuncDef's punct_id (recorded by the
// parser): Amp = `&`, LogicalAnd = `&&`, else none. CB-162.
enum class MemberRefQual { None, Lvalue, Rvalue };
MemberRefQual member_ref_qual(const Declaration* d) {
    if (!d || !d->ast_node) return MemberRefQual::None;
    if (d->ast_node->punct_id == PunctuatorId::Amp) return MemberRefQual::Lvalue;
    if (d->ast_node->punct_id == PunctuatorId::LogicalAnd) {
        return MemberRefQual::Rvalue;
    }
    return MemberRefQual::None;
}

// #2043 — the IMPLICIT OBJECT ARGUMENT of a member call
// ([over.match.funcs]/4-5): the receiver's cv and value category. A
// member-call ranker hands it to `pick_best`, which ranks it as the
// FIRST argument through `object_param_rank` — the one predicate for
// "may this member be called on this object, and how well does the
// object bind". Absent (null) for a non-member call.
struct ObjectArg {
    bool is_const = false;
    bool is_volatile = false;
    bool is_rvalue = false;
};
// [over.match.best]/2: a STATIC member has no implicit object
// parameter, and its (invented) one is neither better nor worse than
// any other candidate's — this sentinel compares EQUAL to every rank.
constexpr int kNoObjectIcs = -2;
int object_param_rank(const Declaration& d, const ObjectArg& obj);
bool expression_object_arg(const Node& recv, const Scope* scope,
                           ObjectArg& obj, SymbolTable* st, bool pointee = false);

bool variable_object_arg(const Declaration& var, const Scope* scope,
                         ObjectArg& obj, SymbolTable& st) {
    Node receiver;
    receiver.kind = NodeKind::NameRef;
    receiver.text = var.name;
    receiver.resolved_decl = &var;
    return expression_object_arg(receiver, scope, obj, &st);
}

// #2235 — a constructor (its own AST, or a ctor template's wrapped one).
bool is_ctor_decl(const Declaration& d) {
    const Node* n = d.ast_node;
    if (n && n->kind == NodeKind::TemplateDecl) n = template_wrapped_decl(*n);
    return n && (n->kind == NodeKind::CtorDef || n->kind == NodeKind::CtorDecl);
}

// [expr.type]/2: a non-class prvalue does not carry top-level cv from
// its function's declared return type. Reference and class results keep it.
const Node* conversion_call_result_type(const Node& declared, SymbolTable& st,
                                       const Scope* scope) {
    const Node* result = peel_type_alias_chain(&declared, st, scope, st.instance_registry());
    const Node* core = ast_helpers::peel_cv(result);
    if (core && (core->kind == NodeKind::BuiltinType || core->kind == NodeKind::PointerType
        || core->kind == NodeKind::MemberPointerType
        || enum_decl_of_type_node(core, true, st, scope))) return core;
    return result;
}

bool distinct_function_namespaces(const Declaration*, const Declaration*,
                                  const target::TargetInfo*);

PickResult pick_best(const std::vector<const Declaration*>& functions,
                      const std::vector<const Node*>& args,
                      SymbolTable& st,
                      const Scope* scope,
                      const Node* explicit_template_args = nullptr,
                      const InstanceRegistry* registry = nullptr,
                      PickProbe* probe = nullptr,
                      const ObjectArg* object = nullptr,
                      bool report_equal_sequences = false,
                      bool namespace_ambiguity_only = false) {
    PickResult none;
    if (functions.empty()) return none;
    // time6 — one ranking, one spelling per node (canonical_name.h).
    canonical::SpellMemoScope spell_memo;
    // time7 — the ranking (deduction, constraints, on-demand folds) runs
    // in contexts of its own: no operator site's memo reaches into it.
    OperandTypeMemoSuspend operand_memo_off;
    const int n_args = static_cast<int>(args.size());

    // #638 — infer each arg's type ONCE per call site and share the
    // result across candidates (see rank_args_vec's cache note).
    // Within one pick_best invocation nothing can change an arg's
    // inferred type between candidates, so this is purely a cost
    // transform: O(candidates × args) infer_type walks → O(args).
    // #1394 — when a probe is present the cache LIVES in it, so the
    // pin site reads the very types the ranker read (no second
    // `infer_type` walk, and no chance of the two disagreeing).
    std::vector<NodePtr> local_arg_types;
    std::vector<NodePtr>& cached_arg_types =
        probe ? probe->arg_types : local_arg_types;
    cached_arg_types.reserve(args.size());
    for (const Node* a : args) {
        // #971 — the registry is what names the receiver class of a
        // member call on a class-template INSTANCE, so a prvalue
        // argument (`r.begin()`) gets a real type instead of null and
        // the candidate can actually be ranked against it.
        cached_arg_types.push_back(
            a ? infer_operand_type(*a, st, scope, registry) : nullptr);
    }

    // Per-candidate scratch: rank for concretes; rank + mapping for
    // templates. Indexing into `template_state` is by candidate index
    // in `functions`, so we keep parallel structure here.
    struct Candidate {
        const Declaration* decl;
        int rank;                  // sum of per-argument conversion ranks
        std::vector<int> ranks;    // per-argument conversion ranks
        bool is_template;
        // Template-specific bits — populated only when is_template.
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> storage;
    };
    std::vector<Candidate> survivors;
    bool undecided = false;

    // Find pack position (if any) in a candidate's ParamList — pack
    // can be anywhere, not just trailing. Returns SIZE_MAX when no
    // pack is present.
    auto pack_position = [](const Declaration& d) -> std::size_t {
        if (!d.ast_node) return SIZE_MAX;
        const Node& nd = *d.ast_node;
        // #1821 — a constructor keeps its ParamList in slot 1.
        const bool ctor = nd.kind == NodeKind::CtorDef
                          || nd.kind == NodeKind::CtorDecl;
        if (!ctor && nd.kind != NodeKind::FuncDef
            && nd.kind != NodeKind::FuncDecl) return SIZE_MAX;
        const std::size_t pl_at = ctor ? 1 : 2;
        if (nd.children.size() <= pl_at) return SIZE_MAX;
        const Node& pl = *nd.children[pl_at];
        if (pl.kind != NodeKind::ParamList) return SIZE_MAX;
        std::size_t idx = 0;
        for (const auto& c : pl.children) {
            if (c->kind == NodeKind::ParamDecl) {
                if (c->is_pack) return idx;
                ++idx;
            }
        }
        return SIZE_MAX;
    };

    for (const Declaration* d : functions) {
        // A cached specialization is not an independent overload. Its
        // primary must deduce and validate this call, including used
        // default arguments; a previous f<int> cannot rescue f<double>
        // after SFINAE has removed the primary (#2267, #2210).
        if (d->is_specialization && d->specialization_of
            && std::find(functions.begin(), functions.end(),
                         d->specialization_of) != functions.end()) {
            continue;
        }
        // With explicit template args present, drop pre-existing
        // specs whose own template args don't match: those specs
        // were materialised for a different call site, and keeping
        // them turns the rank tier into a stalemate (every spec
        // ranks identically against the call args). The matching
        // spec — if one exists — stays in the running.
        // CB-200 residual — when the spec is an instantiated
        // function-template instance (no explicit `template<>` was
        // written in source), `specialization_args` is null but
        // the instance's NAME carries the substituted args (e.g.
        // `per_T_counter<int>`). Compare the call's mangled-with-
        // explicit-args spelling against the spec's name as a
        // canonical-spelling fallback. Without this, the
        // explicit-arg filter dropped every instantiated spec and
        // the picker resolved to "none"; bind_callsites' CB-184
        // fallback then suffix-matched the first matching IR
        // Function (often the wrong one — recursive inner
        // `any_cast<T>(&operand)` inside the value-form's body
        // landed on the pointer-form spec when both were
        // materialised under the same canonical name).
        if (explicit_template_args && d->is_specialization
            && !spec_args_match(*d, *explicit_template_args, st.target_info())) {
            continue;
        }
        // #2235 — a template-id callee names only TEMPLATES: a plain
        // function of the same name is no candidate for `f<int>(0)`
        // ([temp.arg.explicit]/4, [over.call.func]). Kept, it beat a
        // viable template on exact match (`int f(int)` vs
        // `template<class T, class U> int f(T)` for `f<int, int>(0)`)
        // and silenced the too-many-arguments verdict.
        // A CONSTRUCTOR is exempt: `A<int>(7)` is a functional cast whose
        // arguments belong to the CLASS template, not to the ctor.
        if (explicit_template_args && !d->is_template
            && !d->is_specialization && !is_ctor_decl(*d)) {
            continue;
        }
        const int pc = param_count(*d);
        if (pc < 0) continue;
        const int pc_min = param_count_min(*d);
        const std::size_t pack_pos = pack_position(*d);
        const bool variadic = (pack_pos != SIZE_MAX);
        if (variadic) {
            // head_count + tail_count = pc - 1 (everything but the
            // pack). The pack absorbs the remaining 0+ args.
            if (n_args < pc - 1) continue;
        } else {
            // Standard call shape: at least the non-defaulted params
            // must be provided; the rest fill in from their default
            // initializers at the call site. `lower_call_args` re-
            // attaches the defaulted init exprs in declaration order
            // for any trailing positions the caller omitted. A
            // trailing C-style `...` removes the upper bound.
            if (n_args < pc_min) continue;
            if (n_args > pc && !decl_has_c_ellipsis(*d)) continue;
        }
        // #1394 — past the arity gate: this candidate is one the
        // RANKER judged, so its refusal is about types, not shape.
        if (probe) ++probe->arity_matches;
        if (d->is_template) {
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            std::vector<int> ranks;
            bool braced_non_deduced_failure = false;
            int r = rank_template_candidate(*d, args, st, scope,
                                             explicit_template_args,
                                             mapping, pack_mapping, storage,
                                             &ranks, registry, &undecided,
                                             &braced_non_deduced_failure);
            if (r == kRankIncompat) {
                if (probe && braced_non_deduced_failure)
                    ++probe->braced_non_deduced;
                continue;
            }
            if (object) {
                const int o = object_param_rank(*d, *object);
                if (o == kRankIncompat) continue;
                ranks.insert(ranks.begin(), o);
                if (o > 0) r += o;
            }
            Candidate c;
            c.decl = d;
            c.rank = r;
            c.ranks = std::move(ranks);
            c.is_template = true;
            c.mapping = std::move(mapping);
            c.pack_mapping = std::move(pack_mapping);
            c.storage = std::move(storage);
            survivors.push_back(std::move(c));
        } else {
            // #1124 — [temp.constr.decl]/[over.match.viable]: a
            // NON-template function may carry a requires-clause too
            // (a member of a class template: `constexpr iterator
            // end() const requires (!same_as<Bound, …>)`). In an
            // INSTANCE that clause is already substituted, so it is
            // concrete and decidable here; an unsatisfied one makes
            // the candidate non-viable exactly as it does for a
            // template. Without this the pair
            // `end() requires C` / `end()` stayed two user-written
            // survivors, the tier partition had no tie-break for
            // them and the call resolved to NOTHING — every caller
            // then lowered untyped (`__end_fn::operator()` returned
            // a Placeholder, the repeat_view trap).
            // A still-DEPENDENT clause (the primary's own body) is
            // not decidable and is left alone: only the concrete
            // spelling is judged, which keeps this one-sided.
            if (d->constraint_expr
                && !tree_has_dependent_name_ref(*d->constraint_expr)) {
                ConstraintResult cr =
                    evaluate_constraint(*d->constraint_expr, {}, {}, st,
                                        scope);
                if (cr.undecided && std::getenv("CPPLET_DBG_CONSTRAINT")) {
                    std::fprintf(stderr, "[constraint] undecided member clause at %u:%u sat=%d\n",
                                 d->constraint_expr->start_loc.line,
                                 d->constraint_expr->start_loc.column, (int)cr.satisfied);
                }
                if (!cr.satisfied) continue;
            }
            std::vector<int> ranks;
            int r = rank_args_vec(*d, args, st, scope, &ranks,
                                   &cached_arg_types, registry, &undecided);
            if (r == kRankIncompat) continue;
            if (object) {
                const int o = object_param_rank(*d, *object);
                if (o == kRankIncompat) continue;
                ranks.insert(ranks.begin(), o);
                if (o > 0) r += o;
            }
            Candidate c;
            c.decl = d;
            c.rank = r;
            c.ranks = std::move(ranks);
            c.is_template = false;
            survivors.push_back(std::move(c));
        }
    }
    // #1394 — the VIABILITY half of the verdict: how many candidates
    // the ranker did not refuse. Zero here (with a non-zero arity
    // match) is "no candidate can accept these arguments"; anything
    // else that still returns no winner is a tie-break failure, which
    // is a different diagnosis and not this one's business.
    if (probe) {
        probe->viable = static_cast<int>(survivors.size());
        probe->undecided = undecided;
    }
    if (undecided || survivors.empty()) return none;

    // Top-level qualification of a directly bound reference is an
    // identity conversion. Its cv preference only orders two reference
    // bindings; it cannot cost a conversion against a value parameter.
    const std::size_t object_offset = object ? 1 : 0;
    std::vector<std::vector<char>> identity_refs(survivors.size());
    std::vector<std::vector<unsigned>> reference_quals(survivors.size());
    // 0 unknown, 1 value parameter, 2 reference, 3 temporary binding.
    std::vector<std::vector<int>> parameter_bindings(survivors.size());
    std::vector<std::vector<int>> binds(survivors.size());
    bool reference_comparison_refined = false;
    struct UserSequence {
        const Declaration* conversion = nullptr;
        int second_rank = kRankIncompat;
        NodePtr result_type;
        std::string specialization;
        const Declaration* target_class = nullptr;
        bool target_reference = false;
    };
    std::vector<std::vector<UserSequence>> user_sequences(survivors.size());
    for (std::size_t k = 0; k < survivors.size(); ++k) {
        const Candidate& c = survivors[k];
        user_sequences[k].resize(c.ranks.size());
        if (c.ranks.size() != args.size() + object_offset
            || pack_position(*c.decl) != SIZE_MAX || !c.decl->ast_node) continue;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (c.ranks[i + object_offset] != kRankUserConversion
                || !args[i] || !cached_arg_types[i]) continue;
            const Node* pt = param_type_at_node(*c.decl->ast_node, static_cast<int>(i));
            if (!pt) continue;
            NodePtr substituted;
            if (c.is_template) {
                auto sub = substitute(*pt, c.mapping, c.pack_mapping, st.target_info());
                if (!sub.ok || !sub.tree) continue;
                substituted = std::move(sub.tree);
                pt = substituted.get();
            }
            pt = peel_type_alias_chain(pt, st, c.decl->owning_scope, registry);
            if (!pt) continue;
            const Node& at = *cached_arg_types[i];
            const Declaration* from = class_decl_for_type(at, st, scope, registry);
            const Declaration* to = class_decl_for_type(*pt, st, c.decl->owning_scope, registry);
            const auto cat = arg_category(*args[i], &at, st, scope);
            if (cat == refbind::Category::Unknown) continue;
            UserSequence& seq = user_sequences[k][i + object_offset];
            const ProbeRefShape ps = probe_ref_shape(*pt);
            seq.target_class = to;
            seq.target_reference = ps.is_ref;
            (void)user_conversion_exists(at, from, *pt, to, st, scope,
                cat == refbind::Category::LValue, (top_cv_quals(at) & kCvConst) != 0,
                ps.is_ref && !ps.is_rvalue_ref && !ps.is_const, false,
                &seq.conversion, false, &seq.second_rank, &seq.result_type, &seq.specialization);
            if (seq.conversion && seq.conversion->ast_node && !seq.result_type) {
                const Node& conv = *seq.conversion->ast_node;
                const Node* result = (conv.kind == NodeKind::CtorDef || conv.kind == NodeKind::CtorDecl)
                    ? refbind::peel_ref_and_cv(pt)
                    : (conv.children.empty() ? nullptr : conv.children[0].get());
                if (result) {
                    result = conversion_call_result_type(*result, st, seq.conversion->owning_scope);
                    if (result) seq.result_type = deep_copy(*result);
                }
            }
        }
    }

    for (std::size_t k = 0; k < survivors.size(); ++k) {
        const Candidate& c = survivors[k];
        if (c.ranks.size() != args.size() + object_offset
            || pack_position(*c.decl) != SIZE_MAX || !c.decl->ast_node) continue;
        identity_refs[k].assign(c.ranks.size(), 0);
        reference_quals[k].assign(c.ranks.size(), 0);
        parameter_bindings[k].assign(c.ranks.size(), 0);
        for (std::size_t i = 0; i < args.size(); ++i) {
            const UserSequence& sequence = user_sequences[k][i + object_offset];
            if (!args[i] || !cached_arg_types[i]
                || (c.ranks[i + object_offset] > kRankCvAdjust && !sequence.result_type)) continue;
            const Node* pt = param_type_at_node(*c.decl->ast_node, static_cast<int>(i));
            if (!pt) continue;
            NodePtr substituted;
            if (c.is_template) {
                SubstitutionResult sub = substitute(*pt, c.mapping, c.pack_mapping,
                                                    st.target_info());
                if (!sub.ok || !sub.tree) continue;
                substituted = std::move(sub.tree);
                pt = substituted.get();
            }
            pt = ast_helpers::peel_cv(peel_type_alias_chain(
                pt, st, c.decl->owning_scope, registry));
            if (!pt) continue;
            if (pt->kind != NodeKind::ReferenceType) {
                parameter_bindings[k][i + object_offset] = 1;
                continue;
            }
            parameter_bindings[k][i + object_offset] = 2;
            if (pt->children.empty() || !pt->children[0]) continue;
            const Node& at = sequence.result_type ? *sequence.result_type : *cached_arg_types[i];
            refbind::Category category = arg_category(*args[i], &at, st, scope);
            if (sequence.result_type) {
                const auto result = value_category::return_type_category(&at);
                category = result == value_category::OpCallCategory::LValue ? refbind::Category::LValue
                    : result == value_category::OpCallCategory::XValue ? refbind::Category::XValue
                    : refbind::Category::PRValue;
            }
            const refbind::Result binding = refbind::ref_binding(
                at, top_cv_quals(at), category,
                *pt, st, scope, c.decl->owning_scope, true);
            if (binding.verdict == refbind::Verdict::ViaTemporary)
                parameter_bindings[k][i + object_offset] = 3;
            if (binding.verdict != refbind::Verdict::Direct) continue;
            const Node* a = list_type_core(&at, st, scope, registry);
            const Node* b = list_type_core(pt->children[0].get(), st,
                                           c.decl->owning_scope, registry);
            if (a && b && (types_equal_with_identity(*a, *b, st.target_info())
                          || same_canonical_type(*a, *b, st.target_info()))) {
                identity_refs[k][i + object_offset] = 1;
                reference_quals[k][i + object_offset] = top_cv_quals(*pt->children[0]);
            }
        }
    }

    // #994 #1958 — [over.ics.rank]/3.2.3: of two reference
    // bindings of an RVALUE argument, the one binding an rvalue
    // reference is the better conversion sequence. The integer ranks
    // cannot carry it — the rule compares two REFERENCE bindings only,
    // and a tick on `const T&` would also make it lose to a by-value
    // `T` or to a template, where the standard sees two identities —
    // so it is applied here, as a refinement of rank EQUALITY: a
    // candidate whose per-argument ranks equal another's everywhere and
    // which loses this test at some argument while winning it at none
    // is not the best function and leaves the set. Before this
    // `f(const S&)` and `f(const S&&)` tied for a const xvalue and the
    // first declared won; between the two TEMPLATES `cc(const T&)` /
    // `cc(const T&&)` partial ordering ([temp.deduct.partial]/9) then
    // picked the lvalue one, which only runs when the sequences are
    // indistinguishable. Only PROVABLE rvalues
    // (`is_rvalue_expr_shape_proven`) and only parameters whose
    // reference kind deduction's own reader names
    // (`reference_param_kind`) take part; a forwarding reference under
    // explicit template arguments, a pack, an alias it cannot read and
    // every other shape keep the historical tie.
    if (survivors.size() > 1) {
        std::vector<char> rvalue_arg(args.size(), 0);
        bool any_rvalue = false;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (args[i] && value_category::is_rvalue_expr_shape_proven(*args[i])) {
                rvalue_arg[i] = 1;
                any_rvalue = true;
            }
        }
        // refbind S1 — the same rule for an argument that binds through
        // a TEMPORARY: a `T&&` the predicate reads as ViaTemporary
        // (`long&&` from an `int` lvalue) binds an rvalue — the
        // temporary — so against an lvalue reference of the same rank
        // (`const long&`, also a temporary) it is the better binding.
        // Asked only of a NON-template candidate's concrete `&&`
        // parameter; every other shape stays "not read". Without it the
        // two tied and the call was ambiguous (or fell to the IR
        // re-pick), where g++ picks the `&&` overload.
        const std::size_t off_t = object ? 1 : 0;
        std::vector<std::vector<char>> temp_rref(survivors.size());
        bool any_temp = false;
        for (std::size_t k = 0; k < survivors.size(); ++k) {
            const Candidate& c = survivors[k];
            if (c.is_template || c.ranks.size() != args.size() + off_t) {
                continue;
            }
            const Node* fn = c.decl->ast_node;
            if (!fn || pack_position(*c.decl) != SIZE_MAX) continue;
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (rvalue_arg[i] || !args[i]
                    || i >= cached_arg_types.size() || !cached_arg_types[i]) {
                    continue;
                }
                const Node* pt = param_type_at_node(*fn, static_cast<int>(i));
                if (!pt || pt->kind != NodeKind::ReferenceType
                    || pt->punct_id != PunctuatorId::LogicalAnd
                    || pt->children.empty() || !is_concrete_referent(*pt)) {
                    continue;
                }
                const Node& at = *cached_arg_types[i];
                const refbind::Result rbr = refbind::ref_binding(
                    at, top_cv_quals(at), arg_category(*args[i], &at, st, scope),
                    *pt, st, scope, c.decl->owning_scope, /*allow_udc=*/true);
                if (rbr.verdict != refbind::Verdict::ViaTemporary) continue;
                if (temp_rref[k].empty()) temp_rref[k].assign(args.size(), 0);
                temp_rref[k][i] = 1;
                any_temp = true;
            }
        }
        if (any_temp) {
            for (std::size_t i = 0; i < args.size(); ++i) {
                for (std::size_t k = 0; k < survivors.size(); ++k) {
                    if (!temp_rref[k].empty() && temp_rref[k][i]) {
                        rvalue_arg[i] = 2;   // read below, as a temporary
                        break;
                    }
                }
            }
        }
        if (any_rvalue || any_temp) {
            const std::size_t off = object ? 1 : 0;
            // +1 rvalue reference, -1 lvalue reference, 0 not read.
            for (std::size_t k = 0; k < survivors.size(); ++k) {
                const Candidate& c = survivors[k];
                if (c.ranks.size() != args.size() + off) continue;
                const Node* td = c.is_template ? c.decl->template_decl_node
                                               : nullptr;
                const Node* fn = td ? template_wrapped_decl(*td)
                                    : c.decl->ast_node;
                if (!fn || pack_position(*c.decl) != SIZE_MAX) continue;
                std::vector<int>& b = binds[k];
                b.assign(args.size(), 0);
                for (std::size_t i = 0; i < args.size(); ++i) {
                    if (!rvalue_arg[i]) continue;
                    const Node* pt = param_type_at_node(*fn, static_cast<int>(i));
                    if (!pt) continue;
                    if (rvalue_arg[i] == 2) {
                        // A temporary-bound argument: +1 only for the
                        // `&&` the predicate read as ViaTemporary, -1
                        // for a non-template lvalue reference.
                        if (!temp_rref[k].empty() && temp_rref[k][i]) {
                            b[i] = 1;
                        } else if (!td && reference_param_kind(nullptr, *pt)
                                              == ReferenceParamKind::LValue) {
                            b[i] = -1;
                        }
                        continue;
                    }
                    switch (reference_param_kind(td, *pt)) {
                        case ReferenceParamKind::LValue:     b[i] = -1; break;
                        case ReferenceParamKind::RValue:     b[i] = 1;  break;
                        case ReferenceParamKind::Forwarding:
                            b[i] = explicit_template_args ? 0 : 1;
                            break;
                        default: break;
                    }
                }
            }
        }
    }

    // Compare each argument once, including qualification and reference
    // binding tie-breaks. A benefit at one position cannot cancel a loss
    // at another; only undominated candidates reach template tie-breaks.
    auto compare_ics = [&](std::size_t a, std::size_t b, std::size_t pos) {
        int x = survivors[a].ranks[pos], y = survivors[b].ranks[pos];
        const int old_order = x == y ? 0 : (x < y ? -1 : 1);
        if (x == kNoObjectIcs || y == kNoObjectIcs) return 0;
        const bool both_user = x == kRankUserConversion && y == kRankUserConversion;
        if (both_user) {
            const UserSequence& as = user_sequences[a][pos];
            const UserSequence& bs = user_sequences[b][pos];
            // [over.ics.rank]/3.3: different user conversions cannot be
            // ordered by the reference binding of their result.
            if (!as.conversion || !bs.conversion) return 0;
            reference_comparison_refined = true;
            if (as.conversion != bs.conversion || as.specialization != bs.specialization) return 0;
            // Preserve exact-match qualification refinements; numerical
            // conversion sub-bands still belong to a single standard rank.
            const Scope* result_scope = as.conversion->owning_scope;
            const Node* result = as.result_type
                ? list_type_core(as.result_type.get(), st, result_scope, registry) : nullptr;
            const bool numeric = result && (result->kind == NodeKind::BuiltinType
                || enum_decl_of_type_node(result, true, st, result_scope));
            x = numeric && as.second_rank >= kRankPromotion
                ? (as.second_rank / 10) * 10 : as.second_rank;
            y = numeric && bs.second_rank >= kRankPromotion
                ? (bs.second_rank / 10) * 10 : bs.second_rank;
            if (as.target_class && bs.target_class && as.target_class != bs.target_class) {
                if (semantics::derived_to_base_convertible(as.target_class, bs.target_class)) return -1;
                if (semantics::derived_to_base_convertible(bs.target_class, as.target_class)) return 1;
            }
            // Slicing to B and binding const B& from the same D result
            // have indistinguishable derived-to-base sequences. The cv
            // preference only compares two reference bindings to B.
            if (as.target_class && as.target_class == bs.target_class
                && as.target_reference != bs.target_reference
                && x >= kRankConversion && x < kRankUserConversion
                && y >= kRankConversion && y < kRankUserConversion)
                x = y = kRankConversion;
        }
        if (object && pos == 0) {
            const Declaration* ad = survivors[a].decl;
            const Declaration* bd = survivors[b].decl;
            const unsigned aq = (ad->is_const_method ? 1u : 0u)
                | (ad->ast_node && ad->ast_node->is_volatile_method ? 2u : 0u);
            const unsigned bq = (bd->is_const_method ? 1u : 0u)
                | (bd->ast_node && bd->ast_node->is_volatile_method ? 2u : 0u);
            if (aq != bq && (aq & ~bq) && (bq & ~aq)) {
                reference_comparison_refined = true;
                const auto ar = member_ref_qual(ad), br = member_ref_qual(bd);
                if (object->is_rvalue && ar != br
                    && ar != MemberRefQual::None && br != MemberRefQual::None)
                    return ar == MemberRefQual::Rvalue ? -1 : 1;
                return 0;
            }
        }
        const bool ax = !identity_refs[a].empty() && identity_refs[a][pos]
            && (both_user || survivors[a].ranks[pos] != kRankUserConversion);
        const bool bx = !identity_refs[b].empty() && identity_refs[b][pos]
            && (both_user || survivors[b].ranks[pos] != kRankUserConversion);
        if (ax && bx) {
            const unsigned aq = reference_quals[a][pos], bq = reference_quals[b][pos];
            x = y = kRankExact;
            if (aq != bq) {
                // #2367: const and volatile are incomparable sets.
                // An unchanged numerical tie must still retain the
                // ambiguity instead of the legacy declaration-order pick.
                if ((aq & ~bq) && (bq & ~aq)) reference_comparison_refined = true;
                if ((aq & ~bq) == 0) y = kRankCvAdjust;
                if ((bq & ~aq) == 0) x = kRankCvAdjust;
            }
        } else {
            const int ap = parameter_bindings[a].empty() ? 0 : parameter_bindings[a][pos];
            const int bp = parameter_bindings[b].empty() ? 0 : parameter_bindings[b][pos];
            if (ax && (bp == 1 || bp == 3)) x = kRankExact;
            if (bx && (ap == 1 || ap == 3)) y = kRankExact;
        }
        const int normalized_order = x == y ? 0 : (x < y ? -1 : 1);
        if (normalized_order != old_order) reference_comparison_refined = true;
        if (x != y) return normalized_order;
        if (pos >= object_offset && !binds[a].empty() && !binds[b].empty()) {
            const int ar = binds[a][pos - object_offset];
            const int br = binds[b][pos - object_offset];
            if (ar && br && ar != br) return ar > br ? -1 : 1;
        }
        return 0;
    };
    auto conv_dominates = [&](std::size_t a, std::size_t b) {
        if (survivors[a].ranks.size() != survivors[b].ranks.size()
            || survivors[a].ranks.empty()) return false;
        bool better = false;
        for (std::size_t pos = 0; pos < survivors[a].ranks.size(); ++pos) {
            const int order = compare_ics(a, b, pos);
            if (order > 0) return false;
            better |= order < 0;
        }
        return better;
    };
    std::vector<std::size_t> maximal;
    for (std::size_t i = 0; i < survivors.size(); ++i) {
        bool dominated = false;
        for (std::size_t j = 0; j < survivors.size(); ++j) {
            if (i != j && conv_dominates(j, i)) { dominated = true; break; }
        }
        if (!dominated) maximal.push_back(i);
    }
    // Namespace unions can prove two different entities tied even when
    // same-namespace redeclarations have not yet been fully normalized.
    // The latter alone are not evidence of an ambiguous call (#2233).
    bool distinct_namespace_tie = false;
    if (namespace_ambiguity_only) {
        for (std::size_t a = 0; a + 1 < maximal.size(); ++a)
            for (std::size_t b = a + 1; b < maximal.size(); ++b)
                distinct_namespace_tie |= distinct_function_namespaces(
                    survivors[maximal[a]].decl, survivors[maximal[b]].decl,
                    &st.target_info());
        if (probe) probe->namespace_ambiguity = distinct_namespace_tie;
    }
    for (std::size_t a = 0; a + 1 < maximal.size(); ++a) {
        for (std::size_t b = a + 1; b < maximal.size(); ++b) {
            const auto& ra = survivors[maximal[a]].ranks;
            const auto& rb = survivors[maximal[b]].ranks;
            if (ra.size() != rb.size()) continue;
            for (std::size_t pos = 0; pos < ra.size(); ++pos) {
                if (compare_ics(maximal[a], maximal[b], pos) != 0) {
                    if (probe) {
                        probe->ambiguous = true;
                        probe->reference_ambiguity = reference_comparison_refined;
                    }
                    return none;
                }
            }
        }
    }
    std::vector<Candidate> maximal_candidates;
    for (std::size_t k : maximal) maximal_candidates.push_back(std::move(survivors[k]));
    survivors = std::move(maximal_candidates);

    // Partition best-rank survivors. Order of preference:
    //   1) user-written concrete decl (highest priority).
    //   2) instantiated specialization concrete decl.
    //   3) raw template — to be materialised by the caller.
    // The user-written-vs-specialization preference mirrors
    // slice-7's behaviour. Templates participate as a third tier so
    // that an explicit non-template overload wins ties cleanly.
    std::vector<std::size_t> user_written;
    std::vector<std::size_t> specializations;
    std::vector<std::size_t> templates;
    for (std::size_t i = 0; i < survivors.size(); ++i) {
        if (survivors[i].is_template) templates.push_back(i);
        else if (survivors[i].decl->is_specialization) specializations.push_back(i);
        else user_written.push_back(i);
    }

    auto make_concrete = [](const Candidate& c) {
        PickResult r;
        r.concrete = c.decl;
        return r;
    };
    auto make_template = [](Candidate& c) {
        PickResult r;
        r.template_decl = c.decl;
        r.template_mapping = std::move(c.mapping);
        r.template_pack_mapping = std::move(c.pack_mapping);
        r.mapping_storage = std::move(c.storage);
        return r;
    };

    if (user_written.size() == 1) {
        return make_concrete(survivors[user_written.front()]);
    }
    if (user_written.size() > 1) {
        // #1124 — the same constraint tie-break tier 5 already runs
        // for templates, for NON-template candidates: two members of
        // a class-template instance can have the identical signature
        // and differ only in their (already substituted)
        // requires-clause, and [temp.constr.order] makes the more
        // constrained one the winner. Unconstrained candidates carry
        // a null `constraint_expr`, which `is_more_constrained`
        // reads as the empty atom set, so "constrained beats
        // unconstrained" needs no special case. No unique dominator
        // → fall through to the existing tiers, i.e. unchanged.
        const SubstitutionMap kNoMap;
        const SubstitutionPackMap kNoPacks;
        std::size_t cwinner = SIZE_MAX;
        for (std::size_t a : user_written) {
            bool dominates_all_others = true;
            for (std::size_t b : user_written) {
                if (a == b) continue;
                if (!is_more_constrained(survivors[a].decl->constraint_expr,
                                         kNoMap, kNoPacks,
                                         survivors[b].decl->constraint_expr,
                                         kNoMap, kNoPacks, st, scope)) {
                    dominates_all_others = false;
                    break;
                }
            }
            if (dominates_all_others) {
                if (cwinner != SIZE_MAX) { cwinner = SIZE_MAX; break; }
                cwinner = a;
            }
        }
        if (cwinner != SIZE_MAX) {
            return make_concrete(survivors[cwinner]);
        }
        if ((reference_comparison_refined || report_equal_sequences) && probe) {
            bool unconstrained = true;
            for (std::size_t k : user_written)
                unconstrained &= !survivors[k].decl->constraint_expr;
            if (unconstrained && (reference_comparison_refined
                || !namespace_ambiguity_only || distinct_namespace_tie)) {
                probe->ambiguous = true;
                probe->reference_ambiguity = reference_comparison_refined;
                return none;
            }
        }
    }
    // B2 (#1855 H3) — an already-materialised instance is not a
    // candidate of its own ([temp.over]/1: the candidate is the
    // template's specialization, ranked AS that template). So it may
    // not short-cut partial ordering: when a template that ties with it
    // is more specialized for this call than the instance's own
    // primary, the instance stands aside and the template tier below
    // decides. `f(p, 3)` instantiating `f<int*&>(T&&, int = 0)` must
    // not then capture a later `f(p)` that `f(T*)` wins.
    // Each instance is judged alone, so two earlier calls that left an
    // instance of EACH template behind keep only the one whose primary
    // nothing outranks.
    if (user_written.empty() && !specializations.empty()
        && !templates.empty()) {
        auto outranked = [&](std::size_t si) {
            // Only an IMPLICIT instance left behind by an earlier call
            // stands aside. When the instance's primary has a
            // user-written explicit specialization, the instance may BE
            // that specialization's body (`template<> int f<int>(int*)`
            // materialised through the primary), and the primary it is
            // filed under is the FIRST arity-matching template, not the
            // one its signature specializes (scope_builder.cpp
            // "pragmatic placeholder") — so judging it by that primary
            // would drop the user's body. Such an instance keeps the
            // old tier.
            const Declaration* prim = survivors[si].decl->specialization_of;
            if (prim && !st.specializations_of(prim).empty()) return false;
            const Node* prim_td = prim ? prim->template_decl_node : nullptr;
            if (!prim_td) return false;
            for (std::size_t t : templates) {
                const Node* td_t = survivors[t].decl->template_decl_node;
                if (!td_t || td_t == prim_td) continue;
                if (is_more_specialized(*td_t, *prim_td, st.target_info(),
                                        static_cast<std::size_t>(n_args))) {
                    return true;
                }
            }
            return false;
        };
        std::vector<std::size_t> kept;
        for (std::size_t si : specializations) {
            if (!outranked(si)) kept.push_back(si);
        }
        specializations = std::move(kept);
    }
    if (user_written.empty() && specializations.size() == 1) {
        return make_concrete(survivors[specializations.front()]);
    }
    if (user_written.empty() && specializations.empty()) {
        if (templates.size() == 1) {
            return make_template(survivors[templates.front()]);
        }
        if (templates.size() > 1) {
            // Partial-ordering tie-break ([temp.func.order]): pick the
            // unique most-specialised template. Iterate looking for an
            // index `i` such that for every other index `j`,
            // `is_more_specialized(template_i, template_j, st.target_info())` holds.
            // If exactly one such index exists → winner. Otherwise
            // truly ambiguous; leave unresolved.
            std::size_t winner = SIZE_MAX;
            for (std::size_t a : templates) {
                const Node* td_a = survivors[a].decl->template_decl_node;
                if (!td_a) continue;
                bool dominates_all_others = true;
                for (std::size_t b : templates) {
                    if (a == b) continue;
                    const Node* td_b = survivors[b].decl->template_decl_node;
                    // B2 — order on the parameters the call has
                    // arguments for ([temp.deduct.partial]/3.1);
                    // `n_args` excludes the object of a member call.
                    if (!td_b
                        || !is_more_specialized(
                               *td_a, *td_b, st.target_info(),
                               static_cast<std::size_t>(n_args))) {
                        dominates_all_others = false;
                        break;
                    }
                }
                if (dominates_all_others) {
                    if (winner != SIZE_MAX) {
                        // Two templates each dominate everyone else —
                        // impossible per strict ordering, but bail
                        // defensively to keep the picker total.
                        return none;
                    }
                    winner = a;
                }
            }
            if (winner != SIZE_MAX) {
                return make_template(survivors[winner]);
            }
            // Tier 5 — constraint-based tie-break. Patterns are
            // equally specialised; consult constraints. A candidate
            // wins if its atomic-conjunct set is a strict superset of
            // every other candidate's. "Constrained beats
            // unconstrained" falls out for free because the latter's
            // atom set is empty.
            std::size_t cwinner = SIZE_MAX;
            for (std::size_t a : templates) {
                bool dominates_all_others = true;
                for (std::size_t b : templates) {
                    if (a == b) continue;
                    if (!is_more_constrained(
                            survivors[a].decl->constraint_expr,
                            survivors[a].mapping, survivors[a].pack_mapping,
                            survivors[b].decl->constraint_expr,
                            survivors[b].mapping, survivors[b].pack_mapping,
                            st, scope)) {
                        dominates_all_others = false;
                        break;
                    }
                }
                if (dominates_all_others) {
                    if (cwinner != SIZE_MAX) return none;
                    cwinner = a;
                }
            }
            if (cwinner != SIZE_MAX) {
                return make_template(survivors[cwinner]);
            }
            // refbind S2 — no tie-break decided and partial ordering
            // PROVED every pair of the tied templates equivalent (each
            // at least as specialised as the other, no /11 pack rule):
            // the call is ambiguous ([over.match.best]/2), not merely
            // undecided. Said so on the probe — the member-call path
            // diagnoses it like a crossing pair instead of leaving the
            // call to the IR's name-based re-pick, which may run a
            // candidate the ranker refused (`x.g(d)` with `g(U)`,
            // `g(U&&)` and a non-viable `g(P&&)` ran `g(P&&)`). Only
            // UNCONSTRAINED templates: a constraint pair the subsumption
            // reader cannot order is not a proof.
            bool proved_tie = probe != nullptr;
            for (std::size_t a : templates) {
                if (!proved_tie) break;
                const Declaration* da = survivors[a].decl;
                if (da->constraint_expr || !da->template_decl_node) {
                    proved_tie = false;
                    break;
                }
                for (std::size_t b : templates) {
                    if (b <= a) continue;
                    const Node* td_b = survivors[b].decl->template_decl_node;
                    if (!td_b || !partial_order_equivalent(
                                     *da->template_decl_node, *td_b, st.target_info(),
                                     static_cast<std::size_t>(n_args))) {
                        proved_tie = false;
                        break;
                    }
                }
            }
            if (proved_tie) probe->ambiguous = true;
        }
    }
    return none;
}

const Node* list_type_core(const Node* t, SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry) {
    for (unsigned depth = 0; t && depth < 32; ++depth) {
        const Node* reduced = peel_type_alias_chain(t, st, scope, registry);
        if (reduced != t) { t = reduced; continue; }
        if ((t->kind == NodeKind::QualifiedType
             || t->kind == NodeKind::ReferenceType) && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        return t;
    }
    return nullptr;
}

// Narrowing is a property of the denoted types, including aliases in
// aggregate fields and constructor parameters. Keep each type's lookup scope.
bool list_element_narrows(const Node& arg, const Node& source,
                         const Node& target, SymbolTable& st,
                         const Scope* scope, const Scope* target_scope,
                         const InstanceRegistry* registry) {
    if (tree_has_dependent_name_ref(source)
        || tree_has_dependent_name_ref(target)) return false;
    const Node* from = list_type_core(&source, st, scope, registry);
    const Node* to = list_type_core(&target, st, target_scope, registry);
    return from && to
        && list_conversion_provably_narrows(arg, *from, *to, st, scope);
}

const Node* initializer_list_element(const Node& type, SymbolTable& st,
                                    const Scope* scope,
                                    const InstanceRegistry* registry) {
    const Node* t = list_type_core(&type, st, scope, registry);
    if (!t) return nullptr;
    const Node* tid = t;
    if (tid->kind == NodeKind::QualifiedName && !tid->children.empty())
        tid = tid->children.back().get();
    if (!tid || tid->kind != NodeKind::TemplateId || tid->children.size() != 2
        || !tid->children[0] || !tid->children[1]
        || tid->children[1]->children.size() != 1) return nullptr;
    const Declaration* primary = resolve_class_decl(*tid->children[0], st, scope);
    if (!primary) primary = tid->children[0]->resolved_decl;
    return is_std_initializer_list_template(primary, st)
        ? tid->children[1]->children[0].get() : nullptr;
}

ListConversion list_conversion(const Node& list, const Node& target,
                               SymbolTable& st, const Scope* scope,
                               const Scope* target_scope,
                               const InstanceRegistry* registry) {
    if (!registry) registry = st.instance_registry();
    static thread_local unsigned depth = 0;
    ListConversion unknown;
    unknown.known = false;
    if (depth >= 24 || tree_has_dependent_name_ref(target)) return unknown;
    struct DepthGuard {
        unsigned& value;
        explicit DepthGuard(unsigned& v) : value(v) { ++value; }
        ~DepthGuard() { --value; }
    } guard(depth);
    const Node* t = &target;
    for (unsigned peel = 0; t && peel < 32; ++peel) {
        const Node* alias = peel_type_alias_chain(t, st, target_scope, registry);
        if (alias != t) { t = alias; continue; }
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        break;
    }
    if (!t) return unknown;
    if (t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        // A single expression can bind directly; otherwise list-initialize
        // a temporary, which cannot bind a non-const lvalue reference.
        if (list.children.size() == 1 && list.children[0]
            && list.children[0]->kind != NodeKind::InitList) {
            NodePtr source = infer_operand_type(*list.children[0], st, scope, registry);
            if (source && (list_type_core(t, st, target_scope, registry)->kind != NodeKind::ArrayType
                || list_type_core(source.get(), st, scope, registry)->kind == NodeKind::ArrayType)) {
                const int rank = conversion_rank(*source, *t, st, scope,
                    target_scope, false,
                    arg_category(*list.children[0], source.get(), st, scope));
                if (rank != kRankIncompat && rank < kRankUserConversion) {
                    ListConversion result;
                    result.rank = rank;
                    if (list_element_narrows(*list.children[0], *source, *t, st,
                            scope, target_scope, registry))
                        result.error = "narrowing conversion in a braced argument";
                    return result;
                }
            }
        }
        const Node* referred = t->children[0].get();
        bool is_const = false, is_volatile = false;
        const Node* cv = peel_type_alias_chain(referred, st, target_scope, registry);
        while (cv && (cv->kind == NodeKind::QualifiedType || cv->kind == NodeKind::ArrayType) && !cv->children.empty()) {
            is_const |= cv->keyword_id == KeywordId::Const;
            is_volatile |= cv->keyword_id == KeywordId::Volatile;
            cv = cv->children[0].get();
        }
        if (t->punct_id != PunctuatorId::LogicalAnd && (!is_const || is_volatile))
            return ListConversion{};
        return list_conversion(list, *referred, st, scope, target_scope, registry);
    }
    const Node* core = list_type_core(t, st, target_scope, registry);
    if (!core) return unknown;
    t = core;
    auto element = [&](const Node& arg, const Node& param,
                       const Scope* ps) -> ListConversion {
        if (arg.kind == NodeKind::InitList)
            return list_conversion(arg, param, st, scope, ps, registry);
        const Node* parameter_core = list_type_core(&param, st, ps, registry);
        if (arg.kind == NodeKind::StringLit && parameter_core && parameter_core->kind == NodeKind::ArrayType)
            return unknown;
        NodePtr source = infer_operand_type(arg, st, scope, registry);
        if (!source) return unknown;
        const Node* a = source.get();
        const Node* p = &param;
        by_value_param_views(a, p);
        ListConversion result;
        result.rank = conversion_rank(*a, *p, st, scope, ps, true,
            arg_category(arg, source.get(), st, scope));
        if (class_decl_for_type(*p, st, ps, registry)
            && (result.rank == kRankIncompat
                || !class_decl_for_type(*a, st, scope, registry)))
            return copy_class_conversion(arg, *p, st, scope, ps, registry);
        if (result.rank != kRankIncompat
            && list_element_narrows(arg, *a, *p, st, scope, ps, registry))
            result.error = "narrowing conversion in a braced argument";
        return result;
    };
    if (const Node* elem = initializer_list_element(*t, st, target_scope, registry)) {
        ListConversion result;
        result.rank = kRankExact;
        for (const auto& a : list.children) {
            if (!a) return unknown;
            const ListConversion next = element(*a, *elem, target_scope);
            if (!next.known || next.rank == kRankIncompat) return next;
            result.rank = std::max(result.rank, next.rank);
            if (next.error) result.error = next.error;
        }
        return result;
    }
    if (t->kind == NodeKind::ArrayType) {
        // [dcl.init.aggr]: consume clauses at each array dimension. Explicit
        // braces end that subarray; unbraced clauses continue through it.
        auto consume = [&](auto&& self, const Node& array, const Node& clauses,
                           std::size_t& pos) -> ListConversion {
            if (array.children.empty() || !array.children[0]) return unknown;
            const Node* elem = list_type_core(array.children[0].get(), st, target_scope, registry);
            if (!elem) return unknown;
            std::optional<std::int64_t> extent;
            if (array.children.size() > 1 && array.children[1]) {
                extent = semantics::nttp_value(*array.children[1], st.target_info());
                if (!extent || *extent < 0) return unknown;
            }
            ListConversion result;
            result.rank = kRankExact;
            std::size_t count = 0;
            while (pos < clauses.children.size() && (!extent || count < static_cast<std::size_t>(*extent))) {
                const Node* arg = clauses.children[pos].get();
                if (!arg || arg->kind == NodeKind::PackExpansion || arg->kind == NodeKind::DesignatedInit)
                    return unknown;
                // String initialization and class-aggregate appertainment have
                // separate rules; an unmodelled clause never proves excess.
                if (arg->kind == NodeKind::StringLit) return unknown;
                ListConversion next;
                if (elem->kind == NodeKind::ArrayType && arg->kind != NodeKind::InitList) {
                    const std::size_t before = pos;
                    next = self(self, *elem, clauses, pos);
                    if (pos == before) return unknown;
                } else {
                    const Declaration* ec = class_decl_for_type(*elem, st, target_scope, registry);
                    if (ec && semantics::is_aggregate_class(ec) && arg->kind != NodeKind::InitList) {
                        NodePtr source = infer_operand_type(*arg, st, scope, registry);
                        if (!source || class_decl_for_type(*source, st, scope, registry) != ec) return unknown;
                    }
                    ++pos;
                    next = element(*arg, *array.children[0], target_scope);
                }
                if (!next.known || next.rank == kRankIncompat || next.error) return next;
                result.rank = std::max(result.rank, next.rank);
                ++count;
            }
            if (extent && count < static_cast<std::size_t>(*extent)) {
                Node empty;
                empty.kind = NodeKind::InitList;
                const ListConversion tail = element(empty, *array.children[0], target_scope);
                if (!tail.known || tail.rank == kRankIncompat || tail.error) return tail;
            }
            return result;
        };
        std::size_t consumed = 0;
        ListConversion result = consume(consume, *t, list, consumed);
        if (result.known && result.rank != kRankIncompat && !result.error && consumed < list.children.size()) {
            result.rank = kRankIncompat;
            result.error = "too many initializers for array";
        }
        return result;
    }
    const Declaration* cls = class_decl_for_type(*t, st, target_scope, registry);
    if (!cls) {
        if (t->kind != NodeKind::BuiltinType && t->kind != NodeKind::PointerType
            && t->kind != NodeKind::MemberPointerType
            && !enum_decl_of_type_node(t, false, st, target_scope)) return unknown;
        if (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Auto)
            return unknown;
        if (list.children.empty()) {
            ListConversion result;
            result.rank = kRankExact;
            return result;
        }
        if (list.children.size() != 1 || !list.children[0]) return ListConversion{};
        if (list.children[0]->kind == NodeKind::InitList) {
            // A unique declaration may already be bound before ranking.
            // Retain the invalid conversion's diagnostic for that call's
            // lowering, while keeping it out of viable overload candidates.
            ListConversion result;
            result.error = "nested braced initializer cannot initialize a scalar";
            return result;
        }
        return element(*list.children[0], *t, target_scope);
    }
    const Node* body = semantics::class_body_of(cls);
    if (!body || !cls->introduced_scope) return unknown;
    if (semantics::is_aggregate_class(cls)) {
        if (!cls->bases.empty() || body->keyword_id == KeywordId::Union)
            return unknown;
        if (list.children.size() == 1 && list.children[0]
            && list.children[0]->kind != NodeKind::InitList) {
            NodePtr source = infer_operand_type(*list.children[0], st, scope, registry);
            if (source && class_decl_for_type(*source, st, scope, registry) == cls)
                return element(*list.children[0], *t, target_scope);
        }
        const auto fields = semantics::own_data_members(cls, st);
        if (list.children.size() > fields.size()) return ListConversion{};
        ListConversion result;
        result.rank = kRankUserConversion;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const Node* member = fields[i]->ast_node;
            if (!member || member->children.empty() || !member->children[0])
                return unknown;
            if (i >= list.children.size() && member->children.size() >= 3)
                continue; // default member initializer
            Node empty;
            empty.kind = NodeKind::InitList;
            const Node* arg = i < list.children.size() ? list.children[i].get() : &empty;
            if (!arg) return unknown;
            const ListConversion next = element(*arg, *member->children[0],
                                                fields[i]->owning_scope);
            if (!next.known || next.rank == kRankIncompat) return next;
            if (next.error) result.error = next.error;
        }
        return result;
    }
    const std::vector<const Declaration*> ctors = class_constructor_candidates(*cls);
    std::vector<const Declaration*> list_ctors;
    bool has_default = false;
    for (const Declaration* ctor : ctors) {
        has_default |= param_count_min(*ctor) == 0;
        const Node* p0 = param_type_at(*ctor, 0);
        if (p0 && param_count_min(*ctor) <= 1
            && initializer_list_element(*p0, st, ctor->owning_scope, registry))
            list_ctors.push_back(ctor);
    }
    if (ctors.empty()) return unknown;
    std::vector<const Node*> args;
    PickProbe probe;
    PickResult pick;
    bool list_phase = !list.children.empty() || !has_default;
    if (list_phase && !list_ctors.empty()) {
        args.push_back(&list);
        pick = pick_best(list_ctors, args, st, scope, nullptr, registry, &probe);
        if (probe.undecided) return unknown;
    }
    if (!pick.concrete && !pick.template_decl && !probe.ambiguous
        && probe.viable == 0) {
        list_phase = false;
        args.clear();
        for (const auto& a : list.children) args.push_back(a.get());
        probe = PickProbe{};
        pick = pick_best(ctors, args, st, scope, nullptr, registry, &probe);
        if (probe.undecided) return unknown;
    }
    ListConversion result;
    if (probe.ambiguous || ((!pick.concrete && !pick.template_decl)
                            && probe.viable > 0)) {
        result.rank = kRankUserConversion;
        result.error = "ambiguous constructor in a braced argument";
        return result;
    }
    const Declaration* ctor = pick.concrete ? pick.concrete : pick.template_decl;
    if (!ctor) return result;
    result.rank = kRankUserConversion;
    if (ctor->is_explicit) result.error = "explicit constructor in a copy-list-initialized argument";
    if (ctor->is_deleted) result.error = "deleted constructor in a braced argument";
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* pt = param_type_at(*ctor, static_cast<int>(i));
        if (!pt || !args[i]) return unknown;
        NodePtr substituted;
        if (pick.template_decl) {
            SubstitutionResult sub = substitute(*pt, pick.template_mapping,
                                                pick.template_pack_mapping, st.target_info());
            if (!sub.ok || !sub.tree) return unknown;
            substituted = std::move(sub.tree);
            pt = substituted.get();
        }
        const ListConversion next = element(*args[i], *pt, ctor->owning_scope);
        if (!next.known) return unknown;
        if (next.rank == kRankIncompat) return next;
        if (next.error) result.error = next.error;
    }
    return result;
}

ListConversion copy_class_conversion(const Node& arg, const Node& target,
    SymbolTable& st, const Scope* scope, const Scope* target_scope,
    const InstanceRegistry* registry) {
    ListConversion result;
    const Declaration* cls = class_decl_for_type(target, st, target_scope, registry);
    if (!cls || !cls->introduced_scope) { result.known = false; return result; }
    std::vector<const Declaration*> ctors;
    for (const Declaration* d : class_constructor_candidates(*cls))
        if (!d->is_explicit) ctors.push_back(d);
    std::vector<const Node*> args{&arg};
    PickProbe probe;
    PickResult pick = pick_best(ctors, args, st, scope, nullptr, registry, &probe);
    if (probe.undecided) { result.known = false; return result; }
    const Declaration* winner = pick.concrete ? pick.concrete : pick.template_decl;
    if (!winner) {
        if (probe.viable > 0) {
            result.rank = kRankUserConversion;
            result.error = "ambiguous conversion in a braced argument";
        }
        return result;
    }
    const Node* param = param_type_at(*winner, 0);
    NodePtr substituted;
    if (param && pick.template_decl) {
        SubstitutionResult sub = substitute(*param, pick.template_mapping,
                                            pick.template_pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree) { result.known = false; return result; }
        substituted = std::move(sub.tree);
        reduce_inferred_alias_ids(substituted, st);
        param = substituted.get();
    }
    NodePtr source = infer_operand_type(arg, st, scope, registry);
    if (!param || !source) { result.known = false; return result; }
    const Node* a = source.get();
    const Node* p = param;
    by_value_param_views(a, p);
    const int copy_rank = conversion_rank(*a, *p, st, scope, winner->owning_scope, false,
            arg_category(arg, source.get(), st, scope));
    // Only a standard sequence may precede this converting constructor.
    // The legacy reference ranker can return an invalid-binding penalty
    // (99 for an incompatible lvalue bound to a class-template T&&),
    // which is not proof that the constructor accepts the expression.
    if (copy_rank < kRankExact || copy_rank >= kRankUserConversion) return result;
    result.rank = kRankUserConversion;
    if (winner->is_deleted) result.error = "deleted constructor in a braced argument";
    return result;
}

// Filter a raw lookup result to function decls, deduplicating by
// `ast_node` (slice-5 dedup that handles slice-4 mangled-name +
// bare-name alias pairs).
// True when a function-decl carries a body. Forward declarations
// (`template<…> T f(…);`) have FuncDecl ast_node kind; definitions
// (`template<…> T f(…) { body }`) have FuncDef. Used to dedupe
// same-signature template redeclarations against their body-bearing
// sibling.
bool function_has_body(const Declaration* d) {
    if (!d || !d->ast_node) return false;
    return d->ast_node->kind == NodeKind::FuncDef;
}

// Map each of a template's parameter names to its positional index
// (`T`→0, `U`→1, …). Empty for non-templates. Lets the redeclaration
// compare treat two templates that differ only in parameter spelling
// (`operator==(Box<T>&,…)` vs the friend's `operator==(Box<U>&,…)`)
// as the same signature — alpha-equivalence.
std::unordered_map<std::string_view, int> tparam_index_map(
    const Declaration* d) {
    std::unordered_map<std::string_view, int> m;
    if (!d || !d->template_decl_node) return m;
    const Node& td = *d->template_decl_node;
    if (td.children.empty() || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) return m;
    int idx = 0;
    for (const auto& p : td.children[0]->children) {
        if (!p) continue;
        std::string_view nm;
        if (p->kind == NodeKind::TemplateTypeParam
            && !p->children.empty()
            && p->children[0]
            && p->children[0]->kind == NodeKind::NameRef) {
            nm = p->children[0]->text;
        } else if (p->kind == NodeKind::TemplateNonTypeParam
                   && p->children.size() >= 2
                   && p->children[1]
                   && p->children[1]->kind == NodeKind::NameRef) {
            nm = p->children[1]->text;
        }
        if (!nm.empty()) m[nm] = idx;
        ++idx;
    }
    return m;
}

// Structural type compare where a NameRef naming a template parameter
// of `a` is equal to a NameRef naming a template parameter of `b` when
// they share the same POSITIONAL index — i.e. compare modulo
// template-parameter renaming. Falls back to `types_equal`'s textual
// rule for every non-tparam node, so concrete type names
// (`int`, `Box`) still compare by spelling. The maps are empty for
// non-templates, in which case this degrades to exact `types_equal`.
bool types_equal_modulo_tparams(
    const Node& a, const Node& b,
    const std::unordered_map<std::string_view, int>& ma,
    const std::unordered_map<std::string_view, int>& mb) {
    if (a.kind == NodeKind::NameRef && b.kind == NodeKind::NameRef) {
        auto ia = ma.find(a.text);
        auto ib = mb.find(b.text);
        const bool a_is_tp = ia != ma.end();
        const bool b_is_tp = ib != mb.end();
        if (a_is_tp || b_is_tp) {
            // Both must be template params at the same index. A tparam
            // can't be equal to a concrete name (`T` vs `int`).
            return a_is_tp && b_is_tp && ia->second == ib->second;
        }
    }
    if (a.kind != b.kind) return false;
    if (a.keyword_id != b.keyword_id) return false;
    if (a.punct_id != b.punct_id) return false;
    if (a.text != b.text) return false;
    if (a.kind == NodeKind::BuiltinType
            ? builtin_identity_modifiers(a.keyword_id, a.type_modifiers)
                  != builtin_identity_modifiers(b.keyword_id, b.type_modifiers)
            : a.type_modifiers != b.type_modifiers) {
        return false;
    }
    if (a.kind == NodeKind::IntegerLit && a.int_value != b.int_value) {
        return false;
    }
    if (a.kind == NodeKind::FloatLit && !semantics::same_float_literal_value(a, b)) {
        return false;   // #2300 T5: the exact value, the soft stamp included
    }
    if (a.kind == NodeKind::FunctionType
        && a.is_noexcept != b.is_noexcept) return false;
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (!a.children[i] || !b.children[i]) {
            if (a.children[i] != b.children[i]) return false;
            continue;
        }
        if (!types_equal_modulo_tparams(*a.children[i], *b.children[i],
                                         ma, mb)) {
            return false;
        }
    }
    return true;
}

// True when two templates have positionally-matching parameter KINDS
// (type-param vs non-type-param vs pack). Distinguishes
// `get<size_t I, T1, T2>` from `get<class T, class U, class V>` — both
// take a `pair<.,.>&` whose arg-shapes are alpha-equivalent, but they
// are DIFFERENT overloads (by-index vs by-type). A non-template's map
// is empty; two non-templates trivially match.
bool tparam_kinds_match(const Declaration* a, const Declaration* b) {
    auto kinds = [](const Declaration* d, std::vector<int>& out) {
        if (!d || !d->template_decl_node) return;
        const Node& td = *d->template_decl_node;
        if (td.children.empty() || !td.children[0]
            || td.children[0]->kind != NodeKind::TemplateParamList) return;
        for (const auto& p : td.children[0]->children) {
            if (!p) continue;
            // Encode kind + pack-ness as a small int.
            int k = static_cast<int>(p->kind) * 2 + (p->is_pack ? 1 : 0);
            out.push_back(k);
        }
    };
    std::vector<int> ka, kb;
    kinds(a, ka);
    kinds(b, kb);
    return ka == kb;
}

// Structurally compare two function templates' SIGNATURES (template-
// param kinds, return type, and parameter-type list) modulo template-
// parameter renaming. Used by the redeclaration dedupe — a forward
// declaration + its definition, or a friend declaration + its out-of-
// line definition, share a signature and must collapse to one
// candidate. Distinct overloads that merely share a param-shape
// (`get` by-index vs by-type) are kept apart by the param-kind and
// return-type checks.
bool function_param_lists_equal(const Declaration* a, const Declaration* b,
                                const target::TargetInfo* ti = nullptr) {
    if (!a || !b || !a->ast_node || !b->ast_node) return false;
    if (!tparam_kinds_match(a, b)) return false;
    auto get_pl = [](const Node& n) -> const Node* {
        if ((n.kind != NodeKind::FuncDef && n.kind != NodeKind::FuncDecl)
            || n.children.size() < 3
            || !n.children[2]
            || n.children[2]->kind != NodeKind::ParamList) return nullptr;
        return n.children[2].get();
    };
    const Node* pa = get_pl(*a->ast_node);
    const Node* pb = get_pl(*b->ast_node);
    if (!pa || !pb) return false;
    if (pa->children.size() != pb->children.size()) return false;
    const auto ma = tparam_index_map(a);
    const auto mb = tparam_index_map(b);
    // [temp.over.link]/6: the TYPES of non-type template parameters are
    // part of a function template's signature — `tparam_kinds_match`
    // above only compares parameter KINDS. Two `f(T)` templates
    // differing solely in a `typename enable_if<P<T>, int>::type` NTTP
    // slot (the pre-C++20 SFINAE idiom) are distinct overloads, not a
    // redeclaration pair; treating them as one dropped whichever arm
    // was declared second, leaving the surviving arm's predicate to
    // decide the call on its own. #606.
    {
        auto tpl = [](const Declaration* d) -> const Node* {
            if (!d || !d->template_decl_node) return nullptr;
            const Node& td = *d->template_decl_node;
            if (td.children.empty() || !td.children[0]
                || td.children[0]->kind != NodeKind::TemplateParamList) {
                return nullptr;
            }
            return td.children[0].get();
        };
        const Node* ta = tpl(a);
        const Node* tb = tpl(b);
        // `tparam_kinds_match` above already proved the per-slot kinds
        // agree, but it skips null children while building its vector,
        // so bound the walk by the shorter raw list.
        if (ta && tb) {
            const std::size_t n = std::min(ta->children.size(),
                                            tb->children.size());
            for (std::size_t i = 0; i < n; ++i) {
                const Node* xa = ta->children[i].get();
                const Node* xb = tb->children[i].get();
                if (!xa || !xb) continue;
                if (xa->kind != NodeKind::TemplateNonTypeParam) continue;
                if (xa->children.empty() || xb->children.empty()) continue;
                if (!types_equal_modulo_tparams(*xa->children[0],
                                                 *xb->children[0], ma, mb)) {
                    return false;
                }
            }
        }
    }
    // [temp.over.link]/6 once more: the RETURN TYPE is part of a
    // function TEMPLATE's signature (unlike a plain function's). Two
    // `f(T)` templates returning `typename enable_if<P, int>::type`
    // and `typename enable_if<!P, int>::type` are distinct overloads;
    // collapsing them as a redeclaration pair dropped the second arm
    // before SFINAE could ever prune the first, which is why the
    // return-type spelling of `enable_if` always picked the arm
    // declared first. #742.
    //
    // Only when BOTH are definitions: a declaration and its
    // out-of-line definition legitimately spell one return type two
    // ways (`size_type` in-class, `typename basic_string<C, T, A>::
    // size_type` outside), and a structural compare cannot prove them
    // equivalent — treating that pair as two overloads left the
    // body-less declaration in the candidate set and `s->size()`
    // answered 0. Two DEFINITIONS with one parameter list and two
    // return-type spellings cannot be a redeclaration pair in valid
    // code (that would be a redefinition), so there the difference is
    // decisive.
    {
        auto is_definition = [](const Node& n) {
            return n.kind == NodeKind::FuncDef && !n.children.empty()
                && n.children.back()
                && n.children.back()->kind == NodeKind::Block;
        };
        // A const / non-const method pair (`iterator begin()` /
        // `const_iterator begin() const`) is exempt: the picker has
        // no receiver-constness ranking on that path and has always
        // leaned on this dedupe collapsing the pair to its first
        // member — splitting it turned every `begin()` in a
        // range-for into an ambiguous call. Pre-existing, out of
        // scope here.
        if (a->is_const_method == b->is_const_method
            && is_definition(*a->ast_node) && is_definition(*b->ast_node)) {
            const Node* ra = a->ast_node->children[0].get();
            const Node* rb = b->ast_node->children[0].get();
            if ((ra == nullptr) != (rb == nullptr)) return false;
            if (ra && rb && !types_equal_modulo_tparams(*ra, *rb, ma, mb)) {
                if (std::getenv("CPPLET_DBG_SFINAE")) {
                    std::fprintf(stderr, "ret-split %s @%zu:%zu vs @%zu:%zu ra=%d rb=%d\n",
                                 std::string(a->name).c_str(),
                                 a->location.line, a->location.column,
                                 b->location.line, b->location.column,
                                 (int)ra->kind, (int)rb->kind);
                }
                return false;
            }
        }
    }
    for (std::size_t i = 0; i < pa->children.size(); ++i) {
        const Node* xa = pa->children[i].get();
        const Node* xb = pb->children[i].get();
        if (!xa || !xb) return false;
        if (xa->kind != NodeKind::ParamDecl
            || xb->kind != NodeKind::ParamDecl) return false;
        if (xa->children.empty() || xb->children.empty()) return false;
        if (!types_equal_modulo_tparams(*xa->children[0], *xb->children[0], ma, mb)
            && !(ti && !a->is_template && !b->is_template
                 && same_canonical_type(*xa->children[0], *xb->children[0], *ti)))
            return false;
    }
    return true;
}

// Drop forward declarations from a function-template candidate set
// when a body-bearing sibling with the same signature is present.
// CB-69: `<utility>::exchange` carries a duplicate `template<…> T
// exchange(T&, U&&)` redeclaration (a noexcept-only forward decl
// without a body) right after the defined template. The picker
// would otherwise see two equally-ranked candidates, partial
// ordering finds them mutually-equivalent, and the call resolves
// as ambiguous — even though the standard semantics is "the
// forward and the definition declare the SAME function template,
// the body is the one that owns the implementation."
// #638 — memoization for the dedup below. Every CALL SITE against
// the same overload set used to re-run the two all-pairs
// signature-compare loops (deep type equality per pair): N call
// sites × an N-strong set = O(N³) work per resolve round, the
// measured frontend blowup on large overload sets (the profiler put
// ~45% of the whole compile inside drop_forward_redeclarations).
// The candidate set for a given name is the same Declaration
// pointers in the same order at every site, so the result is keyed
// by the input vector (hash of the pointers, full-vector equality on
// hit). Cleared at every resolve_overloads entry — instances
// materialised between rounds change the buckets, and nothing may
// dangle across passes.
struct DropFwdCacheEntry {
    bool canonical_types = false;
    std::vector<const Declaration*> in;
    std::vector<const Declaration*> out;
};
thread_local std::unordered_map<std::size_t,
                                 std::vector<DropFwdCacheEntry>>
    g_drop_fwd_cache;

// [dcl.fct.default]/4 — default arguments ACCUMULATE across the
// declarations of a function in a scope. After
//
//     int f(long, int d = 9);
//     int f(long a, int d) { return d; }
//
// the definition can be called with one argument too; the `= 9` lives
// on the declaration and belongs to both. The collapse below is about
// to throw that declaration away, and with it the only AST node that
// carries the default — so copy it across first.
//
// Without this, `param_count_min` sees a survivor that needs two
// arguments, the one-argument call has NO viable candidate, and the
// picker returns none. With a single overload in scope that was
// survivable by accident: the IR's name-based fallback found the only
// candidate and `default_arg_for_param` recovered the default from the
// sibling. With two overloads it silently ran the FIRST definition's
// body — a different function, no diagnostic (#891).
//
// Idempotent by construction: a ParamDecl that already carries an init
// is left alone. That matters because the caller memoises its whole
// result, so this runs on the first occurrence of a given candidate
// vector and is skipped on every repeat — a non-idempotent mutation
// here would make the AST depend on how often lookup happened to be
// asked.
void carry_default_args_forward(const Declaration* from,
                                 const Declaration* to) {
    auto param_list = [](const Declaration* d) -> const Node* {
        if (!d || !d->ast_node) return nullptr;
        const Node& n = *d->ast_node;
        if (n.kind != NodeKind::FuncDef && n.kind != NodeKind::FuncDecl) {
            return nullptr;
        }
        if (n.children.size() < 3 || !n.children[2]) return nullptr;
        if (n.children[2]->kind != NodeKind::ParamList) return nullptr;
        return n.children[2].get();
    };
    const Node* pl_from = param_list(from);
    const Node* pl_to = param_list(to);
    if (!pl_from || !pl_to) return;
    if (pl_from->children.size() != pl_to->children.size()) return;
    for (std::size_t k = 0; k < pl_from->children.size(); ++k) {
        const Node* src = pl_from->children[k].get();
        Node* dst = const_cast<Node*>(pl_to->children[k].get());
        if (!src || !dst) continue;
        if (src->kind != NodeKind::ParamDecl
            || dst->kind != NodeKind::ParamDecl) continue;
        // A defaulted ParamDecl is always (Type, NameRef, Init) — the
        // parser synthesizes an EMPTY NameRef for an unnamed
        // parameter, so `int = 5` and `int d = 5` have the same
        // three-child shape and `children.size() >= 3` is a sound
        // default test (it is the same one `param_count_min` uses).
        if (src->children.size() < 3 || !src->children[2]) continue;
        if (dst->children.size() >= 3) continue;   // already defaulted
        // #2211 — an unnamed, undefaulted definition parameter is
        // just (Type). Match the parser's defaulted-parameter layout
        // before appending: the initializer must remain at slot 2.
        // Use an empty NameRef, not a null tombstone that a later
        // child-container compaction could remove.
        if (dst->children.size() == 1) {
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->start_loc = dst->start_loc;
            name->end_loc = dst->end_loc;
            dst->children.push_back(std::move(name));
        }
        if (dst->children.size() != 2) continue;
        dst->children.push_back(deep_copy(*src->children[2]));
    }
}

// c6f4b r2 — [temp.alias]/2: a specialization of an alias template IS
// the type its type-id denotes after substitution, so two
// declarations of one function template may spell one return type
// once through the alias and once through what it stands for. std
// does exactly that with `declval` (std/utility:65 `typename
// add_rvalue_reference<T>::type declval();`, std/type_traits:558
// `add_rvalue_reference_t<T> declval();`) — ONE entity, two
// Declarations; the literal compare below kept both, so every lookup
// of `declval` answered an overload set of two.
//
// True when `b` is `alias<P1, …, Pn>` — a TemplateId whose head is
// pinned to an alias TEMPLATE and whose written arguments are, one to
// one, bare template parameters of `b`'s own template (map `mb`) —
// and the alias's type-id, with the alias's parameters read as those
// positions, is `a` modulo template-parameter renaming. ONE hop, no
// substitution and no lookup: the alias's parameters are renamed
// through the position map, never rewritten. Anything else (defaulted
// or pack alias parameters, a concrete argument, a nested alias in
// the type-id) declines, and the caller keeps both declarations —
// the conservative answer the literal compare already gave.
bool equal_through_alias_template_hop(
    const Node& a, const std::unordered_map<std::string_view, int>& ma,
    const Node& b, const std::unordered_map<std::string_view, int>& mb) {
    if (b.kind != NodeKind::TemplateId || b.children.size() < 2
        || !b.children[0] || !b.children[1]
        || b.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Node& head = *b.children[0];
    const Declaration* ad = head.resolved_decl;
    if (!ad && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        ad = head.children.back()->resolved_decl;
    }
    if (!ad || !ad->ast_node || !ad->template_decl_node
        || ad->ast_node->kind != NodeKind::UsingAliasDecl
        || ad->ast_node->children.size() < 2
        || !ad->ast_node->children[1]) {
        return false;
    }
    const Node& td = *ad->template_decl_node;
    if (td.children.empty() || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const auto& params = td.children[0]->children;
    const auto& args = b.children[1]->children;
    if (params.size() != args.size()) return false;
    std::unordered_map<std::string_view, int> malias;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const Node* p = params[i].get();
        const Node* arg = args[i].get();
        if (!p || !arg || p->is_pack
            || p->kind != NodeKind::TemplateTypeParam
            || p->children.empty() || !p->children[0]
            || p->children[0]->kind != NodeKind::NameRef
            || arg->kind != NodeKind::NameRef) {
            return false;
        }
        auto it = mb.find(arg->text);
        if (it == mb.end()) return false;
        malias[p->children[0]->text] = it->second;
    }
    return types_equal_modulo_tparams(a, *ad->ast_node->children[1], ma,
                                      malias);
}

const Scope* function_namespace_owner(const Declaration* d) {
    const Scope* s = d ? d->owning_scope : nullptr;
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    return s && (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global) ? s : nullptr;
}

bool external_c_function(const Declaration* d, const target::TargetInfo* ti = nullptr) {
    if (!d || d->is_template || !function_namespace_owner(d) || d->has_internal_linkage)
        return false;
    bool c_linkage = d->has_c_language_linkage;
    if (const auto* family = d->owning_scope->find_direct(d->name)) {
        for (const Declaration* r : *family) {
            if (!r || r == d || !decl_visible_in_tu(r, d->ast_node ? d->ast_node->tu_index : 0)
                || r->owning_scope != d->owning_scope
                || r->kind != DeclKind::Function || r->is_template
                || !function_param_lists_equal(d, r, ti)) continue;
            if (r->has_internal_linkage) return false;
            c_linkage |= r->has_c_language_linkage;
        }
    }
    for (const Declaration* r : d->owning_scope->c_linkage_declarations) {
        if (!r || r == d || !decl_visible_in_tu(r, d->ast_node ? d->ast_node->tu_index : 0)
            || r->name != d->name
            || !function_param_lists_equal(d, r, ti)) continue;
        if (r->has_internal_linkage) return false;
        c_linkage = true;
    }
    return c_linkage;
}

bool distinct_function_namespaces(const Declaration* a, const Declaration* b,
                                  const target::TargetInfo* ti = nullptr) {
    const Scope* sa = function_namespace_owner(a);
    const Scope* sb = function_namespace_owner(b);
    if (!sa || !sb || sa == sb) return false;
    // External C names denote one function even in distinct namespaces.
    return !(external_c_function(a, ti) && external_c_function(b, ti));
}

void drop_forward_redeclarations(
    std::vector<const Declaration*>& functions,
    const target::TargetInfo* ti = nullptr) {
    if (functions.size() < 2) return;
    std::size_t cache_h = functions.size();
    for (const Declaration* d : functions) {
        cache_h = (cache_h * 1099511628211ull)
                  ^ reinterpret_cast<std::uintptr_t>(d);
    }
    auto& cache_bucket = g_drop_fwd_cache[cache_h];
    for (const DropFwdCacheEntry& e : cache_bucket) {
        if (e.canonical_types == (ti != nullptr) && e.in == functions) {
            functions = e.out;
            return;
        }
    }
    std::vector<const Declaration*> cache_input = functions;
    auto identity_target = [ti](const Declaration* a, const Declaration* b) {
        const Scope* sa = function_namespace_owner(a);
        const Scope* sb = function_namespace_owner(b);
        // Namespace aliases and type aliases may spell a redeclaration's
        // parameter differently. Compare their shared canonical identity
        // within one namespace, or across namespaces for an external C
        // function. Distinct C++ namespace entities must remain separate.
        return ti && ((sa && sa == sb)
                      || (external_c_function(a, ti) && external_c_function(b, ti)))
            ? ti : nullptr;
    };
    auto same_parameters = [&identity_target](const Declaration* a, const Declaration* b) {
        return function_param_lists_equal(a, b, identity_target(a, b));
    };
    // For each candidate, find a sibling that:
    //   - has the same name (already true by lookup)
    //   - is also a function template (or both non-template)
    //   - has the same parameter-type list
    //   - the OTHER side is a FuncDef while this is a FuncDecl.
    // When found, mark the FuncDecl for removal.
    std::vector<bool> drop(functions.size(), false);
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (function_has_body(functions[i])) continue;
        for (std::size_t j = 0; j < functions.size(); ++j) {
            if (i == j) continue;
            if (!function_has_body(functions[j])) continue;
            if (functions[i]->is_template
                != functions[j]->is_template) continue;
            if (functions[i]->name != functions[j]->name) continue;
            if (distinct_function_namespaces(functions[i], functions[j], ti)
                || !same_parameters(functions[i], functions[j])) {
                continue;
            }
            // Before the declaration disappears, move its default
            // arguments onto the definition — see the note on
            // `carry_default_args_forward`. This is the only place
            // that knows the two are the same function.
            carry_default_args_forward(functions[i], functions[j]);
            drop[i] = true;
            break;
        }
    }
    // Same-name + same-signature FuncDef redeclarations: cpplet's
    // `#include` mechanism is one-TU; std headers (`<memory>` and
    // `<utility>` both ship the canonical
    // `addressof<T>(T&)` + the deleted const-rvalue overload) end
    // up with two FuncDef entries of identical shape in the same
    // namespace. The picker would tie them and return ambiguous;
    // dedup to the first occurrence so lookup pins a single
    // candidate per signature.
    //
    // Constraints are part of a template's signature
    // ([temp.over]/1.2): two templates with the same param list
    // but DIFFERENT `requires` clauses are distinct candidates
    // (concepts subsumption picks the more-constrained one).
    // Skip dedup when either side carries a constraint, so the
    // concepts overload set survives intact.
    auto same_signature = [ti, &same_parameters](const Declaration* a,
                              const Declaration* b) -> bool {
        if (distinct_function_namespaces(a, b, ti)) return false;
        if (a->is_template != b->is_template) return false;
        if (a->name != b->name) return false;
        if (a->constraint_expr || b->constraint_expr) return false;
        return same_parameters(a, b);
    };
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (drop[i] || !function_has_body(functions[i])) continue;
        for (std::size_t j = i + 1; j < functions.size(); ++j) {
            if (drop[j] || !function_has_body(functions[j])) continue;
            if (same_signature(functions[i], functions[j])) {
                drop[j] = true;
            }
        }
    }
    // C6 family M — the third case, the one the two loops above left
    // open: same-name, same-signature declarations NEITHER of which
    // has a body, and with no body-bearing sibling to collapse onto.
    // [basic.def]/1 — a redeclaration declares the SAME entity, so
    // this is ONE candidate however many times it was written; the
    // picker instead tied them, partial ordering found them
    // mutually equivalent, and the call was left UNPINNED — no
    // diagnostic, and every `auto` deduced from it stayed untyped.
    //
    // cpplet's own `src/ir/lower_call.cpp` is the worked example:
    // `ir::detail::require_typed` is declared at namespace scope in
    // require_typed.h and re-declared as a `friend` inside
    // `class Lowerer` (lower_internal.h), with the definition in
    // ANOTHER TU — so all three `if (auto ph = require_typed(…))`
    // call sites went unpinned and `ph` was untyped at eight census
    // positions. Two plain `int f(X&);` lines in one header do it
    // just as well; the `friend` form is only the commonest way to
    // write the second one. (A friend declaration should not be
    // found by ordinary unqualified lookup at all,
    // [namespace.memdef]/3 — but that is a lookup-visibility bug in
    // its own right, and fixing only it would leave the plain
    // redeclaration pair still ambiguous. This is the general root.)
    //
    // Tighter than the body-bearing arm above, because a pair of
    // bodyless declarations has none of a definition's evidence that
    // they are the same entity: the receiver's constness must agree
    // (`iterator begin(); const_iterator begin() const;` are two
    // overloads, and `same_signature` does not look at cv) and so
    // must the RETURN TYPE — two declarations of one function in one
    // scope spell it identically, so a difference means they are not
    // a redeclaration pair (or the tree is not what it claims) and
    // the safe answer is to keep both. Default arguments accumulate
    // across declarations ([dcl.fct.default]/4), so they move to the
    // survivor before the loser goes, exactly as the forward-
    // declaration arm does.
    auto same_return_type = [&identity_target](const Declaration* a,
                                const Declaration* b) -> bool {
        if (!a->ast_node || !b->ast_node) return false;
        if (a->ast_node->children.empty()
            || b->ast_node->children.empty()) return false;
        const Node* ra = a->ast_node->children[0].get();
        const Node* rb = b->ast_node->children[0].get();
        if ((ra == nullptr) != (rb == nullptr)) return false;
        if (!ra) return true;
        const auto ma = tparam_index_map(a);
        const auto mb = tparam_index_map(b);
        const auto* ti = identity_target(a, b);
        return (ti && !a->is_template && !b->is_template
                && same_canonical_type(*ra, *rb, *ti))
            || types_equal_modulo_tparams(*ra, *rb, ma, mb)
            || equal_through_alias_template_hop(*ra, ma, *rb, mb)
            || equal_through_alias_template_hop(*rb, mb, *ra, ma);
    };
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (drop[i] || function_has_body(functions[i])) continue;
        for (std::size_t j = i + 1; j < functions.size(); ++j) {
            if (drop[j] || function_has_body(functions[j])) continue;
            if (functions[i]->is_const_method
                != functions[j]->is_const_method) continue;
            if (!same_signature(functions[i], functions[j])) continue;
            if (!same_return_type(functions[i], functions[j])) continue;
            carry_default_args_forward(functions[j], functions[i]);
            drop[j] = true;
        }
    }
    std::vector<const Declaration*> kept;
    kept.reserve(functions.size());
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (!drop[i]) kept.push_back(functions[i]);
    }
    functions.swap(kept);
    cache_bucket.push_back({ti != nullptr, std::move(cache_input), functions});
}

// What `drop_declarations_after` does when NOTHING in the set was
// declared before the use point.
enum class NoneVisible {
    KeepAll,   // #682 for a call: cpplet accepts a later-only callee
    DropLate,  // c2-r2 for an operator expression: see resolve_operator
};

void drop_declarations_after(std::vector<const Declaration*>& functions,
                              const Node& call_site,
                              NoneVisible none_visible = NoneVisible::KeepAll,
                              const std::unordered_set<const Node*>*
                                  exempt = nullptr);

// Every function declaration of `res`, deduped by AST node, in lookup
// order — the raw set `filter_functions` narrows (no position filter,
// no forward-redeclaration collapse).
std::vector<const Declaration*> function_decls_of(const LookupResult& res) {
    std::vector<const Declaration*> out;
    std::unordered_set<const Node*> seen;
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node && !seen.insert(d->ast_node).second) continue;
        out.push_back(d);
    }
    return out;
}

// `call_site` non-null asks for #682 point-of-declaration filtering —
// pass it only for UNQUALIFIED ordinary lookup. It runs before the
// forward-redeclaration collapse on purpose: the collapse throws away
// the early declaration of a function defined further down, which is
// exactly the evidence "declared before the call" rests on.
std::vector<const Declaration*> filter_functions(const LookupResult& res,
                                                  const Node* call_site = nullptr,
                                                  const target::TargetInfo* ti = nullptr) {
    std::vector<const Declaration*> out = function_decls_of(res);
    if (call_site) drop_declarations_after(out, *call_site);
    drop_forward_redeclarations(out, ti);
    return out;
}

// #682 — point-of-declaration filtering for ordinary unqualified
// lookup. A namespace-scope function declared AFTER the call is not
// visible to it ([basic.lookup.unqual]/1); inside a template
// definition the relevant point is the DEFINITION context
// ([temp.dep.candidate]: only ADL, which runs at the point of
// instantiation, may contribute later declarations — which is why
// this filter deliberately runs before the ADL merge). An
// instantiated body is a copy of the primary's body, so its nodes
// carry the definition's `tu_order` and the same comparison serves
// both phases.
//
// Deliberately one-sided, in the spirit of the validate_* passes:
//   - class members are exempt — a member function body is a
//     complete-class context, where members declared later ARE
//     visible ([class.mem.general]/7);
//   - a candidate that is merely DEFINED later but was declared
//     before the call stays (the forward declaration is the visible
//     one, and `drop_forward_redeclarations` keeps the definition);
//   - if NOTHING is visible at the call, the whole set is kept
//     (`NoneVisible::KeepAll`). cpplet accepts "call a function
//     declared only later" today; turning that into an unresolved
//     call is a diagnostics change, not this fix. The bug being
//     closed is a later declaration WINNING over a visible one.
//     An OPERATOR expression asks `NoneVisible::DropLate` instead:
//     there "no user candidate" is not an unresolved call but the
//     built-in reading (the comma always has one; an enum operand
//     promotes), so keeping a later-only operator changed a VALID
//     program (c2-r2, resolve_operator);
//   - a candidate whose AST node is in `exempt` has no position
//     (resolve_operator passes the ADL half inside a template: ADL
//     there runs at the point of instantiation, [temp.dep.candidate]).
void drop_declarations_after(std::vector<const Declaration*>& functions,
                              const Node& call_site,
                              NoneVisible none_visible,
                              const std::unordered_set<const Node*>*
                                  exempt) {
    if (call_site.tu_order == 0 || functions.empty()) return;
    if (none_visible == NoneVisible::KeepAll && functions.size() < 2) {
        return;
    }
    auto position_of = [exempt](const Declaration* d) -> std::uint32_t {
        if (!d->ast_node || d->is_compiler_builtin) return 0;
        if (exempt && exempt->count(d->ast_node)) return 0;
        if (!d->owning_scope) return 0;
        const ScopeKind k = d->owning_scope->kind;
        if (k != ScopeKind::Global && k != ScopeKind::Namespace) return 0;
        return d->ast_node->tu_order;
    };
    std::vector<std::uint32_t> pos(functions.size());
    std::size_t late = 0, visible = 0;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        pos[i] = position_of(functions[i]);
        if (pos[i] == 0) continue;                  // exempt / unknown
        if (pos[i] < call_site.tu_order) ++visible;
        else ++late;
    }
    if (late == 0) return;
    if (visible == 0 && none_visible == NoneVisible::KeepAll) return;
    std::vector<const Declaration*> kept;
    kept.reserve(functions.size());
    for (std::size_t i = 0; i < functions.size(); ++i) {
        bool keep = pos[i] == 0 || pos[i] < call_site.tu_order;
        // Rescue a late DEFINITION of an earlier-declared function.
        for (std::size_t j = 0; !keep && j < functions.size(); ++j) {
            if (i == j || pos[j] == 0 || pos[j] >= call_site.tu_order) {
                continue;
            }
            if (functions[i]->is_template != functions[j]->is_template) {
                continue;
            }
            if (functions[i]->name != functions[j]->name) continue;
            keep = function_param_lists_equal(functions[i], functions[j]);
        }
        if (keep) kept.push_back(functions[i]);
    }
    functions.swap(kept);
}

// Dedupe a function-decl list by `ast_node` while preserving order.
// Used to merge ordinary-lookup and ADL-lookup candidate sets.
std::vector<const Declaration*> dedupe_by_ast_node(
    const std::vector<const Declaration*>& a,
    const std::vector<const Declaration*>& b) {
    std::vector<const Declaration*> out;
    std::unordered_set<const Node*> seen;
    auto push = [&](const Declaration* d) {
        if (d->ast_node && !seen.insert(d->ast_node).second) return;
        out.push_back(d);
    };
    for (const Declaration* d : a) push(d);
    for (const Declaration* d : b) push(d);
    return out;
}

// True if ADL should fire for an unqualified call. Suppressed when
// ordinary lookup found a block-scope variable / type / nested-class
// member that hides namespace-scope functions (then the user clearly
// meant the local entity, not an ADL-found function).
bool adl_allowed(const LookupResult& ordinary) {
    for (const Declaration* d : ordinary.candidates) {
        if (d->kind == DeclKind::Function) continue;
        if (!d->owning_scope) continue;
        ScopeKind k = d->owning_scope->kind;
        if (k == ScopeKind::Block || k == ScopeKind::Function
            || k == ScopeKind::Class) {
            return false;
        }
    }
    return true;
}

// #1394 — spell one type node for the verdict message. The
// registry-key contract is the speller that qualifies an owner class
// (#657) and a namespace (#989), which is exactly what makes
// `Holder<int>` and `n::Holder<int>` read differently in the message.
// A node it refuses has no identity to print; on the ARGUMENT side
// that refusal is treated as "not decidable" and abandons the whole
// verdict, so a `?` can only ever appear in a CANDIDATE's parameter
// list.
std::string spell_for_verdict(const Node& t, const target::TargetInfo& ti) {
    std::string out;
    if (canonical::spell(t, out, ti) && !out.empty()) return out;
    return "?";
}

// #1394 — the callee's own spelling, for the message only.
std::string callee_spelling(const Node& callee) {
    if (callee.kind == NodeKind::NameRef) return std::string(callee.text);
    // #2235 — `N::g<int>` is a TemplateId over a QualifiedName: spell
    // the head, not the (text-less) children of the template-id.
    if (callee.kind == NodeKind::TemplateId && !callee.children.empty()
        && callee.children[0]) {
        return callee_spelling(*callee.children[0]);
    }
    std::string out;
    for (const auto& c : callee.children) {
        if (!c) continue;
        const Node* leaf = c.get();
        if (leaf->kind == NodeKind::TemplateId && !leaf->children.empty()) {
            leaf = leaf->children[0].get();
        }
        if (!leaf || leaf->text.empty()) continue;
        if (!out.empty()) out += "::";
        out += std::string(leaf->text);
    }
    return out;
}

// #1394 — one candidate rendered as `name(param, param)`, capped by
// the caller so a 40-strong overload set cannot produce a 40-line
// diagnostic.
std::string candidate_spelling(const Declaration& d, const target::TargetInfo& ti) {
    std::string out(d.name);
    out += '(';
    const int pc = param_count(d);
    for (int i = 0; i < pc; ++i) {
        if (i) out += ", ";
        const Node* pt = param_type_at(d, i);
        out += pt ? spell_for_verdict(*pt, ti) : std::string("?");
    }
    out += ')';
    return out;
}

// #1394 — the reference / cv wrappers peeled off a type node, with
// what was peeled reported. Local twin of `probe_ref_shape` (declared
// 2500 lines below, after this pin site); both spellings of const are
// folded (`const T&` west, `T const&` east).
struct RefCvShape {
    const Node* core = nullptr;
    bool is_ref = false;
    bool is_rvalue_ref = false;
    bool is_const = false;
    bool other_wrapper = false;   // pointer / array / function / …
};

RefCvShape peel_ref_cv(const Node& t) {
    RefCvShape s;
    const Node* cur = &t;
    while (cur) {
        if (cur->kind == NodeKind::ReferenceType) {
            s.is_ref = true;
            if (cur->punct_id == PunctuatorId::LogicalAnd) s.is_rvalue_ref = true;
        } else if (cur->kind == NodeKind::QualifiedType) {
            if (cur->keyword_id == KeywordId::Const) s.is_const = true;
            else s.other_wrapper = true;   // volatile and friends
        } else {
            break;
        }
        cur = cur->children.empty() ? nullptr : cur->children[0].get();
    }
    s.core = cur;
    return s;
}

// #1394 — "two named types that are provably NOT the same type": the
// negative twin of #1385's `same_canonical_type`. Same speller, same
// refusals — the registry-key contract is the one whose job is "two
// equivalent spellings produce identical output", so two spellings it
// produces that DIFFER are two types (it peels every non-dependent
// alias at any depth, and qualifies an owner class (#657) and a
// namespace (#989), which is exactly what separates `Holder<int>` from
// `n::Holder<int>` and `Box<A::Inner>` from `Box<B::Inner>`).
bool provably_different_canonical_type(const Node& a, const Node& b, const target::TargetInfo& ti) {
    auto named_type_shape = [](const Node& n) {
        return n.kind == NodeKind::NameRef
               || n.kind == NodeKind::QualifiedName
               || n.kind == NodeKind::TemplateId;
    };
    if (!named_type_shape(a) || !named_type_shape(b)) return false;
    std::string sa;
    if (!canonical::spell(a, sa, ti) || sa.empty()) return false;
    std::string sb;
    if (!canonical::spell(b, sb, ti) || sb.empty()) return false;
    auto unspellable = [](const std::string& s) {
        return s.find("<expr>") != std::string::npos
               || s.find(canonical::kAliasDepthExceeded) != std::string::npos;
    };
    if (unspellable(sa) || unspellable(sb)) return false;
    return sa != sb;
}

// #1394 — the class Declaration a named type node stands for, by the
// two routes the file already uses: ordinary lookup for a NameRef /
// QualifiedName, the registry for a TemplateId (falling back to the
// primary template, whose body is what a plainness question is really
// about).
const Declaration* class_decl_of_type(const Node& t, SymbolTable& st,
                                      const Scope* scope) {
    if (t.kind == NodeKind::TemplateId) {
        if (const Declaration* inst = resolve_templateid_instance(t, st.target_info())) return inst;
        if (!t.children.empty() && t.children[0]) {
            const Node& head = *t.children[0];
            if (head.resolved_decl) return head.resolved_decl;
        }
        return nullptr;
    }
    return resolve_class_decl(t, st, scope);
}

// #1394 — a class whose lvalue can bind ONLY to a reference to its own
// type: no base (so no derived-to-base binding, [dcl.init.ref]/5) and
// no member whose name begins with `operator` (so no conversion
// function can hand out a reference to something else). Deliberately
// blunt on the second half — `operator+` is not a conversion function,
// but refusing to judge a class that has one costs only silence, and
// silence is the safe direction for a widening diagnostic.
bool class_binds_only_its_own_type(const Declaration* cls) {
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node) return false;
    const Node* body = nullptr;
    for (const auto& c : cls->ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList) {
            return false;
        }
        if (c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return false;
    for (const auto& m : body->children) {
        if (!m) continue;
        const Node* name = nullptr;
        if (m->kind == NodeKind::FuncDef || m->kind == NodeKind::FuncDecl) {
            if (m->children.size() >= 2) name = m->children[1].get();
        } else if (m->kind == NodeKind::TemplateDecl) {
            return false;      // a member template may be anything
        }
        if (name && name->kind == NodeKind::NameRef
            && name->text.rfind("operator", 0) == 0) {
            return false;
        }
        if (!m->text.empty() && m->text.rfind("operator", 0) == 0) return false;
    }
    return true;
}

// #1394 — the PROOF: parameter `X&` (a plain, non-const lvalue
// reference to a class type) cannot bind this argument, whatever the
// ranker's own reason was. Requires the argument to be either a
// non-class type or a class that binds only to its own type, and the
// two types to be provably different under the registry-key contract.
// Anything it cannot establish answers false — silence.
bool param_provably_cannot_bind(const Node& param_type, const Node& arg_type,
                                SymbolTable& st, const Scope* scope) {
    const RefCvShape p = peel_ref_cv(param_type);
    if (!p.core || p.other_wrapper) return false;
    // `const X&` and `X&&` both take a materialised temporary, so a
    // conversion this predicate does not model could still bind them.
    if (!p.is_ref || p.is_rvalue_ref || p.is_const) return false;
    const Declaration* pcls = class_decl_of_type(*p.core, st, scope);
    if (!pcls || pcls->kind != DeclKind::Type) return false;

    const RefCvShape a = peel_ref_cv(arg_type);
    if (!a.core || a.other_wrapper || a.is_const) return false;
    if (a.core->kind == NodeKind::BuiltinType) {
        // A class lvalue reference can never bind a builtin: no
        // temporary may be materialised for a non-const `X&`.
        return true;
    }
    if (!provably_different_canonical_type(*p.core, *a.core, st.target_info())) return false;
    const Declaration* acls = class_decl_of_type(*a.core, st, scope);
    if (!acls) return false;
    return class_binds_only_its_own_type(acls);
}

// ---- refbind S4 (#2273) — the PROOF, widened to the predicate ----------
//
// `param_provably_cannot_bind` above proves one shape (a plain `X&` to a
// class). S4 lets every refusal `refbind::ref_binding` makes HARD count as
// a proof too — but only where the refusal's own inputs are proven, since
// a loud verdict on a VALID program is a compile error while silence is
// only the status quo:
//   * both types are spelled with nothing an alias could hide (a cv, a
//     reference, a template argument): fundamental types, pointers to
//     them, and names pinned straight to a complete non-template class or
//     enumeration (`verdict_type_is_written`);
//   * a refusal that reads the argument's category reads a PROVEN one: a
//     named variable, or a member access `member_access_category` proves
//     (`lvalue_proven_for_verdict`); `arg_category`'s rvalue answers are
//     proofs already (refbind S2);
//   * a refusal of an UNRELATED pair (no conversion of the argument to
//     the referent at all, or one only a temporary could carry) also
//     needs that no user-defined conversion can reach the referent: no
//     conversion function on the argument's class (or its bases), and —
//     where the reference can bind a temporary — no converting
//     constructor on the referent's class.
// One unreadable thing answers false, and the caller goes silent for the
// whole call.

// A type spelled without any alias hop, through cv / one reference (the
// argument side) / pointers, down to a fundamental type or a name pinned
// straight to a complete, non-template class or enumeration.
bool verdict_type_is_written(const Node* t, bool allow_ref) {
    if (!t) return false;
    if (allow_ref && t->kind == NodeKind::ReferenceType) {
        if (t->children.empty() || !t->children[0]) return false;
        t = t->children[0].get();
    }
    for (int depth = 0; t && depth < 16; ++depth) {
        while (t && t->kind == NodeKind::QualifiedType) {
            if (t->children.empty() || !t->children[0]
                || (t->keyword_id != KeywordId::Const
                    && t->keyword_id != KeywordId::Volatile)) {
                return false;
            }
            t = t->children[0].get();
        }
        if (!t || t->is_dependent) return false;
        switch (t->kind) {
        case NodeKind::PointerType:
            if (t->children.empty() || !t->children[0]) return false;
            t = t->children[0].get();
            continue;
        case NodeKind::BuiltinType:
            return t->keyword_id != KeywordId::Auto
                && t->keyword_id != KeywordId::Decltype;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            if (value_category::alias_hop_through_pin(t)) return false;
            const Node* leaf = t;
            if (t->kind == NodeKind::QualifiedName && !t->resolved_decl
                && !t->children.empty() && t->children.back()) {
                leaf = t->children.back().get();
            }
            const Declaration* d = leaf->resolved_decl;
            if (!d || d->kind != DeclKind::Type || d->is_dependent
                || d->template_decl_node || !d->ast_node) {
                return false;
            }
            if (d->ast_node->kind == NodeKind::EnumDecl) return true;
            return d->ast_node->kind == NodeKind::ClassDecl
                && d->introduced_scope;
        }
        default:
            return false;
        }
    }
    return false;
}

// The complete class a WRITTEN type names at its top (through cv and one
// reference), or null for a fundamental / pointer / enumeration type.
const Declaration* verdict_class_of(const Node* t) {
    if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        t = t->children[0].get();
    }
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || (t->kind != NodeKind::NameRef
               && t->kind != NodeKind::QualifiedName)) {
        return nullptr;
    }
    const Node* leaf = t;
    if (t->kind == NodeKind::QualifiedName && !t->resolved_decl
        && !t->children.empty() && t->children.back()) {
        leaf = t->children.back().get();
    }
    const Declaration* d = leaf->resolved_decl;
    if (!d || d->kind != DeclKind::Type || !d->ast_node
        || d->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    return d;
}

// review A2 — a pack-flagged ParamDecl in a NON-template function is the
// comma-less C variadic `f(int...)` (= `f(int, ...)`, [dcl.fct]/3), which
// `decl_has_c_ellipsis` (a VariadicEllipsis sibling) does not see: the
// proofs treat it as unbounded arity.
bool verdict_has_pack_param(const Declaration& d) {
    if (!d.ast_node) return true;
    const Node& n = *d.ast_node;
    std::size_t pl = SIZE_MAX;
    if (n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl) pl = 1;
    else if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl) pl = 2;
    if (pl == SIZE_MAX || n.children.size() <= pl || !n.children[pl]) {
        return true;
    }
    for (const auto& c : n.children[pl]->children) {
        if (c && c->kind == NodeKind::ParamDecl && c->is_pack) return true;
    }
    return false;
}

const Node* verdict_class_body(const Declaration& cls) {
    if (!cls.ast_node) return nullptr;
    for (const auto& c : cls.ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) return c.get();
    }
    return nullptr;
}

std::vector<const Declaration*> concrete_member_bases(const Declaration* cd,
        SymbolTable& st, const InstanceRegistry* registry) {
        std::vector<const Declaration*> out(cd->bases.begin(),
                                            cd->bases.end());
        if (cd->template_decl_node || !cd->ast_node
            || cd->ast_node->kind != NodeKind::ClassDecl) {
            return out;
        }
        std::vector<const Node*> specs;
        for (const auto& c : cd->ast_node->children) {
            if (!c) continue;
            if (c->kind == NodeKind::BaseSpec) {
                specs.push_back(c.get());
            } else if (c->kind == NodeKind::BaseSpecList) {
                for (const auto& bs : c->children) {
                    if (bs && bs->kind == NodeKind::BaseSpec) {
                        specs.push_back(bs.get());
                    }
                }
            }
        }
        if (specs.size() != out.size()) return out;
        const Scope* inner = ::class_scope_of(*cd);
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (!out[i] || !out[i]->template_decl_node) continue;
            const Node* spec = specs[i];
            if (spec->children.empty() || !spec->children[0]) continue;
            const Declaration* inst = class_decl_for_type(
                *spec->children[0], st, inner ? inner : cd->introduced_scope,
                registry);
            if (inst && inst != cd && !inst->template_decl_node
                && inst->introduced_scope) {
                out[i] = inst;
            }
        }
        return out;
    }

// Every base specifier of `cls` resolved to a complete non-template
// class (`Declaration::bases` silently leaves out the ones it could not
// resolve, so the count is compared against the written specifiers).
bool verdict_bases_known(const Declaration& cls,
                         const std::vector<const Declaration*>* concrete = nullptr) {
    if (!cls.ast_node) return false;
    std::size_t specs = 0;
    for (const auto& c : cls.ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) ++specs;
        if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) {
                if (b && b->kind == NodeKind::BaseSpec) ++specs;
            }
        }
    }
    if (specs != (concrete ? concrete->size() : cls.bases.size())) return false;
    for (const Declaration* b : (concrete ? *concrete
            : std::vector<const Declaration*>(cls.bases.begin(), cls.bases.end()))) {
        if (!b || b->template_decl_node || !b->introduced_scope
            || !b->ast_node || b->ast_node->kind != NodeKind::ClassDecl) {
            return false;
        }
    }
    return true;
}

// No conversion function ([class.conv.fct]) anywhere in `cls` or its
// bases — so no expression of the class converts to anything but its
// own type and its bases ([over.best.ics], [dcl.init.ref]/5.1.2, 5.3.2).
// A member template, an unresolved base or a missing body answers false.
// A lambda's closure type (lowered to a `__lambda_N` ClassDecl).
bool verdict_is_closure_class(const Declaration* cls) {
    if (!cls) return false;
    if (cls->name.rfind("__lambda", 0) == 0) return true;
    return cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl
        && cls->ast_node->lambda_pointer_conversion
               != LambdaPointerConversion::NotClosure;
}

bool class_has_no_conversion_function(const Declaration& cls, int depth,
        SymbolTable* st = nullptr, const InstanceRegistry* registry = nullptr) {
    const auto bases = st ? concrete_member_bases(&cls, *st, registry)
        : std::vector<const Declaration*>(cls.bases.begin(), cls.bases.end());
    if (depth > 32 || !cls.introduced_scope || !verdict_bases_known(cls, &bases)) {
        return false;
    }
    // review B2 — a captureless closure converts to a pointer to function
    // ([expr.prim.lambda.closure]/8; a generic one through a conversion
    // TEMPLATE, /9), and the lowered class need not declare it: every
    // closure is read as having a conversion function.
    if (verdict_is_closure_class(&cls)) return false;
    const Node* body = verdict_class_body(cls);
    if (!body) return false;
    for (const auto& m : body->children) {
        if (m && m->kind == NodeKind::TemplateDecl) {
            const Node* fn = template_wrapped_decl(*m);
            if (!fn || (fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef)
                || fn->children.size() < 2 || !fn->children[1]) return false;
            const Node& name = *fn->children[1];
            if (name.kind != NodeKind::NameRef
                && (name.kind != NodeKind::OperatorName
                    || name.punct_id == PunctuatorId::Invalid)) return false;
        }
    }
    for (const auto& kv : cls.introduced_scope->by_name) {
        if (kv.first.size() > 9 && kv.first.substr(0, 9) == "operator ") {
            for (const Declaration* d : kv.second) {
                if (d && d->kind == DeclKind::Function) return false;
            }
        }
    }
    for (const Declaration* b : bases) {
        if (!class_has_no_conversion_function(*b, depth + 1, st, registry)) return false;
    }
    return true;
}

// No converting constructor ([class.conv.ctor]) in `cls`: every
// user-declared constructor takes no parameter, or is a non-explicit
// constructor whose FIRST parameter is a copy / move form (`[cv] X&` /
// `[cv] X&&`) — which [over.best.ics]/4 does not consider for this
// conversion. No constructor template, no `explicit` constructor with a
// parameter (see below), no `...` / pack parameter and no inheriting
// `using` may exist at all.
bool class_has_no_converting_ctor(const Declaration& cls) {
    const Node* body = verdict_class_body(cls);
    if (!body || !cls.introduced_scope) return false;
    for (const auto& m : body->children) {
        if (!m) continue;
        if (m->kind == NodeKind::TemplateDecl
            || m->kind == NodeKind::UsingDecl) {
            return false;
        }
    }
    const auto* hit = cls.introduced_scope->find_direct(cls.name);
    if (!hit) return true;
    for (const Declaration* d : *hit) {
        if (!d || d->kind != DeclKind::Function) continue;
        if (d->is_template) return false;
        if (!d->ast_node) return false;
        const Node& cd = *d->ast_node;
        if (cd.kind != NodeKind::CtorDecl && cd.kind != NodeKind::CtorDef) {
            continue;
        }
        // review C2 — `P(...)` / `P(int, ...)` / the comma-less
        // `P(int...)` take one argument whatever the fixed list says.
        if (decl_has_c_ellipsis(*d) || verdict_has_pack_param(*d)) {
            return false;
        }
        const int pc = param_count(*d);
        if (pc < 0) return false;
        if (pc == 0) continue;   // a default constructor converts nothing
        // review C1 — whether the constructor is callable with ONE
        // argument depends on default arguments a later (out-of-line)
        // declaration may add ([dcl.fct.default]/4: `P::P(int a, int b =
        // 0)`), so the parameter count of this declaration decides
        // nothing: any constructor with a first parameter that is not a
        // copy / move form may convert.
        // An `explicit` one-argument constructor converts nothing in a
        // copy-initialisation, but the IR's copy-initialisation check
        // names it ("the only constructor ... is explicit"), which says
        // more than this verdict would: left to it.
        if (d->is_explicit) return false;
        const Node* p0 = param_type_at(*d, 0);
        if (!p0) return false;
        if (p0->kind != NodeKind::ReferenceType || p0->children.empty()) {
            return false;   // `X(int)`, `X(X)`: converting (or unread)
        }
        const Node* r = p0->children[0].get();
        while (r && r->kind == NodeKind::QualifiedType && !r->children.empty()) {
            r = r->children[0].get();
        }
        if (!r || (r->kind != NodeKind::NameRef
                   && r->kind != NodeKind::QualifiedName)) {
            return false;
        }
        const Node* leaf = r;
        if (r->kind == NodeKind::QualifiedName && !r->resolved_decl
            && !r->children.empty() && r->children.back()) {
            leaf = r->children.back().get();
        }
        if (leaf->resolved_decl != &cls && leaf->text != cls.name) {
            return false;
        }
    }
    return true;
}

// The argument expression is PROVABLY an lvalue: a named variable (or
// parameter), or a member access whose category `member_access_category`
// proves. `arg_category`'s LValue answer is the general lvalue SHAPE
// rule, which a ranking may read but a verdict does not.
bool lvalue_proven_for_verdict(const Node& arg, SymbolTable& st,
                               const Scope* scope) {
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    if (e->kind == NodeKind::NameRef || e->kind == NodeKind::QualifiedName) {
        const Declaration* d = e->resolved_decl;
        if (!d && e->kind == NodeKind::QualifiedName && !e->children.empty()
            && e->children.back()) {
            d = e->children.back()->resolved_decl;
        }
        return d && d->kind == DeclKind::Variable;
    }
    if (e->kind == NodeKind::MemberAccess) {
        bool answered = false;
        const refbind::Category c =
            member_access_category(*e, st, scope, 0, answered);
        return answered && c == refbind::Category::LValue;
    }
    return false;
}

bool verdict_type_is_class(const Node* t) {
    if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        t = t->children[0].get();
    }
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t && verdict_class_of(t) != nullptr;
}

// refbind S4 — does argument `arg` (type `at`) PROVABLY not initialise
// parameter `pt` of candidate `cand`? On true, `why` says why, in words.
bool arg_provably_cannot_bind(const Node& pt, const Node& at, const Node& arg,
                              const Declaration& cand, SymbolTable& st,
                              const Scope* scope, std::string& why) {
    const std::string ps = spell_for_verdict(pt, st.target_info());
    // An expression has no reference type ([expr.type]/1): the reason
    // names the argument's type without the one the ranker may carry.
    const std::string as = spell_for_verdict(
        at.kind == NodeKind::ReferenceType && !at.children.empty()
            && at.children[0] ? *at.children[0] : at, st.target_info());
    if (ps == "?" || as == "?") return false;
    // The #1394 proof reads class-template specialisations by their
    // canonical spelling, which an instance body's half-substituted
    // member types can get wrong (`tget<U, Tail...>::at(s.tail_)` in
    // std/variant): TU-root walks only.
    if (g_record_unviable && param_provably_cannot_bind(pt, at, st, scope)) {
        why = "cannot bind non-const lvalue reference '" + ps
              + "' to a value of type '" + as + "'";
        return true;
    }
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    if (e->kind == NodeKind::InitList || e->kind == NodeKind::StringLit) {
        return false;
    }
    if (tree_has_dependent_name_ref(pt) || tree_has_dependent_name_ref(at)
        || tree_has_dependent_name_ref(arg)) {
        return false;
    }
    if (pt.kind != NodeKind::ReferenceType) {
        // A BY-VALUE parameter is copy-initialised from the argument
        // ([dcl.init]/17.6): with a class on either side only a
        // user-defined conversion joins two types that are not the same
        // class or derived from it. Read only where none can exist; two
        // non-class types are the ranker's business (a null pointer
        // constant converts to a pointer, which a type cannot show).
        if (!verdict_type_is_written(&pt, false)
            || !verdict_type_is_written(&at, true)) {
            return false;
        }
        const Declaration* pc = verdict_class_of(&pt);
        const Declaration* ac = verdict_class_of(&at);
        if (!pc && !ac) return false;
        if (pc && ac && (pc == ac || is_derived_from(ac, pc))) return false;
        // A closure's sole conversion yields a function pointer, which
        // cannot reach an unrelated class by a standard conversion.
        if (ac && !(pc && verdict_is_closure_class(ac))
            && !class_has_no_conversion_function(*ac, 0)) return false;
        if (pc && !class_has_no_converting_ctor(*pc)) return false;
        why = "no implicit conversion from '" + as + "' to '" + ps + "'";
        return true;
    }
    if (pt.children.empty() || !pt.children[0]) return false;
    // An unstamped ReferenceType is UNDEFINED (CLAUDE.md landmines).
    if (pt.punct_id != PunctuatorId::Amp
        && pt.punct_id != PunctuatorId::LogicalAnd) {
        return false;
    }
    const Node& referent = *pt.children[0];
    if (!verdict_type_is_written(&referent, false)
        || !verdict_type_is_written(&at, true)) {
        return false;
    }
    const refbind::Category cat = arg_category(arg, &at, st, scope);
    const refbind::Result r = refbind::ref_binding(
        at, top_cv_quals(at), cat, pt, st, scope,
        cand.owning_scope, /*allow_udc=*/true);
    if (r.verdict != refbind::Verdict::NotViable || !r.hard) return false;
    const bool rref = pt.punct_id == PunctuatorId::LogicalAnd;
    const unsigned rq = top_cv_quals(referent);
    const bool can_temp =
        rref || ((rq & kCvConst) != 0 && (rq & kCvVolatile) == 0);
    const bool lv = cat == refbind::Category::LValue
        && lvalue_proven_for_verdict(arg, st, scope);
    const bool rv = cat == refbind::Category::XValue
        || cat == refbind::Category::PRValue;
    // An unrelated pair: no user-defined conversion may reach the
    // referent — none out of the argument's class, and none into the
    // referent's class where the reference could bind its temporary.
    auto no_udc = [&]() {
        if (const Declaration* ac = verdict_class_of(&at)) {
            if (!(verdict_class_of(&referent) && verdict_is_closure_class(ac))
                && !class_has_no_conversion_function(*ac, 0)) return false;
        }
        if (can_temp) {
            if (const Declaration* pc = verdict_class_of(&referent)) {
                if (!class_has_no_converting_ctor(*pc)) return false;
            }
        }
        return true;
    };
    using refbind::Reason;
    switch (r.reason) {
    case Reason::CvDrop:
        // A related initialiser less cv-qualified than the referent. A
        // non-class PRVALUE has its cv dropped ([expr.type]/2), so the
        // refusal stands only for a reference that cannot take a
        // temporary at all, or a proven lvalue / xvalue / class object.
        if (!can_temp || lv || cat == refbind::Category::XValue
            || (cat == refbind::Category::PRValue
                && verdict_type_is_class(&at))) {
            why = "binding reference '" + ps + "' to "
                  + (lv ? "an lvalue" : "a value") + " of type '" + as
                  + "' discards qualifiers";
            return true;
        }
        return false;
    case Reason::NonConstLrefNeedsTemp:
        if (!no_udc()) return false;
        why = std::string("cannot bind ")
              + ((rq & kCvVolatile) != 0 && (rq & kCvConst) != 0
                     ? "volatile" : "non-const")
              + " lvalue reference '" + ps + "' to a value of type '" + as
              + "'";
        return true;
    case Reason::VolatileLrefFromRvalue:
        if (!rv || !no_udc()) return false;
        why = "cannot bind volatile lvalue reference '" + ps
              + "' to an rvalue of type '" + as + "'";
        return true;
    case Reason::RelatedLvalueToRref:
    case Reason::LvalueToRref:
        if (!lv) return false;
        why = "cannot bind rvalue reference '" + ps
              + "' to an lvalue of type '" + as + "'";
        return true;
    case Reason::RvalueToNonConstLref:
        if (!rv) return false;
        why = "cannot bind non-const lvalue reference '" + ps
              + "' to an rvalue of type '" + as + "'";
        return true;
    case Reason::IncompatibleReferent: {
        // No conversion at all. A pointer referent is never read here:
        // a null pointer constant (`0`) converts to it, and its TYPE is
        // all the ranker saw.
        const Node* rc = &referent;
        while (rc && rc->kind == NodeKind::QualifiedType
               && !rc->children.empty()) {
            rc = rc->children[0].get();
        }
        if (!rc || rc->kind == NodeKind::PointerType) return false;
        if (!no_udc()) return false;
        std::string rs = spell_for_verdict(referent, st.target_info());
        if (rs == "?") return false;
        why = "no implicit conversion from '" + as + "' to '" + rs + "'";
        return true;
    }
    default:
        return false;
    }
}

// refbind S4 — is non-template candidate `d` PROVABLY not viable for
// `args` (explicit arguments only; `arg_types` the ranker's inferred
// types, parallel)? Proven reasons: too many arguments for a parameter
// list without `...`, or one argument `arg_provably_cannot_bind`. On
// true, `why` names the reason; false is silence, never "viable".
bool candidate_provably_nonviable(const Declaration& d,
                                  const std::vector<const Node*>& args,
                                  const std::vector<NodePtr>& arg_types,
                                  SymbolTable& st, const Scope* scope,
                                  std::string& why) {
    if (d.kind != DeclKind::Function || d.is_template || !d.ast_node) {
        return false;
    }
    if (is_ctor_decl(d) || decl_has_c_ellipsis(d) || verdict_has_pack_param(d)) {
        return false;
    }
    const int pc = param_count(d);
    const int pmin = param_count_min(d);
    if (pc < 0 || pmin < 0) return false;
    if (args.size() > static_cast<std::size_t>(pc)) {
        why = "takes " + std::to_string(pc) + " argument"
              + (pc == 1 ? "" : "s") + ", "
              + std::to_string(args.size()) + " given";
        return true;
    }
    // Fewer than the non-defaulted parameters: a default argument may
    // live on another declaration ([dcl.fct.default]/4) — not read.
    if (args.size() < static_cast<std::size_t>(pmin)) return false;
    if (arg_types.size() != args.size()) return false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* pt = param_type_at(d, static_cast<int>(i));
        const Node* at = arg_types[i].get();
        if (!pt) return false;
        if (tree_has_dependent_name_ref(*pt)) return false;
        if (!at || !args[i]) continue;
        std::string w;
        if (arg_provably_cannot_bind(*pt, *at, *args[i], d, st, scope, w)) {
            why = "argument " + std::to_string(i + 1) + ": " + w;
            return true;
        }
    }
    return false;
}

// The message tail shared by every S4 verdict: `cands` (each spelled
// candidate with its proven reason), capped at four.
std::string verdict_candidate_list(
        const std::vector<std::pair<std::string, std::string>>& cands) {
    std::string msg;
    const std::size_t cap = 4;
    for (std::size_t i = 0; i < cands.size() && i < cap; ++i) {
        if (i) msg += ", ";
        msg += cands[i].first + " [" + cands[i].second + "]";
    }
    if (cands.size() > cap) {
        msg += ", ... (" + std::to_string(cands.size() - cap) + " more)";
    }
    return msg;
}

// The argument types of a call, spelled for the message; false when one
// has no type, is still dependent or has no canonical identity — the
// same refusals `note_unviable_call` has always made.
bool verdict_arg_list(const std::vector<const Node*>& args,
                      const std::vector<NodePtr>& arg_types,
                      std::string& out, const target::TargetInfo& ti) {
    if (arg_types.size() != args.size()) return false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (!args[i]) return false;
        const Node* t = arg_types[i].get();
        if (!t) return false;
        if (tree_has_dependent_name_ref(*args[i])) return false;
        if (tree_has_dependent_name_ref(*t)) return false;
        std::string s;
        if (!canonical::spell(*t, s, ti) || s.empty()) return false;
        if (i) out += ", ";
        out += s;
    }
    return true;
}

// #2133 — a member use on a concrete class whose using-declaration of
// `name` names a base instance lookup cannot determine
// (`class_using_set_undecided`): its set still holds a base TEMPLATE's
// primary entry, which the IR replaces by name — silently picking a
// derived overload that the using-declaration's member should have
// beaten. Recorded like an unviable call, so it reports only when the
// resolve fixpoint has converged and only for TU-root code.
void note_undecided_using(const Scope* class_scope, std::string_view name,
                          const Node& at, const target::TargetInfo& ti) {
    if (!g_record_unviable || g_template_body_depth || g_requirement_depth
        || !class_scope) {
        return;
    }
    if (!class_using_set_undecided(class_scope, name)) return;
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(at.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(at.start_loc.column);
    std::string cls = class_scope->owning_decl
        ? std::string(class_scope->owning_decl->name) : std::string("?");
    rec.message = "cannot determine which base class instance the "
                  "using-declaration of '" + std::string(name) + "' in '"
        + cls + "' names (the class template is a base more than once, "
                "or the qualifier names no instance)";
    g_unviable_calls.push_back(std::move(rec));
}

// A cached specialization cannot rescue a call whose template parameters
// provably cannot be deduced from braces. Report only if EVERY arity-matched
// candidate failed for that reason; unknown candidates keep the call open.
void note_nondeduced_braced_call(const Node& callee,
                                const std::vector<const Node*>& args,
                                const PickProbe& probe) {
    if (!g_record_unviable || g_template_body_depth || g_requirement_depth
        || probe.undecided || probe.ambiguous || probe.viable
        || probe.arity_matches <= 0
        || probe.braced_non_deduced != probe.arity_matches
        || tree_has_dependent_name_ref(callee)) return;
    for (const Node* arg : args) {
        if (!arg || tree_has_dependent_name_ref(*arg)) return;
    }
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(callee.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(callee.start_loc.column);
    rec.message = "no matching function for call to '" + callee_spelling(callee)
        + "': template argument cannot be deduced from a braced initializer list";
    g_unviable_calls.push_back(std::move(rec));
}

// #2235 — the PROOF that an explicit template-argument list is LONGER
// than every candidate's template-parameter list, which is ill-formed
// by count alone ([temp.deduct]/2): `f<int, int>(42)` against
// `template<class T> int f(T)`. Purely syntactic, so it holds only
// where the count is fixed: no candidate with a parameter pack (named
// or unnamed), no explicit PackExpansion argument, every candidate a
// function template. `widest` (optional) receives the longest list.
bool explicit_args_exceed_every_candidate(
        const std::vector<const Declaration*>& functions,
        const Node* tpl_args, std::size_t* widest) {
    if (functions.empty()) return false;
    if (!tpl_args || tpl_args->kind != NodeKind::TemplateArgList) return false;
    for (const auto& a : tpl_args->children) {
        if (!a || a->kind == NodeKind::PackExpansion) return false;
    }
    const std::size_t given = tpl_args->children.size();
    std::size_t w = 0;
    bool any_primary = false;
    for (const Declaration* d : functions) {
        // An instance (`pick<int>`, filed once some other call used it)
        // or an explicit specialisation is not a candidate of its own
        // ([temp.over]/1): its primary, also in the set, answers.
        if (d && d->kind == DeclKind::Function && d->is_specialization) {
            continue;
        }
        // A constructor in the set means the template-id names a CLASS
        // template (a functional cast): its arguments are the class's.
        if (!d || is_ctor_decl(*d)) return false;
        // Nor is a plain function: a template-id names only templates
        // (the same filter `pick_best` applies).
        if (d->kind == DeclKind::Function && !d->is_template) continue;
        if (d->kind != DeclKind::Function || !d->is_template
            || !d->template_decl_node
            || d->template_decl_node->kind != NodeKind::TemplateDecl
            || d->template_decl_node->children.empty()) return false;
        const Node* tps = d->template_decl_node->children[0].get();
        if (!tps || tps->kind != NodeKind::TemplateParamList) return false;
        for (const auto& tp : tps->children) {
            if (!tp || tp->is_pack) return false;
        }
        if (tps->children.size() >= given) return false;
        w = std::max(w, tps->children.size());
        any_primary = true;
    }
    if (!any_primary) return false;
    if (widest) *widest = w;
    return true;
}

// #2235 review — may argument-dependent lookup still widen the
// candidate set? A qualified callee is never looked up by ADL. An
// unqualified one is complete only when every argument's type is known,
// non-dependent and has a canonical identity: an unknown or dependent
// type (`t` of a closure hoisted out of a template, an NSDMI or
// default-argument lambda, a lambda inside a generic lambda) may bring
// in an associated namespace's wider overload at instantiation.
bool adl_set_complete(const Node& callee, const std::vector<NodePtr>& arg_types,
                      std::size_t n_args, const target::TargetInfo& ti) {
    const Node* head = &callee;
    if (head->kind == NodeKind::TemplateId && !head->children.empty()
        && head->children[0]) {
        head = head->children[0].get();
    }
    if (head->kind == NodeKind::QualifiedName) return true;
    if (arg_types.size() != n_args) return false;
    // Every name in the type must be pinned to a non-parameter entity: a
    // hoisted closure's `T` is a bare, unpinned NameRef that the speller
    // still spells.
    // A QualifiedName (`std::string`, `N::X`) is judged by its own pin
    // or its leaf's: the qualifier components are lookup steps that carry
    // no pin of their own.
    auto bad_pin = [](const Node* n) {
        return !n || !n->resolved_decl
               || n->resolved_decl->kind == DeclKind::TemplateParam;
    };
    std::function<bool(const Node&)> pinned = [&](const Node& n) -> bool {
        if (n.kind == NodeKind::QualifiedName) {
            const Node* leaf = n.children.empty() ? nullptr
                                                  : n.children.back().get();
            if (bad_pin(&n) && bad_pin(leaf)) return false;
            // #2240 — a template-id QUALIFIER component (`N::Box<T>` in
            // `N::Box<T>::type`) carries no pin of its own, but its
            // ARGUMENTS still must be pinned: a hoisted `T` there is as
            // dependent as anywhere else.
            for (std::size_t k = 0; k + 1 < n.children.size(); ++k) {
                const Node* q = n.children[k].get();
                if (!q || q->kind != NodeKind::TemplateId) continue;
                for (std::size_t a = 1; a < q->children.size(); ++a) {
                    if (q->children[a] && !pinned(*q->children[a])) return false;
                }
            }
            // A template-id leaf's arguments still count.
            if (leaf && leaf->kind == NodeKind::TemplateId) return pinned(*leaf);
            return true;
        }
        if (n.kind == NodeKind::NameRef && bad_pin(&n)) return false;
        for (const auto& c : n.children) {
            if (c && !pinned(*c)) return false;
        }
        return true;
    };
    for (const NodePtr& t : arg_types) {
        if (!t || tree_has_dependent_name_ref(*t) || !pinned(*t)) return false;
        std::string spelled;
        if (!canonical::spell(*t, spelled, ti) || spelled.empty()) return false;
    }
    return true;
}

// #2235 — the verdict: the ranker already drops each such candidate;
// "all dropped for that reason" becomes a diagnostic. Silent in
// template bodies, requirements and when the ranker is undecided.
void note_excess_explicit_args(Node& callee,
                               const std::vector<const Declaration*>& functions,
                               const Node* tpl_args,
                               const PickProbe& probe,
                               std::size_t n_args,
                               bool member_call, const target::TargetInfo& ti) {
    if (g_template_body_depth || g_requirement_depth || g_verdict_mute_depth
        || probe.undecided || probe.viable) return;
    if (tree_has_dependent_name_ref(callee)) return;
    if (!member_call && !adl_set_complete(callee, probe.arg_types, n_args, ti)) {
        return;
    }
    std::size_t widest = 0;
    if (!explicit_args_exceed_every_candidate(functions, tpl_args, &widest)) {
        return;
    }
    // An instance body (recording disarmed, see
    // `resolve_one_instance_tree`): the body may be an eagerly
    // instantiated member nobody uses, so the verdict is STAMPED and the
    // lowerer reports it only for a body it actually lowers.
    if (!g_record_unviable) {
        callee.excess_template_args_accepted =
            static_cast<std::uint16_t>(std::min<std::size_t>(widest, 0xfffe) + 1);
        return;
    }
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(callee.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(callee.start_loc.column);
    rec.message = "no matching function for call to '" + callee_spelling(callee)
        + "': too many template arguments ("
        + std::to_string(tpl_args->children.size())
        + " given, at most " + std::to_string(widest) + " accepted)";
    g_unviable_calls.push_back(std::move(rec));
}

// #1394 — the one place that decides whether a null pick is a VERDICT
// ("no candidate can ever accept these arguments") or merely this
// walk's silence. Every test below asks "could the ranker read this?",
// and a single unreadable thing abandons the whole call: a false
// rejection is a compile error on valid code, while silence is only
// the status quo.
// refbind S4 — where a proven verdict goes: the TU-root walk RECORDS it
// (drained by `report_unviable_calls` once the fixpoint converged); an
// instance-body walk, which records nothing (eager instantiation, see
// `resolve_one_instance_tree`), STAMPS `stamp_on` instead, and the
// lowerer reports it only for a body it actually lowers — so neither
// path leaves the null pick to an IR re-pick by name.
bool unviable_verdict_wanted() {
    return g_record_unviable || g_instance_body_depth > 0;
}

void record_or_stamp_unviable(Node& stamp_on, const Node& at,
                              std::string message) {
    if (g_record_unviable) {
        UnviableCall rec;
        rec.loc.line = static_cast<std::uint32_t>(at.start_loc.line);
        rec.loc.column = static_cast<std::uint32_t>(at.start_loc.column);
        rec.message = std::move(message);
        g_unviable_calls.push_back(std::move(rec));
    } else if (g_instance_body_depth > 0) {
        stamp_on.call_proven_unviable = true;
    }
}

void note_unviable_call(Node& callee,
                        const std::vector<const Node*>& args,
                        const std::vector<const Declaration*>& functions,
                        const PickProbe& probe,
                        SymbolTable& st,
                        const Scope* scope) {
    if (!unviable_verdict_wanted() || probe.undecided) return;
    // A call in an uninstantiated template body is ranked against
    // arguments that do not exist yet; a call inside a requirement fails
    // the requirement, not the program; and a body under
    // `g_verdict_mute_depth` is judged through its closure-class copy.
    if (g_template_body_depth > 0 || g_requirement_depth > 0
        || g_verdict_mute_depth > 0) {
        return;
    }
    // The callee must NAME the candidate set. A TemplateId callee adds
    // explicit-argument filtering on top of the ranker, and a callable
    // object / expression callee is not a name at all.
    if (callee.kind != NodeKind::NameRef
        && callee.kind != NodeKind::QualifiedName) return;
    if (functions.empty()) return;
    // Exactly "every candidate the RANKER judged said no": a
    // wrong-arity call (nothing reached the ranker) keeps its existing
    // #294-family diagnostic, and an ambiguity (survivors exist, no
    // unique best) is `validate_ambiguous_calls`' verdict, not this
    // one.
    if (probe.arity_matches <= 0 || probe.viable != 0) return;
    if (probe.arg_types.size() != args.size()) return;

    // The PROOF. `pick_best` refusing every candidate is not on its own
    // a reason to reject a program: cpplet's ranker refuses plenty of
    // VALID calls it cannot model yet (a user-defined conversion at an
    // argument, a braced initializer, a `std::thread`-shaped variadic
    // template — the general verdict without this gate rejected 40 unit
    // tests, each a live ranker gap, listed in the report). So the
    // verdict speaks only where the refusal is INDEPENDENTLY provable:
    // every candidate the ranker judged must have a parameter position
    // that [dcl.init.ref] forbids binding — a plain `X&` to a class,
    // against an argument of a provably different type that cannot
    // convert. One candidate we cannot prove abandons the whole call.
    //
    // refbind S4 (#2273) — the proof is `candidate_provably_nonviable`:
    // the #1394 `X&` shape, every HARD `refbind::ref_binding` refusal
    // whose inputs are themselves proven, or too many arguments. A
    // candidate whose refusal is Unknown, unmodelled or dependent keeps
    // the whole call silent, as before.
    std::vector<std::pair<std::string, std::string>> proven;
    for (const Declaration* d : functions) {
        if (!d || d->kind != DeclKind::Function) return;
        // A template candidate's parameters are patterns, not types:
        // deduction, not [dcl.init.ref], decides them.
        if (d->is_template) return;
        std::string why;
        if (!candidate_provably_nonviable(*d, args, probe.arg_types, st,
                                          scope, why)) {
            return;
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }

    // No type, still dependent, or no canonical identity: silence.
    std::string arg_list;
    if (!verdict_arg_list(args, probe.arg_types, arg_list, st.target_info())) return;

    std::string msg = "no matching function for call to '"
                      + callee_spelling(callee) + "' with argument types ("
                      + arg_list + "); candidates: "
                      + verdict_candidate_list(proven);
    record_or_stamp_unviable(callee, callee, std::move(msg));
}

// The object of a member call, in words: "a const lvalue".
std::string verdict_object_spelling(const ObjectArg& object) {
    std::string s = object.is_const ? "a const" : "a non-const";
    if (object.is_volatile) s += " volatile";
    s += object.is_rvalue ? " rvalue object" : " lvalue object";
    return s;
}

// refbind S4 (#2273) — the member-call twin of `note_unviable_call`:
// the receiver's cv and category are KNOWN (`object`), nothing was
// picked, the ranker refused every candidate, and each refusal is
// PROVEN — the implicit object parameter cannot bind the object
// (`object_param_rank`, #2043's proof) or one argument cannot bind its
// parameter (`candidate_provably_nonviable`). Before S4 this call stayed
// unpinned and the IR's `repick_method_by_score` chose among the same
// candidates by name, blind to category and cv.
void note_unviable_member_call(Node& method, std::string_view name,
                               const std::vector<const Declaration*>& fns,
                               const std::vector<const Node*>& args,
                               const PickProbe& probe,
                               const ObjectArg& object,
                               SymbolTable& st, const Scope* scope) {
    if (!unviable_verdict_wanted() || g_template_body_depth > 0
        || g_requirement_depth > 0 || g_verdict_mute_depth > 0) {
        return;
    }
    if (probe.undecided || probe.ambiguous || probe.viable != 0
        || probe.arity_matches <= 0 || fns.empty()) {
        return;
    }
    if (probe.arg_types.size() != args.size()) return;
    std::vector<std::pair<std::string, std::string>> proven;
    for (const Declaration* d : fns) {
        if (!d || d->kind != DeclKind::Function || d->is_template) return;
        std::string why;
        if (object_param_rank(*d, object) == kRankIncompat) {
            why = "its implicit object parameter cannot bind "
                  + verdict_object_spelling(object);
        } else if (!candidate_provably_nonviable(*d, args, probe.arg_types,
                                                 st, scope, why)) {
            return;
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }
    std::string arg_list;
    if (!verdict_arg_list(args, probe.arg_types, arg_list, st.target_info())) return;
    record_or_stamp_unviable(method, method,
        "no matching member function for call to '"
        + std::string(name) + "' on " + verdict_object_spelling(object)
        + " with argument types (" + arg_list + "); candidates: "
        + verdict_candidate_list(proven));
}

// Is `d` a user-declared COPY assignment operator of `cls`
// ([class.copy.assign]/1: a non-template `operator=` with exactly one
// parameter of type `X`, `X&`, `const X&`, `volatile X&` or `const
// volatile X&`)? Declaring one suppresses BOTH implicit assignment
// operators: the copy one outright, the move one by /4.
bool is_user_copy_assignment(const Declaration& d, const Declaration& cls) {
    if (d.kind != DeclKind::Function || d.is_template) return false;
    if (param_count(d) != 1 || decl_has_c_ellipsis(d)) return false;
    const Node* p = param_type_at(d, 0);
    if (!p) return false;
    if (p->kind == NodeKind::ReferenceType) {
        if (p->punct_id != PunctuatorId::Amp || p->children.empty()) {
            return false;
        }
        p = p->children[0].get();
    }
    while (p && p->kind == NodeKind::QualifiedType && !p->children.empty()) {
        p = p->children[0].get();
    }
    if (!p || p->kind != NodeKind::NameRef) return false;
    return p->resolved_decl == &cls;
}

// refbind S4 (#2273) — `x = y` on a class object whose `operator=`
// overloads ALL provably refuse. The candidate set is the class's own
// `operator=` declarations ([over.match.oper]/3.1; an assignment
// operator is never a non-member, and there is no built-in candidate
// for a class left operand, [over.built]/19), plus the implicitly-
// declared copy / move assignment operators unless the class declares a
// copy assignment operator itself (which suppresses both). Each written
// candidate is refused by its implicit object parameter (receiver cv /
// category known) or by `candidate_provably_nonviable` on the right
// operand; the implicit pair by the receiver's cv, or by a right operand
// that converts to the class in no way at all.
// Before S4 the null pick fell to the IR's `operator=` fallback, which
// ran one of the refused overloads by name.
void note_unviable_assignment(const Node& op_node,
                              const std::vector<const Node*>& args,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (!g_record_unviable || g_template_body_depth > 0
        || g_requirement_depth > 0 || g_verdict_mute_depth > 0) {
        return;
    }
    if (args.size() != 2 || !args[0] || !args[1]) return;
    if (tree_has_dependent_name_ref(*args[0])
        || tree_has_dependent_name_ref(*args[1])) {
        return;
    }
    NodePtr lhs_t = infer_operand_type(*args[0], st, scope, registry);
    if (!lhs_t || !verdict_type_is_written(lhs_t.get(), true)) return;
    const Declaration* cls = verdict_class_of(lhs_t.get());
    if (!cls || !cls->introduced_scope
        || cls->introduced_scope->kind != ScopeKind::Class) {
        return;
    }
    std::vector<Declaration*> own;
    class_own_member_set(cls->introduced_scope, "operator=", own);
    bool user_copy = false;
    std::vector<const Declaration*> fns;
    for (const Declaration* d : own) {
        if (!d || d->kind != DeclKind::Function || d->is_template) return;
        // A using-declared base `operator=` joins the set from another
        // class: not read.
        if (d->owning_scope != cls->introduced_scope) return;
        if (is_user_copy_assignment(*d, *cls)) user_copy = true;
        fns.push_back(d);
    }
    // The receiver, as far as it is PROVEN: its cv from its written type,
    // its category from the expression.
    bool object_known = false;
    ObjectArg object;
    {
        const unsigned cv = top_cv_quals(*lhs_t);
        object.is_const = (cv & kCvConst) != 0;
        object.is_volatile = (cv & kCvVolatile) != 0;
        const refbind::Category c =
            arg_category(*args[0], lhs_t.get(), st, scope);
        if (c == refbind::Category::LValue
            && lvalue_proven_for_verdict(*args[0], st, scope)) {
            object_known = true;
        } else if (c == refbind::Category::XValue
                   || c == refbind::Category::PRValue) {
            object.is_rvalue = true;
            object_known = true;
        }
    }
    const std::vector<const Node*> rhs{args[1]};
    std::vector<NodePtr> rhs_t;
    rhs_t.push_back(infer_operand_type(*args[1], st, scope, registry));
    if (!rhs_t[0]) return;
    std::vector<std::pair<std::string, std::string>> proven;
    for (const Declaration* d : fns) {
        std::string why;
        if (object_known && object_param_rank(*d, object) == kRankIncompat) {
            why = "its implicit object parameter cannot bind "
                  + verdict_object_spelling(object);
        } else if (!candidate_provably_nonviable(*d, rhs, rhs_t, st, scope,
                                                 why)) {
            return;
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }
    if (!user_copy) {
        // The implicitly-declared copy / move assignment operators are
        // candidates too ([class.copy.assign]/2-4 — the copy one, maybe
        // defined as deleted, whenever no copy assignment is declared).
        // Both are non-const, unqualified members taking `[const] X&` /
        // `X&&`: refused for a const / volatile object, or when the
        // right operand does not convert to `X` at all — not `X` or a
        // class derived from it, no conversion function out of its
        // class, no converting constructor of `X`.
        std::string why;
        if (object.is_const || object.is_volatile) {
            why = std::string("its implicit object parameter cannot bind a ")
                  + (object.is_const ? "const" : "volatile") + " object";
        } else {
            const Node* rt = rhs_t[0].get();
            if (!verdict_type_is_written(rt, true)) return;
            const Declaration* rc = verdict_class_of(rt);
            if (rc && (rc == cls || is_derived_from(rc, cls))) return;
            if (rc && !class_has_no_conversion_function(*rc, 0)) return;
            if (!class_has_no_converting_ctor(*cls)) return;
            const Node* e = args[1];
            while (e->kind == NodeKind::ParenExpr && !e->children.empty()
                   && e->children[0]) {
                e = e->children[0].get();
            }
            if (e->kind == NodeKind::InitList) return;
            why = "no implicit conversion from '" + spell_for_verdict(*rt, st.target_info())
                  + "' to '" + std::string(cls->name) + "'";
        }
        const std::string cn(cls->name);
        proven.emplace_back("operator=(const " + cn + "&) (implicit)", why);
        proven.emplace_back("operator=(" + cn + "&&) (implicit)", why);
    }
    if (proven.empty()) return;
    std::string arg_list;
    if (!verdict_arg_list(rhs, rhs_t, arg_list, st.target_info())) return;
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(op_node.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(op_node.start_loc.column);
    rec.message = "no viable 'operator=' for assignment to an object of type '"
        + spell_for_verdict(*lhs_t, st.target_info()) + "' from argument type (" + arg_list
        + "); candidates: " + verdict_candidate_list(proven);
    g_unviable_calls.push_back(std::move(rec));
}

// refbind S4 (#2273) — an overloaded operator (`a + b`, `-a`, `a += b`)
// none of whose candidates is viable, every refusal PROVEN. The set of
// [over.match.oper]/3 is complete only where it can be read whole:
//   * the member candidates — the left operand's class's OWN `operator@`
//     set (a class with bases that declares none is not read);
//   * the non-member candidates — `functions`, the visible + ADL set
//     `resolve_operator` ranked;
//   * no built-in candidate ([over.built]): every class operand has no
//     conversion function, so no operand converts to anything a built-in
//     operator takes;
//   * no rewritten candidate: comparisons (`==` `!=` `<` `>` `<=` `>=`
//     `<=>`, [over.match.oper]/3.4) are not judged here, nor are the
//     operators whose built-in reading needs no conversion (`,`, unary
//     `&`), the postfix forms (their dummy `int`), and `=` `->` `[]`
//     `()` `&&` `||`.
void note_unviable_operator(const Node& op_node,
                            const std::vector<const Node*>& args,
                            std::string_view name,
                            const std::vector<const Declaration*>& functions,
                            SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry) {
    if (!g_record_unviable || g_template_body_depth > 0
        || g_requirement_depth > 0 || g_verdict_mute_depth > 0) {
        return;
    }
    if (op_node.kind != NodeKind::BinaryOp && op_node.kind != NodeKind::UnaryOp) {
        return;
    }
    static const char* const kNotJudged[] = {
        "operator==", "operator!=", "operator<", "operator>", "operator<=",
        "operator>=", "operator<=>", "operator,", "operator=", "operator->",
        "operator->*", "operator[]", "operator()", "operator&&",
        "operator||", "operator++", "operator--",
    };
    for (const char* n : kNotJudged) {
        if (name == n) return;
    }
    if (op_node.kind == NodeKind::UnaryOp && name == "operator&") return;
    if (args.empty() || args.size() > 2) return;
    std::vector<NodePtr> types;
    bool any_class = false;
    for (const Node* a : args) {
        if (!a || tree_has_dependent_name_ref(*a)) return;
        NodePtr t = infer_operand_type(*a, st, scope, registry);
        if (!t || !verdict_type_is_written(t.get(), true)) return;
        if (const Declaration* c = verdict_class_of(t.get())) {
            if (!class_has_no_conversion_function(*c, 0)) return;
            any_class = true;
        }
        types.push_back(std::move(t));
    }
    if (!any_class) return;
    std::vector<std::pair<std::string, std::string>> proven;
    // The member candidates of the left operand's class.
    if (const Declaration* lc = verdict_class_of(types[0].get())) {
        if (!lc->introduced_scope
            || lc->introduced_scope->kind != ScopeKind::Class) {
            return;
        }
        std::vector<Declaration*> own;
        class_own_member_set(lc->introduced_scope, name, own);
        if (own.empty() && !lc->bases.empty()) return;
        ObjectArg object;
        bool object_known = false;
        const unsigned cv = top_cv_quals(*types[0]);
        object.is_const = (cv & kCvConst) != 0;
        object.is_volatile = (cv & kCvVolatile) != 0;
        const refbind::Category c =
            arg_category(*args[0], types[0].get(), st, scope);
        if (c == refbind::Category::LValue
            && lvalue_proven_for_verdict(*args[0], st, scope)) {
            object_known = true;
        } else if (c == refbind::Category::XValue
                   || c == refbind::Category::PRValue) {
            object.is_rvalue = true;
            object_known = true;
        }
        const std::vector<const Node*> explicit_args(args.begin() + 1,
                                                     args.end());
        std::vector<NodePtr> explicit_types;
        for (std::size_t i = 1; i < types.size(); ++i) {
            explicit_types.push_back(deep_copy(*types[i]));
        }
        for (const Declaration* d : own) {
            if (!d || d->kind != DeclKind::Function || d->is_template
                || d->owning_scope != lc->introduced_scope) {
                return;
            }
            std::string why;
            if (object_known && object_param_rank(*d, object) == kRankIncompat) {
                why = "its implicit object parameter cannot bind "
                      + verdict_object_spelling(object);
            } else if (!candidate_provably_nonviable(*d, explicit_args,
                                                     explicit_types, st,
                                                     scope, why)) {
                return;
            }
            proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
        }
    }
    // The non-member candidates.
    for (const Declaration* d : functions) {
        if (!d || d->kind != DeclKind::Function || d->is_template) return;
        if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class) {
            return;   // a member reached through lookup: not read
        }
        std::string why;
        if (!candidate_provably_nonviable(*d, args, types, st, scope, why)) {
            return;
        }
        proven.emplace_back(candidate_spelling(*d, st.target_info()), std::move(why));
    }
    if (proven.empty()) return;
    std::string arg_list;
    if (!verdict_arg_list(args, types, arg_list, st.target_info())) return;
    UnviableCall rec;
    rec.loc.line = static_cast<std::uint32_t>(op_node.start_loc.line);
    rec.loc.column = static_cast<std::uint32_t>(op_node.start_loc.column);
    rec.message = "no viable '" + std::string(name)
        + "' for operand types (" + arg_list + "); candidates: "
        + verdict_candidate_list(proven);
    g_unviable_calls.push_back(std::move(rec));
}

// c6f7 — an alias is not a type ([dcl.typedef]/2): an object declared
// through a type ALIAS (`using M = E<unsigned>; M m; m()` — every
// `std::minstd_rand` / `std::mt19937` engine of <random>) has the class
// the alias names, and [over.call.object]/1 looks for `operator()` in
// THAT class. The object-call collector and its instance twin below
// both read the variable's declared type slot, found `TypeAlias` there
// instead of a class and declined — the call was never dispatched, and
// `auto v = m();` stayed `auto`. Peeled with the one alias chase
// `infer_type` uses (the pin first, then lookup from the scope the
// variable was declared in), then the reference / cv wrappers the
// alias itself may carry, the same way the callers peel the slot.
static const Node* peel_object_type_alias(const Node* t, SymbolTable& st,
                                          const Scope* from,
                                          const InstanceRegistry* registry) {
    if (!t) return t;
    const Node* un = peel_type_alias_chain(t, st, from, registry);
    if (!un || un == t) return t;
    while (un && (un->kind == NodeKind::ReferenceType
                  || un->kind == NodeKind::QualifiedType)
           && !un->children.empty()) {
        un = un->children[0].get();
    }
    return un ? un : t;
}

// w31 — `specialization_for_template_id` lives in specialize.cpp since
// w110 (#2122): the scope builder reads the same pick for a
// using-declaration whose qualifier names a class-template
// specialisation.

// c6f4b — [over.call.object]/1: the `operator()` overloads a call
// THROUGH the variable `d` (an object of class type — a lambda, a
// function object, a CPO / niebloid like `ranges::begin`) considers.
// Appends them to `functions` and answers whether it found any. Hoisted
// out of `resolve_callee`'s callable-object arm so the resolver and
// `infer_type` (through `call_operator_for_object_call`) collect ONE
// set: a second copy would drift the way the key spellers did.
// CB-106 (hoisted for #1940) — the registry instance a receiver's
// TemplateId type names (`V<int>`, `std::less<int*>`), spelled with the
// scope-walk contract, retried with the bare leaf head when the head is
// qualified. `canon_out` receives the first spelling (for the
// member-call trace). Null when none is filed.
static const Instance* find_receiver_tid_instance(
        SymbolTable& st, const InstanceRegistry& registry, const Node& base,
        const char* what, std::string* canon_out) {
    std::string instance_canon;
    // #1049 A5/A7 — CHECK the speller's verdict. A failed spell
    // leaves the partially-appended text behind (`tuple<`,
    // `function<R(`); probing the registry with it can only ever
    // MISS (a filed key always closes its `>`), but it charged a
    // map lookup and reported a bogus `asked=` under
    // CPPLET_DBG_KEYS.
    const bool spelled = spell_tid_canonical(base, instance_canon, st.target_info());
    if (!spelled) keydbg::note_unspellable(instance_canon, "member-call receiver");
    keydbg::Context kctx(&base, &st, what);
    const Instance* inst = nullptr;
    if (spelled && !instance_canon.empty()) {
        inst = registry.find(instance_canon);
    }
    if (canon_out) *canon_out = instance_canon;
    if (!inst && !base.children.empty() && base.children[0]
        && base.children[0]->kind == NodeKind::QualifiedName
        && !base.children[0]->children.empty()
        && base.children[0]->children.back()) {
        Node bare;
        bare.kind = NodeKind::TemplateId;
        auto leaf_ptr = std::make_unique<Node>();
        leaf_ptr->kind = NodeKind::NameRef;
        leaf_ptr->text = base.children[0]->children.back()->text;
        bare.children.push_back(std::move(leaf_ptr));
        if (base.children.size() >= 2 && base.children[1]) {
            bare.children.push_back(deep_copy(*base.children[1]));
        }
        std::string bare_canon;
        if (spell_tid_canonical(bare, bare_canon, st.target_info())
            && !bare_canon.empty()) {
            inst = registry.find(bare_canon);
        }
    }
    return inst;
}

// The member (Class) scope of an instance, or null.
static const Scope* instance_class_scope(const Instance* inst) {
    if (!inst || !inst->decl || !inst->decl->introduced_scope) return nullptr;
    const Scope* inst_scope = inst->decl->introduced_scope;
    if (inst_scope->kind != ScopeKind::Class) {
        for (const Scope* c : inst_scope->children) {
            if (c && c->kind == ScopeKind::Class) {
                inst_scope = c;
                break;
            }
        }
    }
    return inst_scope->kind == ScopeKind::Class ? inst_scope : nullptr;
}

// #1940 — the core of the collector, keyed on the OBJECT's type node
// rather than on a variable: [over.call.object]/1 asks only for the
// class type of the postfix-expression, so a named object (`l(1, 2)`)
// and a class prvalue (`Less{}(1, 2)`, `Less()(1, 2)`) reach ONE
// candidate set. `from` is the scope the type is spelled in (the
// variable's declaring scope for a named object).
static bool collect_call_operators_of_type(
        SymbolTable& st, const Node* t, const Scope* from,
        const InstanceRegistry* registry,
        std::vector<const Declaration*>& functions);

bool collect_object_call_operators(SymbolTable& st,
                                   const Declaration& d,
                                   const Scope* scope,
                                   std::vector<const Declaration*>& functions,
                                   const InstanceRegistry* registry) {
    if (d.kind != DeclKind::Variable) return false;
    const Node* t = nullptr;
    if (d.synthesized_type) t = d.synthesized_type.get();
    else if (d.ast_node
             && (d.ast_node->kind == NodeKind::VarDecl
                  || d.ast_node->kind == NodeKind::ParamDecl
                  || d.ast_node->kind == NodeKind::FieldDecl)
             && !d.ast_node->children.empty()) {
        t = d.ast_node->children[0].get();
    }
    // #2045 — decltype may query a call before resolve_auto has
    // rewritten its variable. infer_type already owns deduction through
    // an auto initializer; use that answer for the same candidate set.
    NodePtr inferred;
    const Node* anchor = t;
    while (anchor && (anchor->kind == NodeKind::ReferenceType
                       || anchor->kind == NodeKind::QualifiedType)
           && !anchor->children.empty())
        anchor = anchor->children[0].get();
    if (anchor && anchor->kind == NodeKind::BuiltinType
        && anchor->keyword_id == KeywordId::Auto) {
        Node name;
        name.kind = NodeKind::NameRef;
        name.text = d.name;
        name.resolved_decl = &d;
        inferred = infer_type(name, st, scope, registry);
        if (inferred) t = inferred.get();
    }
    if (!t) return false;
    return collect_call_operators_of_type(
        st, t, d.owning_scope ? d.owning_scope : scope, registry, functions);
}

static bool collect_call_operators_of_type(
        SymbolTable& st, const Node* t, const Scope* from,
        const InstanceRegistry* registry,
        std::vector<const Declaration*>& functions) {
    // Peel a single `ReferenceType` / `QualifiedType` wrapper —
    // an `auto&& self` of closure-class type carries the
    // class NameRef inside a ReferenceType; the call-through
    // semantics are identical.
    while (t && (t->kind == NodeKind::ReferenceType
                  || t->kind == NodeKind::QualifiedType)
           && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t) return false;
    t = peel_object_type_alias(t, st, from, nullptr);
    // The type slot may be a bare `NameRef` (`Less cmp`) OR a
    // class-template instance `TemplateId(Cls, args)` (`Less
    // <int> cmp` or a deduced `Less<T>` inside a function
    // template body). For TemplateId, treat its head NameRef
    // as the class-name to look up; the class's
    // `introduced_scope` reaches the (template-defined)
    // `operator()` via `find_direct` the same way the bare
    // NameRef path does.
    // Build the lookup path. For a bare NameRef or
    // TemplateId(NameRef, …) the path is just the leaf. For
    // a QualifiedName head (`std::less<int>` style) the path
    // walks the full namespace chain so the lookup actually
    // finds the template in `std::` instead of failing
    // unqualified inside `main`. The QualifiedName's
    // resolved_decl pin is already populated by
    // `mark_dependent_names`, but lookup wants the path
    // re-walked through scope so that explicit / partial
    // specs in the namespace surface too.
    // Short-circuit: if the type slot already carries a
    // `resolved_decl` pin on its name component, use that
    // declaration directly. Without this, an `auto cl =
    // make_clz(1);` whose deduced type is a bare
    // `TemplateId(NameRef __ClosureN, …)` in another
    // namespace can't be relocated by ordinary lookup from
    // the call site's scope chain (the call lives in `main`,
    // the type in `std::ranges`, with no using-directive
    // connecting them) — the callable-object dispatch went
    // inert and the templated `operator()` never got
    // instantiated. The explicit-construct shape
    // (`std::ranges::Cls<int> cl{1};`) sidesteps this because
    // the type slot is already a `QualifiedName` carrying
    // the path. CB-210.
    const Declaration* pinned_type = nullptr;
    {
        const Node* head_for_pin = nullptr;
        if (t->kind == NodeKind::NameRef) {
            head_for_pin = t;
        } else if (t->kind == NodeKind::TemplateId
                   && !t->children.empty()
                   && t->children[0]) {
            head_for_pin = t->children[0].get();
            if (head_for_pin->kind == NodeKind::QualifiedName
                && !head_for_pin->children.empty()
                && head_for_pin->children.back()) {
                head_for_pin = head_for_pin->children.back().get();
            }
        } else if (t->kind == NodeKind::QualifiedName
                   && !t->children.empty()
                   && t->children.back()) {
            head_for_pin = t->children.back().get();
        }
        if (head_for_pin
            && head_for_pin->resolved_decl
            && head_for_pin->resolved_decl->kind == DeclKind::Type
            && head_for_pin->resolved_decl->introduced_scope) {
            pinned_type = head_for_pin->resolved_decl;
        }
    }
    std::vector<std::string_view> tpath;
    if (t->kind == NodeKind::NameRef) {
        tpath.push_back(t->text);
    } else if (t->kind == NodeKind::TemplateId
               && !t->children.empty()) {
        const Node& tid_head = *t->children[0];
        if (tid_head.kind == NodeKind::NameRef) {
            tpath.push_back(tid_head.text);
        } else if (tid_head.kind == NodeKind::QualifiedName) {
            for (const auto& c : tid_head.children) {
                if (c && c->kind == NodeKind::NameRef) {
                    tpath.push_back(c->text);
                }
            }
        }
    } else if (t->kind == NodeKind::QualifiedName) {
        for (const auto& c : t->children) {
            if (c && c->kind == NodeKind::NameRef) {
                tpath.push_back(c->text);
            }
        }
    }
    if (tpath.empty() && !pinned_type) return false;
    LookupRequest tr;
    tr.path = tpath;
    // Use the variable's own owning scope as the lookup base
    // so the type name resolves where the variable was
    // declared, not where the call site sits. Without this,
    // `ns::func(5)` (where `func` is `inline constexpr fn{}`
    // inside `ns`) tries to look up `fn` from `main` and
    // misses, leaving the callable-object dispatch inert and
    // the templated `operator()` un-instantiated. CB-102.
    tr.from_scope = const_cast<Scope*>(from);
    tr.kind = LookupKind::Ordinary;
    LookupResult tres = pinned_type ? LookupResult{}
                                    : lookup(st, tr);
    if (pinned_type) {
        tres.candidates.push_back(
            const_cast<Declaration*>(pinned_type));
    }
    // Class-template name lookups can surface both the primary
    // template Declaration and one or more specialisations
    // (`std::less` + `std::less<void>` etc.) — they share the
    // bare name. Walk the candidate list and pick the first
    // `DeclKind::Type` whose `introduced_scope` reaches
    // `operator()` via the class-scope drill below. For the
    // common case of "primary defines the methods, specialisations
    // override behaviour with their own bodies", picking the
    // primary is fine — `lower_call_expr`'s subsequent
    // `find_method` on the variable's concrete IR class is the
    // ground truth for which body actually runs.
    const Declaration* cls = nullptr;
    // Prefer the primary template (or only Type) over an
    // explicit specialisation so the `select_specialization`
    // call below sees the canonical template Declaration.
    // Explicit-spec lookup will route to the right body via
    // its own match.
    for (const Declaration* cand : tres.candidates) {
        if (cand->kind != DeclKind::Type) continue;
        if (!cand->introduced_scope) continue;
        if (cand->is_specialization) continue;
        cls = cand;
        break;
    }
    if (!cls) {
        for (const Declaration* cand : tres.candidates) {
            if (cand->kind == DeclKind::Type && cand->introduced_scope) {
                cls = cand;
                break;
            }
        }
    }
    if (!cls) return false;

    // Specialisation-aware class-scope selection. When the
    // variable's type is a `TemplateId(Tmpl, <args>)` (or
    // `<>` defaulted), and `Tmpl` has explicit / partial
    // specialisations, prefer the spec whose pattern matches
    // the requested args — its body owns the operator()
    // shape the user actually wrote (e.g.
    // `equal_to<void>` has a template operator(),
    // `equal_to<T>` for `T != void` has a plain
    // `operator()(const T&, const T&)`). Falls back to the
    // primary's scope when no spec matches.
    const Declaration* class_decl = cls;
    if (t->kind == NodeKind::TemplateId) {
        if (const Declaration* spec = specialization_for_template_id(st, *cls, *t)) {
            class_decl = spec;
        }
    }

    // Locate the Class scope. For a non-template class
    // `introduced_scope` IS the Class scope directly. For a
    // class template it's the wrapping `TemplateParams` scope
    // — drill in to find the inner Class scope so the per-
    // class `operator()` is reachable via `find_direct`.
    const Scope* class_scope = class_decl->introduced_scope;
    if (class_scope->kind != ScopeKind::Class) {
        for (Scope* child : class_scope->children) {
            if (child && child->kind == ScopeKind::Class) {
                class_scope = child;
                break;
            }
        }
    }
    // #1940 — CB-106 for an object of class-template-INSTANCE type
    // (`Less<int>{}(1, 2)`, `std::less<int*>{}(p, q)`): the primary's
    // `operator()(const T&, const T&)` still spells the primary's `T`,
    // so the picker can rank it against nothing; the filed instance's
    // own member scope holds it with `T` substituted — the same
    // receiver-instance scope member access reads.
    // w110 (#2122) — also when a PARTIAL / explicit specialisation's
    // pattern was picked above: the filed instance is built from that
    // same pattern, and only its scope holds the members with the
    // arguments substituted and its using-declarations mapped onto the
    // base instances (an overload chain `using ov<Ts...>::operator();`
    // through `ov<T, Ts...>`). The pattern body stays the answer when
    // no instance is filed (an explicit specialisation is no instance).
    if (registry) {
        const Node* tid = t;
        if (tid->kind == NodeKind::QualifiedName && !tid->children.empty()
            && tid->children.back()
            && tid->children.back()->kind == NodeKind::TemplateId) {
            tid = tid->children.back().get();
        }
        if (tid->kind == NodeKind::TemplateId) {
            if (const Scope* is = instance_class_scope(
                    find_receiver_tid_instance(
                        st, *registry, *tid,
                        "scope-walk (object-call receiver)", nullptr))) {
                class_scope = is;
            }
        }
    }
    // w10 (#1791) — the class's OWN set by the one producer
    // (lookup.h `class_own_member_set`), as member access reads it:
    // `using Base::operator(); int operator()(double);` keeps the
    // base's `operator()(int)` a candidate, and a class-template
    // base's using-declared operators are the instance's.
    std::vector<Declaration*> own_ops;
    class_own_member_set(class_scope, std::string_view("operator()"),
                         own_ops);
    note_undecided_using(class_scope, std::string_view("operator()"), *t, st.target_info());
    // #2133 — [class.member.lookup]/5: a class that declares no
    // `operator()` has its bases' merged set, by the walk member access
    // runs (a declaring base contributes ITS own set, so `G<T> : D<T>`
    // with D's `using B<T>::operator();` sees B<T>'s). Left empty, the
    // IR's name-only fallback took D's own operator, which hides the
    // using-introduced one by name. An ambiguous merge stays unpinned.
    if (own_ops.empty() && class_scope->owning_decl
        && !class_scope->owning_decl->bases.empty()) {
        bool base_ambiguous = false;
        collect_class_base_members(class_scope->owning_decl,
                                   std::string_view("operator()"), own_ops,
                                   base_ambiguous);
        if (base_ambiguous) return false;
    }
    if (own_ops.empty()) return false;
    for (Declaration* op : own_ops) {
        if (op->kind == DeclKind::Function) functions.push_back(op);
    }
    return !functions.empty();
}

// c6f4b — CB-135's receiver half, hoisted with the collector above:
// when the variable `d` has a class-template-INSTANCE type (`S<int> s;
// s(42)`), the instance Declaration that owns the member-template
// `operator()` a pick materialises / looks up under
// (`S<int>::operator()<int>`). Null for a non-template class.
static const Declaration* outer_class_instance_of_type(
        SymbolTable& st, const InstanceRegistry& registry,
        const Node* rt, const Scope* from);

const Declaration* object_call_outer_class_instance(
        SymbolTable& st, const InstanceRegistry& registry,
        const Declaration& d) {
    if (d.kind != DeclKind::Variable) return nullptr;
    const Node* rt = nullptr;
    if (d.synthesized_type) rt = d.synthesized_type.get();
    else if (d.ast_node
             && (d.ast_node->kind == NodeKind::VarDecl
                  || d.ast_node->kind == NodeKind::ParamDecl
                  || d.ast_node->kind == NodeKind::FieldDecl)
             && !d.ast_node->children.empty()) {
        rt = d.ast_node->children[0].get();
    }
    return outer_class_instance_of_type(st, registry, rt, d.owning_scope);
}

// #1940 — the type-node core of the above (shared with the class-prvalue
// callee route).
static const Declaration* outer_class_instance_of_type(
        SymbolTable& st, const InstanceRegistry& registry,
        const Node* rt, const Scope* from) {
    while (rt
           && (rt->kind == NodeKind::ReferenceType
                || rt->kind == NodeKind::QualifiedType)
           && !rt->children.empty()) {
        rt = rt->children[0].get();
    }
    rt = peel_object_type_alias(rt, st, from, &registry);
    // For `std::Cls<...>`, the type slot is a `QualifiedName`
    // wrapping the TemplateId at its leaf. Peel to the leaf so
    // the canonical lookup hits the registry the same way as
    // the unqualified `Cls<...>` spelling. CB-135 follow-on.
    if (rt && rt->kind == NodeKind::QualifiedName
        && !rt->children.empty() && rt->children.back()
        && rt->children.back()->kind == NodeKind::TemplateId) {
        rt = rt->children.back().get();
    }
    if (!rt || rt->kind != NodeKind::TemplateId) return nullptr;
    // Build the canonical from the bare class name (strip
    // any namespace prefix on the TemplateId head) — the
    // instance registry keys instances by their bare name
    // within the owning namespace, so `foo::D<int>` is
    // registered as `D<int>`. Without this strip the CB-135
    // path missed namespace-scoped class-template instances,
    // leaving the materialised `operator()` without
    // `owning_class` and the body's member accesses
    // unresolved ("ambiguous or unresolved name" on `lo_` /
    // `hi_`). CB-140.
    std::string outer_canon;
    if (!rt->children.empty() && rt->children[0]) {
        const Node& bare_head =
            canonical::template_id_head_leaf(*rt->children[0]);
        // #1049 A5 — the shared `bare head + args` frame.
        // SCOPE-WALK contract: the head through
        // `spell_tid_canonical` at its own defaults, the args
        // through the strip-default variant so a nested TID
        // arg (`vector<int>::iterator` whose `vector<int>` got
        // its allocator default filled in place) re-spells the
        // way the registry recorded it. CB-135 follow-on.
        if (!canonical::spell_template_id(
                bare_head,
                rt->children.size() >= 2 ? rt->children[1].get()
                                         : nullptr,
                [](const Node& n, std::string& o, const target::TargetInfo& ti) {
                    return spell_tid_canonical(n, o, ti);
                },
                [](const Node& n, std::string& o, const target::TargetInfo& ti) {
                    return spell_tid_canonical_arg_strip_filled(n, o, ti);
                },
                outer_canon, st.target_info())) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    keydbg::Context kctx(rt, &st, "scope-walk strip-filled (CB-135)");
    const Instance* spec = registry.find(outer_canon);
    if (!spec) {
        // Retry with trailing template-param defaults
        // completed inside the args (`equal_to<>` →
        // `equal_to<void>`) — see
        // spell_tid_canonical_fill_defaults.
        std::string filled;
        if (spell_tid_canonical_fill_defaults(*rt, filled, st.target_info())) {
            spec = registry.find(filled);
        }
    }
    if (spec && spec->decl && spec->decl->is_specialization) {
        return spec->decl;
    }
    return nullptr;
}

// #2031 — the candidate set of an ordinary call `f(args)`: lookup at
// the call (the #1601 pin re-scope included), the #682 filter, the
// callable-object re-target and the ADL merge. ONE collection shared by
// `resolve_callee` and the unevaluated ranker `pick_unevaluated_call`,
// so a `decltype` operand ranks exactly the set a real call does.
// False when the callee spells no lookup path.
struct CallCandidates {
    LookupResult res;
    std::vector<const Declaration*> functions;
    std::vector<const Node*> args_v;
    bool went_callable_object = false;
};
bool collect_call_candidates(SymbolTable& st, const Node& callee,
                             Scope* scope, const Node& args,
                             const InstanceRegistry* registry,
                             CallCandidates& out) {
    auto path = callee_path(callee, st);
    if (path.empty()) return false;

    LookupRequest req;
    req.path = path;
    const Node* lookup_name = &callee;
    if (callee.kind == NodeKind::TemplateId && !callee.children.empty()
        && callee.children[0]) lookup_name = callee.children[0].get();
    req.from_scope = path.size() == 1 && lookup_name->ordinary_lookup_scope
        ? const_cast<Scope*>(lookup_name->ordinary_lookup_scope) : scope;
    req.kind = LookupKind::Ordinary;
    req.definition_context = path.size() == 1 && !is_global_qualified_name(callee);
    // #1242 — a leading `::` names the global namespace exactly: the
    // candidate set comes from THERE, never from the enclosing class
    // (where a member of the same name would hide it) or a block.
    apply_global_qualifier(st, callee, req);
    const bool global_qualified = is_global_qualified_name(callee);
    // #1601 r2 — an unqualified name is looked up AT the call: a scope
    // whose every declaration of it comes later has not declared it yet
    // ([basic.scope.pdecl]), so the walk goes on outward — the #682
    // filter below only drops late candidates beside a visible one, and
    // a later `D::h` hid an earlier `::h` completely. An instantiated
    // body or an alias copy carries the DEFINITION's `tu_order`, so the
    // same point serves the template's definition context too.
    LookupResult& res = out.res;
    // #1931 — a range-for's rewritten `begin(__range)` / `end(__range)`
    // ([stmt.ranged]/1.3) is looked up in the associated namespaces
    // ONLY: no ordinary lookup, so an enclosing class's own `begin`
    // neither hides the ADL set nor joins it.
    const bool adl_only = callee.kind == NodeKind::NameRef
        && callee.is_adl_only && path.size() == 1 && !global_qualified;
    if (adl_only) {
        res = LookupResult{};
    } else {
        res = (path.size() == 1 && !global_qualified)
            ? lookup_visible_at(st, req, callee.tu_order)
            : lookup(st, req);
    }
    // #1601 — [temp.res]/[temp.dep.candidate]: an unqualified callee
    // name already BOUND where it was written keeps that binding's
    // candidate set when it is carried somewhere else. An alias
    // template's type-id is copied to its USE site (`A::Ref<int>` =
    // `decltype(mk<int>())` expanded inside `namespace B`), where
    // ordinary lookup from the use scope finds `B::mk` and hides the
    // `A::mk` the alias's own scope bound: `A::Ref<int>` then denoted
    // `int`, not `int&`, silently. When the use-site set does not
    // contain the pinned function, the set is looked up in the pin's
    // OWN namespace scope instead — only when that set contains the
    // pin, so a hidden friend (never found by ordinary lookup) and a
    // stale pin change nothing. ADL at the use site still merges
    // below. A class-scope pin is left alone: an instance's members
    // are separate declarations from the primary's the pin may name.
    if (!adl_only && path.size() == 1 && !global_qualified) {
        const Node* nm = &callee;
        if (nm->kind == NodeKind::TemplateId && !nm->children.empty()
            && nm->children[0]) {
            nm = nm->children[0].get();
        }
        const Declaration* pin = nm->kind == NodeKind::NameRef
            ? nm->resolved_decl : nullptr;
        auto holds = [](const LookupResult& r, const Declaration* d) {
            return std::find(r.candidates.begin(), r.candidates.end(), d)
                   != r.candidates.end();
        };
        if (pin && (pin->kind == DeclKind::Function
                    || pin->kind == DeclKind::Variable)
            && pin->owning_scope
            && (pin->owning_scope->kind == ScopeKind::Namespace
                || pin->owning_scope->kind == ScopeKind::Global)
            && pin->owning_scope != scope
            && !holds(res, pin)) {
            // #1601 r2 — the pin's scope set as seen at the DEFINITION
            // (the callee's own position): a pin the definition could
            // not see is not trusted (`holds` fails → nothing changes),
            // and the set it yields replaces only the use-site ORDINARY
            // set ([temp.dep.candidate]); ADL at the use site is merged
            // below, and the #682 filter still drops late overloads.
            LookupRequest def_req = req;
            def_req.from_scope = pin->owning_scope;
            LookupResult def_res =
                lookup_visible_at(st, def_req, callee.tu_order);
            if (!def_res.is_ambiguous && holds(def_res, pin)) {
                res = std::move(def_res);
            }
        }
    }
    if (res.is_ambiguous) return true;
    // #682: point-of-declaration filtering applies to unqualified
    // ordinary lookup only. A qualified name names a scope, not a point
    // in the TU, and the ADL merge below is the point-of-instantiation
    // half of two-phase lookup — both stay unfiltered.
    auto& functions = out.functions;
    functions = filter_functions(res, path.size() == 1 ? &callee : nullptr,
                                 &st.target_info());

    // Callable-object dispatch: if the callee is a Variable whose
    // type is a class with `operator()` in its scope, re-target the
    // call through that operator. Closes the loop on lambdas —
    // `auto f = lambda; f(args)` resolves to the closure class's
    // call operator. Also handles qualified-name CPOs (`ns::func(5)`
    // where `func` is a `constexpr fn{}` with a templated
    // `operator()`) — the qualified-name path was originally
    // gated on `path.size() == 1`, leaving templated CPOs at the
    // post-resolve `find_method` fallback which doesn't drive
    // template instantiation. CB-102.
    bool& went_callable_object = out.went_callable_object;
    if (functions.empty()) {
        for (const Declaration* d : res.candidates) {
            if (collect_object_call_operators(st, *d, scope, functions,
                                              registry)) {
                went_callable_object = true;
                break;
            }
        }
    }

    // Collect args once — both ADL and the picker need them.
    auto& args_v = out.args_v;
    if (args.kind == NodeKind::ArgList) {
        args_v.reserve(args.children.size());
        for (const auto& c : args.children) args_v.push_back(c.get());
    }

    // Argument-dependent lookup: only for unqualified callees, and
    // only when ordinary lookup didn't surface a hiding local. We
    // extend (never replace) the candidate set, so passing through
    // both sources and deduping by ast_node is the safe merge.
    // The associated set includes both namespaces (for non-friend
    // free functions) and classes (for inline-defined hidden friends).
    // #1242 — `::f(x)` is a QUALIFIED name even though only one
    // component survives the parser's strip, and
    // [basic.lookup.argdep]/1 excludes qualified names from ADL.
    if (path.size() == 1 && !global_qualified && adl_allowed(res)) {
        // #1931 — the ADL-only range-for call hands the registry through
        // so the range's class-template INSTANCE contributes its hidden
        // friends, the same set `rewrite_range_for_to_adl` saw.
        auto assoc = associated_entities(args_v, st, scope,
                                         adl_only ? registry : nullptr);
        auto adl = adl_lookup_functions(path[0], assoc.namespaces, assoc.classes);
        if (!adl.empty()) {
            functions = dedupe_by_ast_node(functions, adl);
            // The ADL merge can re-introduce a forward declaration that
            // `filter_functions` already dropped (the same free function
            // is reachable by both ordinary lookup and ADL). Re-run the
            // redeclaration collapse so a forward-decl + definition pair
            // doesn't tie the picker into an ambiguity. CB-167.
            drop_forward_redeclarations(functions);
        }
    }

    return true;
}

void resolve_callee(SymbolTable& st,
                     InstanceRegistry& registry,
                     Diagnostics& diagnostics,
                     Node& callee, Scope* scope,
                     const Node& args) {
    callee.excess_template_args_accepted = 0;
    callee.call_proven_unviable = false;
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, args, &registry, cc)) {
        return;
    }
    LookupResult& res = cc.res;
    auto& functions = cc.functions;
    auto& args_v = cc.args_v;
    const bool went_callable_object = cc.went_callable_object;

    if (res.is_ambiguous) {
        if (unviable_verdict_wanted() && !g_template_body_depth
            && !g_requirement_depth && !g_verdict_mute_depth)
            record_or_stamp_unviable(callee, callee,
                "qualified lookup of '" + callee_spelling(callee) + "' is ambiguous");
        return;
    }
    bool qualified_free_set = is_global_qualified_name(callee)
        || callee.kind == NodeKind::QualifiedName;
    for (const Declaration* d : functions)
        qualified_free_set &= d && !d->is_template && function_namespace_owner(d);
    if (functions.empty()) return;
    const Node* tpl_args = explicit_template_args_of(callee);
    // #1394 — the probe is what turns "no winner" into a VERDICT at
    // the pin site below; it also owns the arg-type cache, so nothing
    // is inferred twice.
    PickProbe probe;
    ObjectArg object;
    bool object_known = false;
    if (went_callable_object) {
        for (const Declaration* d : res.candidates) {
            if (d && d->kind == DeclKind::Variable) {
                object_known = variable_object_arg(*d, scope, object, st);
                break;
            }
        }
    }
    PickResult pick = pick_best(functions, args_v, st, scope, tpl_args,
                                 nullptr, &probe, object_known ? &object : nullptr,
                                 qualified_free_set, qualified_free_set);
    // CB-135: callable-object dispatch on a class-template
    // instance (`s(42)` where `s : S<int>`) picked the inner
    // member-template `operator()`. Find the receiver's
    // class-template instance Declaration so the instantiator
    // can register the materialised method under the
    // substituted class name (`S<int>::operator()<int>`, not
    // `S::operator()<int>`) — that's the canonical class
    // prefix `collect_one_function` matches against when
    // attaching the new method to its owning IR Class. Mirrors
    // the same fix in `resolve_member_call`.
    const Declaration* cb135_outer_class_inst = nullptr;
    if (went_callable_object && pick.template_decl) {
        for (const Declaration* d : res.candidates) {
            if (const Declaration* o =
                    object_call_outer_class_instance(st, registry, *d)) {
                cb135_outer_class_inst = o;
                break;
            }
        }
    }
    // #2373: resolve an unevaluated call normally, but do not demand a
    // function body merely to read a non-dependent explicit return type.
    // Calls using default arguments retain their instantiation path: those
    // defaults themselves must be checked even in an unevaluated operand.
    const Declaration* signature_only = nullptr;
    if (g_decltype_depth && pick.template_decl && !went_callable_object) {
        const Declaration& d = *pick.template_decl;
        const Node* fn = d.ast_node;
        int fixed = param_count(d);
        if (fn && fn->children.size() > 2 && fn->children[2]) {
            for (const auto& p : fn->children[2]->children)
                if (p && p->kind == NodeKind::ParamDecl && p->is_pack) --fixed;
        }
        if (fn && (fn->kind == NodeKind::FuncDef || fn->kind == NodeKind::FuncDecl)
            && !fn->children.empty() && fn->children[0]
            && fixed >= 0 && args_v.size() >= static_cast<std::size_t>(fixed)
            && !return_needs_deduction(*fn->children[0])) {
            signature_only = &d;
        }
    }
    const Declaration* picked = signature_only ? signature_only : cb135_outer_class_inst
        ? materialise_pick_with_outer(pick, cb135_outer_class_inst,
                                       st, registry, diagnostics)
        : materialise_pick(pick, st, registry, diagnostics);
    // C8 / P2573 — the "call to deleted function" diagnostic is
    // emitted at IR-lower time (see `lower_call.cpp`), where every
    // call shape (single-overload direct, multi-overload picker,
    // ctor call) routes through a single target-resolution choke
    // point. Emitting here as well would double-report the multi-
    // overload case.
    if (picked) {
        callee.resolved_decl = picked;
        // For TemplateId callees, also pin `resolved_decl` on the
        // inner NameRef — `lower_call_expr` reads it from there to
        // keep the `callee.kind == NameRef` fast path uniform.
        if (callee.kind == NodeKind::TemplateId
            && !callee.children.empty()
            && callee.children[0]->kind == NodeKind::NameRef) {
            callee.children[0]->resolved_decl = picked;
        }
        // For QualifiedName callees pin on the leaf NameRef too so
        // the IR lowerer's `name_node->resolved_decl` path picks
        // up the binding for chains like `using T = …; T::method`.
        // EXCEPT when the picked target came from callable-object
        // dispatch — there the leaf is the receiver Variable
        // (`func`), and the lower-time callable-object branch needs
        // to recover `&func` as the `this` arg via the leaf's
        // original Variable binding. Re-pinning to the operator()
        // would force the call to drop the implicit `this`. CB-102.
        if (callee.kind == NodeKind::QualifiedName
            && !went_callable_object
            && !callee.children.empty()
            && callee.children.back()
            && callee.children.back()->kind == NodeKind::NameRef) {
            callee.children.back()->resolved_decl = picked;
        }
    } else if (!went_callable_object) {
        // #1394 — the missing `else`. Nothing was picked: either the
        // ranker refused every candidate (the verdict) or this walk
        // simply could not decide (silence). `note_unviable_call`
        // owns that distinction; without it the callee keeps whatever
        // ORDINARY LOOKUP pinned and the call runs.
        //
        // Callable-object dispatch is excluded: there the candidate
        // set is a class's `operator()` overloads reached through a
        // VARIABLE, and the receiver is not one of `args_v`, so the
        // arity and the argument list the probe recorded describe a
        // different call than the one being judged.
        if ((probe.reference_ambiguity
             || (qualified_free_set && probe.ambiguous && probe.namespace_ambiguity)) && !probe.undecided
            && unviable_verdict_wanted() && !g_template_body_depth
            && !g_requirement_depth && !g_verdict_mute_depth) {
            std::string arg_spelling;
            if (verdict_arg_list(args_v, probe.arg_types, arg_spelling, st.target_info())) {
                record_or_stamp_unviable(callee, callee,
                    "call to function '" + callee_spelling(callee)
                    + "' is ambiguous (no candidate has the best argument conversions)");
            }
        }
        note_nondeduced_braced_call(callee, args_v, probe);
        note_excess_explicit_args(callee, functions, tpl_args, probe,
                                  args_v.size(), /*member_call=*/false, st.target_info());
        note_unviable_call(callee, args_v, functions, probe, st, scope);
    }
}

// Strip a single PointerType wrapper if present — used to map `p->m`
// (where p is `T*`) to "look up `m` in T's class scope".
const Node& strip_pointer(const Node& t) {
    if (t.kind == NodeKind::PointerType && !t.children.empty()) {
        return *t.children[0];
    }
    return t;
}

// Peel cv-qualifiers and references off a type-shape node to reach
// the underlying class name / TemplateId. A `const`-qualified
// receiver lowers its type to `QualifiedType(const, …)`; without
// peeling, member-call resolution couldn't extract the class path
// for `cs.method(args)` on a const object and reported "method not
// found" — most visibly for *template* members, whose dispatch
// depends on this semantic resolution (non-template members fall
// back to IR-layer `find_method`). CB-173.
const Node& strip_cv_ref(const Node& t) {
    const Node* n = &t;
    for (int i = 0; i < 4; ++i) {
        if ((n->kind == NodeKind::QualifiedType
              || n->kind == NodeKind::ReferenceType)
            && !n->children.empty() && n->children[0]) {
            n = n->children[0].get();
        } else {
            break;
        }
    }
    return *n;
}

// Value category of a method-call receiver expression (AST level):
// true for an rvalue (prvalue/xvalue), false for an lvalue. Mirrors
// the IR-layer `ast_receiver_is_rvalue`. CB-162.
//
// #2043 r2 — the three-valued half first (`receiver_value_category`,
// the value category read off a call's DECLARED RETURN TYPE and a
// cast's TARGET TYPE); only a receiver it cannot prove falls to the
// historical guess below (every call and cast an rvalue), which feeds
// nothing stronger than `narrow_ref_qualified_members`' preference.
enum class RecvCat { Unknown, LValue, RValue };
RecvCat receiver_value_category(const Node& e, SymbolTable* st = nullptr,
                                const Scope* scope = nullptr);

bool member_receiver_is_rvalue(const Node& e) {
    switch (receiver_value_category(e)) {
        case RecvCat::LValue: return false;
        case RecvCat::RValue: return true;
        case RecvCat::Unknown: break;
    }
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return member_receiver_is_rvalue(*e.children[0]);
    }
    if (e.kind == NodeKind::CallExpr || e.kind == NodeKind::CastExpr
        || e.kind == NodeKind::NamedCast) {
        return true;
    }
    if (e.kind == NodeKind::MemberAccess) {
        if (e.punct_id == PunctuatorId::Arrow) return false;
        return !e.children.empty() && e.children[0]
            && member_receiver_is_rvalue(*e.children[0]);
    }
    return false;  // NameRef / ThisExpr / `*p` / subscript → lvalue
}

// Best-effort const-ness of a method-call receiver (AST level): a
// NameRef to a `const`-declared variable, or a parenthesised such.
// Defaults false — full cv-tracking isn't modelled, but the common
// non-const-lvalue monadic-op receiver is handled. CB-162.
bool member_receiver_is_const(const Node& e) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return member_receiver_is_const(*e.children[0]);
    }
    if (e.kind == NodeKind::NameRef && e.resolved_decl
        && e.resolved_decl->ast_node) {
        const Node& d = *e.resolved_decl->ast_node;
        if ((d.kind == NodeKind::VarDecl || d.kind == NodeKind::ParamDecl)
            && !d.children.empty() && d.children[0]) {
            const Node* ty = d.children[0].get();
            // Peel reference to reach the cv-qualified referent.
            if (ty->kind == NodeKind::ReferenceType
                && !ty->children.empty() && ty->children[0]) {
                ty = ty->children[0].get();
            }
            return ty && ty->kind == NodeKind::QualifiedType
                && ty->keyword_id == KeywordId::Const;
        }
    }
    // A call's result is const iff the callee's return type is const-
    // qualified (`const T f()` prvalue receiver → `const&&`). CB-162 edge.
    if (e.kind == NodeKind::CallExpr && !e.children.empty()
        && e.children[0]) {
        const Node& callee = *e.children[0];
        const Declaration* fd = nullptr;
        if (callee.kind == NodeKind::NameRef) {
            fd = callee.resolved_decl;
        } else if (callee.kind == NodeKind::MemberAccess
                   && callee.children.size() >= 2 && callee.children[1]) {
            fd = callee.children[1]->resolved_decl;
        }
        if (fd && fd->ast_node && !fd->ast_node->children.empty()
            && fd->ast_node->children[0]) {
            const Node* rt = fd->ast_node->children[0].get();
            return rt->kind == NodeKind::QualifiedType
                && rt->keyword_id == KeywordId::Const;
        }
    }
    return false;
}

// #2043 — [over.match.funcs]/4-5 + [over.ics.rank]/3.2.3, 3.2.6: the
// implicit object parameter of member `d` against the receiver `obj`,
// as a conversion rank. The ONE rule every member ranker applies
// (through `pick_best`'s `ObjectArg`):
//   * a STATIC member has no object parameter → `kNoObjectIcs`, never
//     better or worse than another candidate's, whatever the receiver;
//   * a const receiver cannot bind a non-const member's `O&` / `O&&`
//     → NOT VIABLE (not merely worse);
//   * `&`-qualified: a non-const one needs an lvalue (a `const&` one
//     binds an rvalue too); `&&`-qualified needs an rvalue;
//   * an unqualified member binds any value category (/5);
//   * binding a const member to a non-const receiver adds cv
//     (`kRankCvAdjust`, 3.2.6); a `&`-qualified member bound to an
//     rvalue is worse than a `&&`-qualified one (3.2.3 — which does
//     NOT apply to an unqualified member).
int object_param_rank(const Declaration& d, const ObjectArg& obj) {
    if (d.is_static_member) return kNoObjectIcs;
    if (d.kind != DeclKind::Function) return kNoObjectIcs;
    if (obj.is_const && !d.is_const_method) return kRankIncompat;
    const bool method_volatile = d.ast_node && d.ast_node->is_volatile_method;
    if (obj.is_volatile && !method_volatile) return kRankIncompat;
    int rank = kRankExact;
    switch (member_ref_qual(&d)) {
        case MemberRefQual::Lvalue:
            if (obj.is_rvalue) {
                if (!d.is_const_method || method_volatile) return kRankIncompat;
                rank += 5;
            }
            break;
        case MemberRefQual::Rvalue:
            if (!obj.is_rvalue) return kRankIncompat;
            break;
        case MemberRefQual::None:
            break;
    }
    if (d.is_const_method && !obj.is_const) rank += kRankCvAdjust;
    if (method_volatile && !obj.is_volatile) rank += kRankCvAdjust;
    return rank;
}

// #2043 — the receiver's cv, three-valued: a member ranker applies the
// implicit object parameter ONLY when the answer is KNOWN, and an
// Unknown receiver keeps the pre-#2043 ranking (no object ICS) — so a
// receiver whose const-ness this does not model can never pin a member
// the object cannot call. Known shapes: a variable / parameter of a
// declared class or cv-class type (through references, and a pointer's
// pointee for `->`), `this` in a member function, `a.b` / `p->b` over a
// known base and a non-`mutable` field, a call's declared return.
enum class RecvCv { NonConst = 0, Const = 1, Volatile = 2, ConstVolatile = 3, Unknown = 4 };

bool receiver_cv_has(RecvCv cv, unsigned bit) {
    return cv != RecvCv::Unknown && (static_cast<unsigned>(cv) & bit) != 0;
}

RecvCv combine_receiver_cv(RecvCv own, RecvCv inherited, bool is_mutable) {
    if (own == RecvCv::Unknown || inherited == RecvCv::Unknown)
        return RecvCv::Unknown;
    unsigned inherited_bits = static_cast<unsigned>(inherited);
    if (is_mutable) inherited_bits &= ~1u;
    return static_cast<RecvCv>(static_cast<unsigned>(own) | inherited_bits);
}

RecvCv type_node_cv(const Node* t, int hops);
RecvCv type_node_cv(const Node* t) { return type_node_cv(t, 0); }

RecvCv type_node_cv(const Node* t, int hops) {
    while (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t) return RecvCv::Unknown;
    // #2043 r2 — a plain alias (`using const_reference = const T&;` in
    // an instance) is followed through its PINNED declaration, the one
    // hop `value_category` owns; bounded, an alias TEMPLATE is not
    // followed (below: Unknown).
    if (hops < 8) {
        if (const Node* next = value_category::alias_hop_through_pin(t)) {
            return type_node_cv(next, hops + 1);
        }
    }
    if (t->kind == NodeKind::QualifiedType) {
        unsigned cv = 0;
        const Node* base = t;
        while (base && base->kind == NodeKind::QualifiedType) {
            if (base->keyword_id == KeywordId::Const) cv |= 1u;
            if (base->keyword_id == KeywordId::Volatile) cv |= 2u;
            base = base->children.empty() ? nullptr : base->children[0].get();
        }
        // cv applied to a reference alias is ignored, just as for a
        // written ReferenceType. Reuse the shared reference proof.
        const auto category = value_category::return_type_category(base);
        if (category == value_category::OpCallCategory::LValue
            || category == value_category::OpCallCategory::XValue) cv = 0;
        const RecvCv inherited = hops < 8 ? type_node_cv(base, hops + 1)
                                          : RecvCv::Unknown;
        if (inherited != RecvCv::Unknown) cv |= static_cast<unsigned>(inherited);
        return cv ? static_cast<RecvCv>(cv) : inherited;
    }
    const Node* name = t;
    // #2260 — a qualified specialization can be represented with the
    // TemplateId inside the QualifiedName, or around its head. Follow
    // both layouts to the same class declaration before reading cv.
    // QualifiedName may carry the pin itself while its leaf is unpinned.
    while (name && !name->resolved_decl && !name->children.empty()) {
        if (name->kind == NodeKind::TemplateId) {
            name = name->children[0].get();
        } else if (name->kind == NodeKind::QualifiedName) {
            name = name->children.back().get();
        } else {
            break;
        }
    }
    if (!name || (name->kind != NodeKind::NameRef
                  && name->kind != NodeKind::QualifiedName
                  && name->kind != NodeKind::TemplateId)
        || !name->resolved_decl
        || name->resolved_decl->kind != DeclKind::Type
        || !name->resolved_decl->ast_node) {
        return RecvCv::Unknown;
    }
    // A typedef / alias (template) may carry cv or a reference: only a
    // CLASS (or enum) name is known non-const.
    const Node& dn = *name->resolved_decl->ast_node;
    if (dn.kind == NodeKind::TypedefDecl
        || dn.kind == NodeKind::UsingAliasDecl) {
        return RecvCv::Unknown;
    }
    if (dn.kind == NodeKind::TemplateDecl) {
        for (const auto& c : dn.children) {
            if (c && (c->kind == NodeKind::UsingAliasDecl
                      || c->kind == NodeKind::TypedefDecl)) {
                return RecvCv::Unknown;
            }
        }
    }
    return RecvCv::NonConst;
}

RecvCv pointee_type_cv(const Node* t) {
    for (int hops = 0; t && hops < 16; ++hops) {
        if ((t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        if (const Node* next = value_category::alias_hop_through_pin(t)) {
            t = next;
            continue;
        }
        break;
    }
    if (!t || t->kind != NodeKind::PointerType || t->children.empty())
        return RecvCv::Unknown;
    return type_node_cv(t->children[0].get());
}

// #970 — cv selection must read the same alias-template reduction as
// receiver lookup. Otherwise `Parent = conditional_t<C, const V, V>`
// makes the class visible but keeps its cv unknown, and a mutable
// overload can win for C=true. Normalize only the owned inferred copy;
// declaration types and the expression's inherited cv stay untouched.
RecvCv declared_receiver_cv(const Node* t, bool pointee, SymbolTable* st) {
    NodePtr reduced;
    if (t && st && unevaluated_type_spells_reducible_alias(*t)) {
        reduced = deep_copy(*t);
        reduce_inferred_operand_type(reduced, *st);
        t = reduced.get();
    }
    return pointee ? pointee_type_cv(t) : type_node_cv(t);
}

// #2043 r3 — is the declared type node `t` a REFERENCE, three-valued:
// the ONE reader of "reference or not" for a receiver's declared /
// cast-target / functional-cast type. It follows plain aliases (and
// cv wrappers over them) BEFORE it tests for a reference — through
// `value_category::return_type_category`, the reader a call's return
// type goes through — so `using OR = O&; static_cast<OR>(g)` and
// `typedef O& OR2;` read as `O&`, never as "a class, so a prvalue".
// A cv answer from `type_node_cv` is NEVER proof of "not a
// reference" (it strips references by design). The one shape the
// return-type reader leaves unproven that is provably NOT a
// reference is a specialization of a CLASS template (`W<int>`,
// `std::string` -> `basic_string<char>`): its head names a template
// declaring a class, never an alias template. Anything else not
// proven — an alias TEMPLATE id (`Ref<O>`), `decltype`, a dependent
// spelling, an unstamped reference — is Unknown.
enum class DeclRef { Unknown, NotRef, LRef, RRef };

DeclRef declared_ref_kind(const Node* t) {
    using value_category::OpCallCategory;
    switch (value_category::return_type_category(t)) {
        case OpCallCategory::LValue: return DeclRef::LRef;
        case OpCallCategory::XValue: return DeclRef::RRef;
        case OpCallCategory::PRValue: return DeclRef::NotRef;
        case OpCallCategory::Builtin: break;
    }
    // #2113: use the shared proof, including class-template heads pinned
    // directly to a ClassDecl as well as heads pinned to a TemplateDecl.
    return value_category::type_provably_non_reference(t) ? DeclRef::NotRef
                                                        : DeclRef::Unknown;
}

// #2076 — does the written type `t` (looked up from `from`) name a
// CLASS — a class or a class template's specialization, possibly
// through a chain of non-template aliases (`std::string` ->
// `basic_string<char>`) — so that it is neither cv-qualified nor a
// reference? A pinned name answers through its pin, an unpinned one
// through ordinary lookup of the written path. A cv / reference /
// pointer wrapper, an alias template, a dependent or ambiguous name
// proves nothing (false).
bool written_type_names_class(const Node* t, SymbolTable& st,
                              const Scope* from, int hops) {
    if (!t || hops > 8) return false;
    const bool is_tid = t->kind == NodeKind::TemplateId;
    const Node* name = is_tid
        ? (t->children.empty() ? nullptr : t->children[0].get()) : t;
    if (!name || name->is_dependent) return false;
    const Node* leaf = name;
    LookupRequest req;
    if (name->kind == NodeKind::NameRef) {
        req.path.push_back(name->text);
    } else if (name->kind == NodeKind::QualifiedName) {
        if (name->children.empty() || !name->children.back()) return false;
        leaf = name->children.back().get();
        for (const auto& c : name->children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
            req.path.push_back(c->text);
        }
    } else {
        return false;
    }
    std::vector<const Declaration*> cands;
    if (leaf->resolved_decl) {
        cands.push_back(leaf->resolved_decl);
    } else {
        if (!from) return false;
        req.from_scope = const_cast<Scope*>(from);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (!res.found_any() || res.is_ambiguous) return false;
        cands.assign(res.candidates.begin(), res.candidates.end());
    }
    bool is_class = false;
    for (const Declaration* d : cands) {
        if (!d || !d->ast_node) continue;
        const Node& dn = *d->ast_node;
        // A non-template alias: judge its target where it is written.
        if (!is_tid && (dn.kind == NodeKind::UsingAliasDecl
                        || dn.kind == NodeKind::TypedefDecl)) {
            const Node* tgt = dn.kind == NodeKind::UsingAliasDecl
                ? (dn.children.size() >= 2 ? dn.children[1].get() : nullptr)
                : (dn.children.empty() ? nullptr : dn.children[0].get());
            // (A redeclared alias is found once per declaration; each
            // must name a class.)
            if (!written_type_names_class(tgt, st, d->owning_scope,
                                          hops + 1)) {
                return false;
            }
            is_class = true;
            continue;
        }
        if (d->kind != DeclKind::Type) return false;
        // A class (template) Declaration names its ClassDecl (the
        // primary flagged `is_template`, an explicit specialization
        // filed under the same name) or the wrapping TemplateDecl.
        if (dn.kind == NodeKind::ClassDecl) {
            is_class = true;
            continue;
        }
        if (!is_tid || dn.kind != NodeKind::TemplateDecl) return false;
        for (const auto& c : dn.children) {
            if (!c) continue;
            if (c->kind == NodeKind::UsingAliasDecl
                || c->kind == NodeKind::TypedefDecl) {
                return false;
            }
            if (c->kind == NodeKind::ClassDecl) is_class = true;
        }
    }
    return is_class;
}

// #2076 — a DATA MEMBER's declared type whose class name the scope
// builder left unpinned (`std::vector<int> children;` pins only `std`),
// so neither `type_node_cv` nor `declared_ref_kind` can prove it a plain
// class: proven by `written_type_names_class` from the member's own
// class scope. Only an unpinned name is judged here; a pinned one keeps
// the pin readers' answer.
bool unpinned_field_type_is_class(const Declaration& f, SymbolTable& st) {
    if (!f.ast_node || !f.owning_scope
        || f.owning_scope->kind != ScopeKind::Class) {
        return false;
    }
    const Node& fn = *f.ast_node;
    if ((fn.kind != NodeKind::VarDecl && fn.kind != NodeKind::FieldDecl)
        || fn.children.empty() || !fn.children[0]) {
        return false;
    }
    const Node* t = fn.children[0].get();
    const Node* name = t->kind == NodeKind::TemplateId
        ? (t->children.empty() ? nullptr : t->children[0].get()) : t;
    if (!name) return false;
    const Node* leaf = name->kind == NodeKind::QualifiedName
        ? (name->children.empty() ? nullptr : name->children.back().get())
        : name;
    if (!leaf || leaf->resolved_decl) return false;
    return written_type_names_class(t, st, f.owning_scope, 0);
}

const Node* declared_type_of(const Declaration* d) {
    if (d && d->synthesized_type) return d->synthesized_type.get();
    if (!d || !d->ast_node) return nullptr;
    const Node& n = *d->ast_node;
    if ((n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl)
        && !n.children.empty()) {
        return n.children[0].get();
    }
    return nullptr;
}

// Requires-expression parameters are bound in a temporary evaluation scope,
// so their expressions may have no declaration pin after substitution.
const Declaration* object_name_decl(const Node& e, SymbolTable* st, const Scope* scope) {
    if (e.resolved_decl) return e.resolved_decl;
    if (!st || !scope || e.kind != NodeKind::NameRef) return nullptr;
    LookupRequest req;
    req.path.push_back(e.text);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult result = lookup(*st, req);
    if (result.is_ambiguous || result.candidates.size() != 1) return nullptr;
    return result.candidates[0];
}

RecvCv expr_object_cv(const Node& e, const Scope* scope, bool pointee,
                      SymbolTable* st = nullptr);

// #2076 — the declaration the member of `a.m` / `p->m` names: its pin,
// or — when the resolver never pinned it (a DATA member is not a call:
// `n.children` reaches here unpinned) and a symbol table is at hand —
// the data member `infer_type`'s own class lookup finds
// (`member_access_field_decl`, deduce.cpp). Without it a member of a
// const object read as an UNKNOWN cv, so the implicit object argument
// of `n.children.rbegin()` was never ranked and the `auto` it
// initialises took the first same-name overload's return type.
const Declaration* access_member_decl(const Node& e, SymbolTable* st,
                                      const Scope* scope) {
    const Declaration* f = e.children[1]->resolved_decl;
    if (!f && st) f = member_access_field_decl(e, *st, scope);
    return f;
}

// `this` inside the member function enclosing `scope`.
RecvCv this_pointee_cv(const Scope* scope,
                        const Scope* implicit_member_owner = nullptr) {
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->kind != ScopeKind::Function) continue;
        const Node* fn = s->ast_node;
        if (!fn) return RecvCv::Unknown;
        if (fn->kind == NodeKind::CtorDef || fn->kind == NodeKind::DtorDef) {
            return RecvCv::NonConst;
        }
        if (fn->kind != NodeKind::FuncDef) return RecvCv::Unknown;
        // A written `this` in a lambda denotes the enclosing object.
        // A bare capture field instead uses the closure's implicit
        // object, whose cv is that of operator() (#2111). Distinguish
        // them by the declaration owner, preserving the explicit-this
        // conservative answer and reference/mutable-member exceptions.
        const Scope* p = s->parent;
        if (p && p->owning_decl
            && p->owning_decl->name.substr(0, 8) == "__lambda"
            && p != implicit_member_owner) {
            return RecvCv::Unknown;
        }
        return static_cast<RecvCv>((fn->keyword_id == KeywordId::Const ? 1u : 0u)
                                   | (fn->is_volatile_method ? 2u : 0u));
    }
    return RecvCv::Unknown;
}

// The cv of the object `e` designates (`pointee`: of the object `e`
// points to).
RecvCv expr_object_cv(const Node& e, const Scope* scope, bool pointee,
                      SymbolTable* st) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return expr_object_cv(*e.children[0], scope, pointee, st);
    }
    if (e.kind == NodeKind::ThisExpr) {
        return pointee ? this_pointee_cv(scope) : RecvCv::Unknown;
    }
    // Read compound/call result types through the same producer as every
    // overload operand. This also applies recursively to a field's base;
    // the field's own inferred type alone does not carry inherited cv.
    if (st && (e.kind == NodeKind::CallExpr || e.kind == NodeKind::BinaryOp
               || e.kind == NodeKind::UnaryOp || e.kind == NodeKind::SubscriptExpr
               || e.kind == NodeKind::TernaryExpr || e.kind == NodeKind::CommaExpr
               || e.kind == NodeKind::QualifiedName)) {
        NodePtr type = infer_operand_type(e, *st, scope, st->instance_registry());
        if (type && !tree_has_dependent_name_ref(*type)) {
            const RecvCv cv = declared_receiver_cv(type.get(), pointee, st);
            if (cv != RecvCv::Unknown) return cv;
        }
    }
    if (e.kind == NodeKind::NameRef) {
        const Declaration* d = object_name_decl(e, st, scope);
        const Node* t = declared_type_of(d);
        if (pointee) return declared_receiver_cv(t, true, st);
        // #2076 — a data member whose class name is unpinned
        // (`std::vector<Ctrl> ctrl_;`) is proven a class by lookup.
        const bool plain_class = st && d && d->kind == DeclKind::Variable
            && (unpinned_field_type_is_class(*d, *st)
                || ((d->synthesized_type
                     || (d->ast_node && d->ast_node->kind == NodeKind::ParamDecl))
                    && written_type_names_class(t, *st, d->owning_scope, 0)));
        const RecvCv own = plain_class ? RecvCv::NonConst
                                       : declared_receiver_cv(t, false, st);
        // A non-static data member named bare is `this->m`: its cv is
        // the enclosing member function's (unless `mutable`, a
        // reference, or const-declared itself).
        if (d && d->kind == DeclKind::Variable && !d->is_static_member
            && d->owning_scope && d->owning_scope->kind == ScopeKind::Class
            && own != RecvCv::Unknown && t) {
            switch (plain_class ? DeclRef::NotRef : declared_ref_kind(t)) {
                case DeclRef::NotRef:
                    return combine_receiver_cv(
                        own, this_pointee_cv(scope, d->owning_scope),
                        d->is_mutable_member);
                case DeclRef::Unknown: return RecvCv::Unknown;
                default: break;   // a reference member: its referent's cv
            }
        }
        return own;
    }
    if (e.kind == NodeKind::MemberAccess && e.children.size() == 2
        && e.children[0] && e.children[1]) {
        const Declaration* f = access_member_decl(e, st, scope);
        const Node* ft = declared_type_of(f);
        if (!ft) return RecvCv::Unknown;
        if (pointee) return declared_receiver_cv(ft, true, st);
        // #2076 — an unpinned class name is proven by lookup instead.
        const bool plain_class = st && unpinned_field_type_is_class(*f, *st);
        const RecvCv own = plain_class ? RecvCv::NonConst
                                       : declared_receiver_cv(ft, false, st);
        if (own == RecvCv::Unknown) return RecvCv::Unknown;
        // #2076 — a STATIC data member named through an object is not a
        // subobject of it ([expr.ref]/6.1): its own cv only.
        if (f->is_static_member) return own;
        // A reference member's referent keeps its own cv.
        const DeclRef fref = plain_class ? DeclRef::NotRef
                                         : declared_ref_kind(ft);
        if (fref == DeclRef::Unknown) return RecvCv::Unknown;
        if (fref != DeclRef::NotRef) return own;
        const bool arrow = e.punct_id == PunctuatorId::Arrow;
        return combine_receiver_cv(own,
            expr_object_cv(*e.children[0], scope, arrow, st), f->is_mutable_member);
    }
    if (e.kind == NodeKind::CallExpr && !e.children.empty()
        && e.children[0]) {
        const Node& callee = *e.children[0];
        const Declaration* fd = nullptr;
        if (callee.kind == NodeKind::NameRef) {
            fd = callee.resolved_decl;
        } else if (callee.kind == NodeKind::MemberAccess
                   && callee.children.size() >= 2 && callee.children[1]) {
            fd = callee.children[1]->resolved_decl;
        }
        if (!fd || fd->kind != DeclKind::Function || fd->is_template
            || fd->is_dependent || !fd->ast_node) {
            return RecvCv::Unknown;
        }
        const Node* rt = value_category::decl_return_slot(*fd);
        if (!rt) return RecvCv::Unknown;
        return declared_receiver_cv(rt, pointee, st);
    }
    // #2043 r2 — an operator the resolver dispatched to a user-defined
    // `operatorX` (`v[i]`, `*it`) is a call: its object is its declared
    // return type's (the pin `operator_call_result_category` reads).
    if ((e.kind == NodeKind::SubscriptExpr || e.kind == NodeKind::UnaryOp)
        && e.resolved_decl && e.resolved_decl->kind == DeclKind::Function
        && e.resolved_decl->name.rfind("operator", 0) == 0
        && !e.resolved_decl->is_template && !e.resolved_decl->is_dependent
        && e.resolved_decl->ast_node) {
        const Node* rt = value_category::decl_return_slot(*e.resolved_decl);
        if (!rt) return RecvCv::Unknown;
        return declared_receiver_cv(rt, pointee, st);
    }
    // #2043 r2 — a cast's object is its TARGET type's (`static_cast<O&>`,
    // `(const O&)o`, `static_cast<O&&>`).
    if ((e.kind == NodeKind::NamedCast || e.kind == NodeKind::CastExpr)
        && !e.children.empty() && e.children[0]) {
        const Node* t = e.children[0].get();
        return declared_receiver_cv(t, pointee, st);
    }
    return RecvCv::Unknown;
}

// #2043 r2 — the VALUE CATEGORY of a member-call receiver `e`, three-
// valued: the one reader both the implicit object argument
// (`member_object_arg`) and the historical `member_receiver_is_rvalue`
// consult. A call's category is its DECLARED return type's and a cast's
// is its TARGET type's (`value_category::return_type_category`, the same
// reader a user-defined operator's result goes through: `T&` lvalue,
// `T&&` xvalue, a provable non-reference prvalue); a named object, `*p`,
// a built-in subscript and `a->m` are lvalues; `a.m` is the object's
// category unless `m` is declared a reference. Anything else — an
// unresolved callee, an alias the reader cannot follow, a dependent
// return, or unlike conditional arms — is UNKNOWN, and an unknown category never lets
// the object parameter refuse a member.
// #2043 r3 — the value category of an expression whose type is the
// declared type `t`: an lvalue for an lvalue reference, an xvalue for
// an rvalue reference, a prvalue for a provable non-reference — a cast
// ([expr.static.cast]/1, [expr.cast]/1) and a functional cast
// ([expr.type.conv]/2) are judged by their target this way.
RecvCat category_of_declared_type(const Node* t) {
    switch (declared_ref_kind(t)) {
        case DeclRef::LRef: return RecvCat::LValue;
        case DeclRef::RRef:
        case DeclRef::NotRef: return RecvCat::RValue;
        case DeclRef::Unknown: break;
    }
    return RecvCat::Unknown;
}

RecvCat receiver_value_category(const Node& e, SymbolTable* st,
                                const Scope* scope) {
    using value_category::OpCallCategory;
    auto from_op = [](OpCallCategory c) {
        switch (c) {
            case OpCallCategory::LValue: return RecvCat::LValue;
            case OpCallCategory::XValue:
            case OpCallCategory::PRValue: return RecvCat::RValue;
            case OpCallCategory::Builtin: break;
        }
        return RecvCat::Unknown;
    };
    // #2198: a substituted call's category belongs to its semantic result
    // type, not an unreduced alias in the primary declaration's return slot.
    const bool call_result = e.kind == NodeKind::CallExpr
        || (e.resolved_decl && e.resolved_decl->kind == DeclKind::Function);
    if (st && call_result) {
        NodePtr type = infer_operand_type(e, *st, scope, st->instance_registry());
        if (type && !tree_has_dependent_name_ref(*type)) {
            const RecvCat cat = category_of_declared_type(type.get());
            if (cat != RecvCat::Unknown) return cat;
        }
    }
    switch (e.kind) {
        case NodeKind::ParenExpr:
            return e.children.size() == 1 && e.children[0]
                ? receiver_value_category(*e.children[0], st, scope)
                : RecvCat::Unknown;
        case NodeKind::NameRef: {
            // A variable / parameter (of any reference type) or a data
            // member named bare is an lvalue; anything else is not
            // judged.
            const Declaration* d = object_name_decl(e, st, scope);
            return d && d->kind == DeclKind::Variable ? RecvCat::LValue
                                                       : RecvCat::Unknown;
        }
        case NodeKind::UnaryOp:
        case NodeKind::SubscriptExpr: {
            const OpCallCategory c =
                value_category::operator_call_result_category(e);
            if (c != OpCallCategory::Builtin) return from_op(c);
            if (e.resolved_decl) return RecvCat::Unknown;  // unprovable op
            if (e.kind == NodeKind::SubscriptExpr) return RecvCat::LValue;
            return e.punct_id == PunctuatorId::Star ? RecvCat::LValue
                                                    : RecvCat::Unknown;
        }
        case NodeKind::BinaryOp: {
            if (e.resolved_decl || !st || e.children.size() != 2)
                return RecvCat::Unknown;
            // The type producer proves these builtin forms (including the
            // member-pointer owner), rather than guessing from punctuation.
            NodePtr type = infer_operand_type(e, *st, scope, st->instance_registry());
            if (!type || tree_has_dependent_name_ref(*type)) return RecvCat::Unknown;
            if (e.punct_id == PunctuatorId::Assign
                || e.punct_id == PunctuatorId::ArrowStar) return RecvCat::LValue;
            if (e.punct_id == PunctuatorId::DotStar)
                return receiver_value_category(*e.children[0], st, scope);
            return RecvCat::Unknown;
        }
        case NodeKind::CommaExpr:
            return !e.resolved_decl && !e.children.empty() && e.children.back()
                ? receiver_value_category(*e.children.back(), st, scope)
                : RecvCat::Unknown;
        case NodeKind::TernaryExpr: {
            if (!st || e.children.size() != 3 || !e.children[1] || !e.children[2])
                return RecvCat::Unknown;
            const RecvCat a = receiver_value_category(*e.children[1], st, scope);
            const RecvCat b = receiver_value_category(*e.children[2], st, scope);
            if (a == RecvCat::Unknown || b == RecvCat::Unknown) return RecvCat::Unknown;
            NodePtr at = infer_operand_type(*e.children[1], *st, scope, st->instance_registry());
            NodePtr bt = infer_operand_type(*e.children[2], *st, scope, st->instance_registry());
            const Node* ac = at ? peel_object_type_alias(&strip_cv_ref(*at),
                *st, scope, st->instance_registry()) : nullptr;
            const Node* bc = bt ? peel_object_type_alias(&strip_cv_ref(*bt),
                *st, scope, st->instance_registry()) : nullptr;
            if (!ac || !bc || !same_canonical_type(*ac, *bc, st->target_info())) return RecvCat::Unknown;
            return a == RecvCat::LValue && b == RecvCat::LValue
                ? RecvCat::LValue : RecvCat::RValue;
        }
        case NodeKind::MemberAccess: {
            if (e.punct_id == PunctuatorId::Arrow) return RecvCat::LValue;
            if (e.punct_id != PunctuatorId::Dot || e.children.size() != 2
                || !e.children[0] || !e.children[1]) {
                return RecvCat::Unknown;
            }
            const Declaration* f = access_member_decl(e, st, scope);
            if (!f || f->kind != DeclKind::Variable) return RecvCat::Unknown;
            // [expr.ref]/6.1 — a static data member is an lvalue.
            if (f->is_static_member) return RecvCat::LValue;
            const Node* ft = declared_type_of(f);
            // #2076 — an unpinned class name is proven by lookup instead.
            const DeclRef fref =
                st && unpinned_field_type_is_class(*f, *st)
                    ? DeclRef::NotRef : declared_ref_kind(ft);
            switch (fref) {
                case DeclRef::LRef:
                case DeclRef::RRef:
                    return RecvCat::LValue;   // [expr.ref]/6.1
                case DeclRef::Unknown: return RecvCat::Unknown;
                case DeclRef::NotRef: break;
            }
            return receiver_value_category(*e.children[0], st, scope);
        }
        case NodeKind::CallExpr: {
            if (e.children.empty() || !e.children[0]) return RecvCat::Unknown;
            const Node& callee = *e.children[0];
            const Declaration* fd = callee.resolved_decl;
            if (!fd && callee.kind == NodeKind::MemberAccess
                && callee.children.size() == 2 && callee.children[1]) {
                fd = callee.children[1]->resolved_decl;
            }
            if (!fd) fd = e.resolved_decl;
            if (!fd || !fd->ast_node) return RecvCat::Unknown;
            // `T(args)` — a functional cast: `(T)arg` for one argument
            // ([expr.type.conv]/2), an lvalue for an lvalue-reference
            // (alias) `T`, a prvalue for a class. The type is judged by
            // the ONE reader, never by its cv (#2043 r3).
            if (fd->kind == DeclKind::Type) {
                return category_of_declared_type(&callee);
            }
            if (fd->kind != DeclKind::Function || fd->is_dependent) {
                return RecvCat::Unknown;
            }
            const Node* rt = value_category::decl_return_slot(*fd);
            if (value_category::decltype_names_lvalue_ref(rt)) {
                return RecvCat::LValue;
            }
            return from_op(value_category::return_type_category(rt));
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr: {
            if (e.children.empty() || !e.children[0]) return RecvCat::Unknown;
            // #2043 r3 — the TARGET through the one reader that follows
            // an alias BEFORE the reference test (`static_cast<OR>(g)`
            // with `using OR = O&;` is an lvalue, not a prvalue).
            return category_of_declared_type(e.children[0].get());
        }
        default:
            return RecvCat::Unknown;
    }
}

// #2043 — the receiver of `member_access` as an `ObjectArg`; false when
// its cv OR (r2) its value category is not known (see `RecvCv`,
// `RecvCat`). `->` is always an lvalue.
bool member_object_arg(const Node& member_access, const Scope* scope,
                       ObjectArg& obj, SymbolTable* st) {
    if (member_access.children.empty() || !member_access.children[0]) {
        return false;
    }
    return expression_object_arg(*member_access.children[0], scope, obj, st,
                                 member_access.punct_id == PunctuatorId::Arrow);
}

// #2260 — ordinary member calls and member operators describe their
// implicit object through the same cv/category authority.
bool expression_object_arg(const Node& recv, const Scope* scope,
                           ObjectArg& obj, SymbolTable* st, bool pointee) {
    const RecvCv cv = expr_object_cv(recv, scope, pointee, st);
    const RecvCat cat = pointee ? RecvCat::LValue
                                : receiver_value_category(recv, st, scope);
    if (cv == RecvCv::Unknown || cat == RecvCat::Unknown) return false;
    obj.is_const = receiver_cv_has(cv, 1u);
    obj.is_volatile = receiver_cv_has(cv, 2u);
    obj.is_rvalue = cat == RecvCat::RValue;
    return true;
}

// Narrow a candidate set that mixes ref-qualified member overloads
// (the `optional`/`expected` 4-way `& / const& / && / const&&` set)
// to the value-category- and const-appropriate candidate, so the
// single-pick instantiation path materialises the right template
// overload. No-op when no candidate is ref-qualified. CB-162.
void narrow_ref_qualified_members(std::vector<const Declaration*>& cands,
                                   const Node& member_access) {
    if (cands.size() <= 1) return;
    bool any_rq = false;
    for (const Declaration* d : cands) {
        if (member_ref_qual(d) != MemberRefQual::None) { any_rq = true; break; }
    }
    if (!any_rq) return;
    const Node& recv = *member_access.children[0];
    const bool rvalue = (member_access.punct_id == PunctuatorId::Arrow)
        ? false : member_receiver_is_rvalue(recv);
    const bool is_const = (member_access.punct_id == PunctuatorId::Arrow)
        ? false : member_receiver_is_const(recv);
    // 1. Value-category viability.
    std::vector<const Declaration*> viable;
    for (const Declaration* d : cands) {
        switch (member_ref_qual(d)) {
            case MemberRefQual::Lvalue: if (!rvalue) viable.push_back(d); break;
            case MemberRefQual::Rvalue: if (rvalue)  viable.push_back(d); break;
            case MemberRefQual::None:   viable.push_back(d); break;
        }
    }
    if (viable.empty()) return;
    // 2. const preference: exact const-match, else a const fallback
    //    for a non-const receiver.
    std::vector<const Declaration*> matched, fallback;
    for (const Declaration* d : viable) {
        if (d->is_const_method == is_const) matched.push_back(d);
        else if (d->is_const_method && !is_const) fallback.push_back(d);
    }
    if (!matched.empty()) cands = std::move(matched);
    else if (!fallback.empty()) cands = std::move(fallback);
    else cands = std::move(viable);
}

// The candidate set of a member call `o.name(args)` from the class
// scope's same-name hit: the Function declarations (deduped by AST
// node, destructors kept only for a pseudo-destructor call), member
// TEMPLATES included, generated specialisations dropped beside their
// primary. Shared by `resolve_member_call` and the unevaluated ranker
// `pick_unevaluated_among` (#2031) so both rank ONE set.
std::vector<const Declaration*> member_call_candidates(
        const std::vector<Declaration*>& hit_set, bool is_dtor_call) {
    const std::vector<Declaration*>* hit = &hit_set;
    std::vector<const Declaration*> member_fns;
    std::unordered_set<const Node*> seen;
    for (const Declaration* d : *hit) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node && !seen.insert(d->ast_node).second) continue;
        // Pseudo-destructor call `p->~T()` — keep only DtorDef /
        // DtorDecl candidates. Both ctors and dtors register under
        // the bare class name in the class's introduced_scope and
        // are disambiguated by `ast_node->kind`. Without the filter,
        // `pick_best` sees a 0-arg default-ctor candidate alongside
        // the dtor and rejects the call as ambiguous.
        if (is_dtor_call) {
            if (!d->ast_node) continue;
            const NodeKind k = d->ast_node->kind;
            if (k != NodeKind::DtorDef && k != NodeKind::DtorDecl) continue;
        } else if (d->ast_node) {
            // Symmetric guard: an explicit member-call by class name
            // (no `~`) means a ctor call shape, which isn't legal on
            // an existing object — but it can't pick the dtor either.
            const NodeKind k = d->ast_node->kind;
            if (k == NodeKind::DtorDef || k == NodeKind::DtorDecl) continue;
        }
        member_fns.push_back(d);
    }
    // #1231 — an ALREADY-MATERIALISED specialization is NOT an
    // overload candidate. `class_scope` here is the INSTANCE's class
    // scope, and `materialise_pick` files every member-template
    // instance it creates back into it under the member's bare name.
    // So the candidate set this lookup returns GROWS with each
    // distinct deduction: `deque<string>::emplace_back` is one
    // candidate on the first call site, two after
    // `emplace_back(std::move(s))` filed `emplace_back<string>`, and
    // three once `emplace_back(some_const_string_ref)` filed
    // `emplace_back<const string&>` beside it. At three `pick_best`
    // finds no unique best, `materialise_pick` returns null and the
    // call site is left with NO pin — and the IR side cannot recover
    // it, because instances live on the IR Class under their MANGLED
    // names (`emplace_back<...>`) while the call spells the bare one,
    // so `find_method` misses and the site becomes
    // `Placeholder "method not found"`. Every previously-working
    // `emplace_back(std::move(x))` in the TU broke the moment a
    // second deduction of the same member template appeared
    // (8 sites across 6 functions of src/preprocessor/preprocessor.cpp).
    //
    // [temp.over]/[temp.expl.spec]: overload resolution considers the
    // TEMPLATE, and deduction regenerates the specialization; a
    // specialization already generated is not a separate candidate.
    // Drop them whenever a primary template survives to regenerate
    // them — `materialise_pick` deduces from the primary and the
    // registry hands back the existing instance for a key it already
    // holds, so this is idempotent, not a re-instantiation. Guarded
    // twice: only when a primary is present, and never emptying the
    // set (a scope holding ONLY specializations keeps them, so no
    // call that resolved before can stop resolving).
    {
        bool has_primary = false;
        for (const Declaration* d : member_fns) {
            if (d->is_template && !d->is_specialization) {
                has_primary = true;
                break;
            }
        }
        if (has_primary) {
            std::vector<const Declaration*> kept;
            kept.reserve(member_fns.size());
            for (const Declaration* d : member_fns) {
                // No discriminator for a USER-WRITTEN explicit
                // specialization exists on the Declaration: neither
                // `specialization_of` nor `specialization_args` is
                // null on a GENERATED instance (keeping decls with
                // `specialization_args` set brought the six-function
                // regression straight back — measured), and cpplet
                // never selects a user-written explicit member-
                // template specialization anyway (round-2 review,
                // spec1-3: identical before and after — #1250).
                if (!d->is_specialization) kept.push_back(d);
            }
            if (!kept.empty()) member_fns = std::move(kept);
        }
    }
    return member_fns;
}

// `obj.method(args)` / `ptr->method(args)` resolution. The callee is
// a `MemberAccess(receiver, method-NameRef)`. We infer the
// receiver's type, find the class scope it points into, look up the
// method name there, and run pick_best against `args`.
//
// The picked Declaration is annotated on the method-NameRef child
// (the lowest-level name) so the dump shows `(NameRef foo -> foo@…)`.
// `receiver_class_out` (#1931): when non-null, receives the class scope
// the receiver's member lookup ran in (the instance's for a template-id
// receiver) — set only once the receiver class is PROVEN, i.e. at the
// point the member set is about to be read; untouched on every early
// bail-out above it.
bool has_nested_template_head(const Node& type) {
    return type.kind == NodeKind::TemplateId && !type.children.empty()
        && type.children[0] && type.children[0]->kind == NodeKind::QualifiedName
        && std::any_of(type.children[0]->children.begin(), type.children[0]->children.end(),
            [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; });
}

void resolve_member_call(SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          Node& member_access, Scope* scope,
                          const Node& args,
                          const Scope** receiver_class_out = nullptr) {
    member_access.volatile_receiver_unviable = false;
    if (member_access.kind != NodeKind::MemberAccess) return;
    if (member_access.children.size() != 2) return;
    Node& method = *member_access.children[1];
    method.excess_template_args_accepted = 0;
    method.call_proven_unviable = false;
    const bool is_dtor_call = member_access.is_destructor_name;
    // CB-138: the member slot can be a TemplateId
    // (`obj.fn<I>(args)` — explicit template args). Treat it
    // like a NameRef for the lookup-name extraction below, then
    // pass the TemplateArgList through to `pick_best` so it
    // pre-binds the explicit template params during deduction.
    const auto method_name = ast_helpers::member_function_name(method);
    Node* method_name_node = is_dtor_call ? &method
        : const_cast<Node*>(method_name.leaf);
    NodePtr method_qualifier = is_dtor_call ? nullptr
        : ast_helpers::member_function_qualifier(method_name);
    const Node* member_explicit_targs = !is_dtor_call && method_name.template_id
        ? ast_helpers::child_at(*method_name.template_id, 1) : nullptr;
    // For a regular member call the method slot must be a name;
    // a pseudo-destructor call `p->~T()` may carry a substituted
    // type-shape (BuiltinType for `T = int`, etc.) — we still
    // resolve through the receiver type.
    if (!is_dtor_call && method_name_node->kind != NodeKind::NameRef) return;

    // #729 — hand the registry through so the receiver inference can
    // fall back to the structural instance match when no string key
    // resolves from this scope (lambda bodies nested in namespaces
    // were the observable failure: `msg.append(p, n)` on a local
    // std::string never pinned there).
    NodePtr recv_type = infer_operand_type(*member_access.children[0], st, scope,
                                           &registry);
    if (!recv_type) return;
    // #2194: references/cv wrap the pointer returned by an accessor.
    // Peel them before following ->, then read the pointee's class.
    const Node* base_p = &strip_cv_ref(*recv_type);
    if (member_access.punct_id == PunctuatorId::Arrow) {
        // A class receiver still owes its operator-> call(s); its own
        // same-named member is not the member reached by this arrow.
        if (base_p->kind != NodeKind::PointerType) return;
        base_p = &strip_cv_ref(strip_pointer(*base_p));
    }
    // An explicit base qualifier chooses the member lookup scope; the
    // implicit object argument still comes from the actual receiver below.
    // Lowering validates that this qualifier names a reachable subobject.
    if (method_qualifier) base_p = method_qualifier.get();
    // Extract the lookup path. For a `vector<int>` receiver the
    // recv_type is a `TemplateId` whose head names the primary
    // template — possibly qualified (`std::vector`). For a `NameRef`
    // receiver (non-template class) the name IS the lookup. Other
    // shapes (trivially-typed pseudo-destructor `p->~int()`, etc.)
    // leave resolved_decl null and let the lowerer emit a no-op.
    std::vector<std::string_view> class_path;
    auto collect_path = [&class_path](const Node& n) {
        if (n.kind == NodeKind::NameRef) {
            class_path.push_back(n.text);
        } else if (n.kind == NodeKind::QualifiedName) {
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::NameRef) {
                    class_path.push_back(c->text);
                } else if (c) {
                    // H6 residue (a) — a component that is not a plain
                    // name (`W<int>::In`'s TemplateId) cannot be walked
                    // by name. Dropping it looked the LEAF up alone,
                    // from the call site: `W<int>::In i; i.g()` pinned
                    // a namespace-scope `::In::g` ([basic.lookup.qual]
                    // looks `In` up in `W<int>`, never outside it).
                    // Leave the receiver unresolved instead; the IR
                    // types it through the instance.
                    class_path.clear();
                    return;
                }
            }
        }
    };
    // #729 — the receiver's declared type may be a namespace-scope
    // ALIAS (`std::string`): the looked-up alias Declaration carries
    // no member scope, so the resolution used to give up right here
    // whenever the callsite's scope couldn't otherwise reach the
    // class (lambda bodies nested in namespaces were the observable
    // failure — `msg.append(p, n)` never pinned). Chase the alias
    // target and retry, bounded.
    const Declaration* class_d = nullptr;
    // #1367 — IDENTITY beats the name when the receiver's declared
    // type is a FUNCTION-LOCAL class. The path collected above is a
    // bare `S`, and a local class is reachable by that name only from
    // inside its own function: `lower_lambdas` (which runs BEFORE
    // `build_scopes`) hoists a closure's `operator()` to NAMESPACE
    // scope, so the lookup below ran from there and, whenever a
    // same-named class existed at namespace scope, found the WRONG
    // one — silently, since both classes answer `who()`
    // (`[](S& v){ return v.who(); }` over a local `S` called the
    // namespace `S`'s method: 19 where clang says 29). The receiver's
    // type node already carries the right answer — `infer_type`
    // returns the DECLARED type, whose NameRef the resolver pinned in
    // the scope the declaration was written in — so use that
    // Declaration instead of re-deriving it from a string. Kept to
    // the block-local case on purpose: for a namespace / class-scope
    // receiver the name IS a valid handle and the lookup below also
    // reaches the grafted scope of a template INSTANCE, which a
    // phase-1 pin at the primary would not.
    {
        const Declaration* pin = base_p->resolved_decl;
        if (!pin && base_p->kind == NodeKind::QualifiedName
            && !base_p->children.empty() && base_p->children.back()) {
            pin = base_p->children.back()->resolved_decl;
        }
        if (pin && pin->kind == DeclKind::Type && pin->introduced_scope) {
            bool block_local = false;
            for (const Scope* s = pin->owning_scope; s; s = s->parent) {
                if (s->kind == ScopeKind::Function
                    || s->kind == ScopeKind::Block) {
                    block_local = true;
                    break;
                }
                if (s->kind != ScopeKind::Class) break;  // ns / global
            }
            // #1136 — the SAME argument one scope kind out: a class
            // that is TU-LOCAL (`namespace { struct Tok … };`, a
            // file-scope `static` class) is reachable by its bare name
            // only from its OWN translation unit, but the lookup below
            // asks from `scope` with no TU context — inside a template
            // INSTANCE body every node carries the PRIMARY's
            // `tu_index` (the shared header's), so #798's filter stands
            // down and the merged bucket answers with whichever TU's
            // `Tok` came first. `getval<$tu2::Tok>`'s `t.val()`
            // therefore pinned `$tu1::Tok::val` — the instance KEY and
            // the lowered parameter type were already right, only the
            // member pin was wrong — and TU 2 silently ran TU 1's body
            // (exit 50, or a FieldAccess trap when the layouts differ).
            // The receiver's type node carries the correct per-instance
            // answer (substitute's [E1] policy carries a Type pin
            // across the template boundary, and the dump proves it:
            // `(NameRef Tok -> Tok@4:13)` in one instance, `@2:13` in
            // the other), so identity beats the name here for exactly
            // the reason it does for a block-local class.
            const bool tu_local = pin->tu_local_index != 0;
            if ((block_local || tu_local) && !pin->name.empty()) {
                class_d = pin;
                // The pseudo-destructor path below reads the class's
                // own name out of `class_path` (`~S` and `S` share a
                // `by_name` bucket), so fill it in even though this
                // path did no lookup.
                class_path.push_back(pin->name);
            }
        }
    }
    bool nested_template_receiver = has_nested_template_head(*base_p);
    // A qualified receiver may cross a template instance, e.g.
    // O<long>::NN. The shared type resolver walks that instance's
    // scope; a name-only path cannot represent this qualifier.
    if (!class_d && (base_p->kind == NodeKind::QualifiedName
                     || nested_template_receiver)) {
        const Declaration* nested = class_decl_for_type(*base_p, st, scope, &registry);
        if (nested && scope_pred::is_class(nested->introduced_scope)
            && !nested->is_template && !nested->is_dependent) {
            class_d = nested;
            class_path.push_back(nested->name);
        }
    }
    // Names inside an alias's target are written in the ALIAS'S OWN
    // scope (`using string = basic_string<...>` spells a bare
    // `basic_string` only resolvable from inside std) — after the
    // first hop, look up from there instead of the callsite.
    Scope* lookup_from = scope;
    // ONE alias hop, shared by the pinned first hop below and the
    // by-name loop: retarget `base_p` at the alias's target and continue
    // the lookup from the alias's own scope. False when `d` has no alias
    // node (the callers then stop, as before).
    auto hop_alias = [&](const Declaration& d) -> bool {
        if (!d.ast_node) return false;
        const Node* tgt = ast_helpers::alias_target_of(*d.ast_node);
        if (!tgt) return false;
        base_p = &strip_cv_ref(*tgt);
        if (d.owning_scope) lookup_from = const_cast<Scope*>(d.owning_scope);
        return true;
    };
    // w41 — identity beats the name for an ALIAS receiver type too. A
    // pinned alias NameRef means the alias it was pinned to where it
    // was WRITTEN; the receiver's type node can be a copy carried to a
    // scope where the same text names something else. `auto t =
    // Clk::now();` deduces `now`'s declared return type, the
    // class-scope alias `Clk::time_point` spelled bare, and after
    // `using namespace ch;` the by-name lookup below found the class
    // TEMPLATE `ch::time_point` instead: `t.since()` pinned the
    // PRIMARY's member, whose return type is the dependent `Dur`, so
    // `auto d = t.since()` stayed untyped (std::chrono's
    // `system_clock::now().time_since_epoch()`). Take the FIRST hop
    // from the pin — the same retarget the loop performs for an alias
    // it found by name — and let the loop continue from the alias's
    // own scope. A Type pin is left to the by-name lookup (#1367's
    // note: it also reaches a template INSTANCE's grafted scope).
    if (!class_d) {
        const Declaration* pin = base_p->resolved_decl;
        if (!pin && base_p->kind == NodeKind::QualifiedName
            && !base_p->children.empty() && base_p->children.back()) {
            pin = base_p->children.back()->resolved_decl;
        }
        // An alias Declaration is a `DeclKind::Type` with no member
        // scope; `hop_alias` reads which kind of alias from its node.
        if (pin && pin->kind == DeclKind::Type && !pin->introduced_scope
            && pin->owning_scope) {
            hop_alias(*pin);
        }
    }
    for (int hop = 0; !class_d && hop < 4; ++hop) {
        if (has_nested_template_head(*base_p)) {
            const Declaration* nested = class_decl_for_type(*base_p, st, lookup_from, &registry);
            if (nested && !nested->is_template && !nested->is_dependent
                && scope_pred::is_class(nested->introduced_scope)) {
                class_d = nested;
                class_path = {nested->name};
                nested_template_receiver = true;
                break;
            }
        }

        class_path.clear();
        if (base_p->kind == NodeKind::NameRef
            || base_p->kind == NodeKind::QualifiedName) {
            collect_path(*base_p);
        } else if (base_p->kind == NodeKind::TemplateId
                   && !base_p->children.empty()
                   && base_p->children[0]) {
            collect_path(*base_p->children[0]);
        }
        if (class_path.empty()) return;

        LookupRequest class_req;
        class_req.path = class_path;
        class_req.from_scope = lookup_from;
        class_req.kind = LookupKind::Ordinary;
        // #1325 — WHICH TU is asking. Same datum, same reason as
        // #1312's `req.tu` in the lowerer's alias chase and
        // `bind_lookup_request_from_node`'s pin: the unnamed
        // namespaces of every TU of a `--program` build share ONE
        // Scope (#763/#798), so two TUs that both write
        // `namespace { using L = <TU-local class>; }` put both `L`s
        // in one `find_direct` bucket, and with `req.tu` left at 0
        // #798's TU-local filter stands down and the bucket answers
        // with whichever registered FIRST. The receiver's own TYPE
        // node carries the right answer (the field type of a class
        // -template instance is a COPY of the template ARGUMENT
        // written at the use site, so it keeps the USE site's TU —
        // not the pattern's, which is what the `f` NameRef beside it
        // carries). #1136's identity-beats-name arm above already
        // covers the case where that node names the class DIRECTLY;
        // an ALIAS in between has no `introduced_scope`, so it falls
        // through to this by-name lookup, which is the one that has
        // to be filtered. `decl_visible_in_tu` stands down whenever
        // either side is 0, so single-TU runs are byte-identical.
        class_req.tu = base_p->tu_index;
        LookupResult class_res = lookup(st, class_req);
        if (!class_res.found_any() || class_res.is_ambiguous) return;
        // Pick the first DeclKind::Type candidate. cpplet's `lookup`
        // surfaces both the canonical Declaration and a "bare-name
        // alias" pointing at the same underlying template — accepting
        // the first Type-kind hit lets local class templates `V`
        // (which surface as size=2) resolve the same way as
        // namespace-qualified ones (`std::vector`, size=1).
        class_d = nullptr;
        for (const Declaration* d : class_res.candidates) {
            if (d && d->kind == DeclKind::Type) { class_d = d; break; }
        }
        if (!class_d) return;
        if (class_d->introduced_scope) break;
        // Alias decl — retarget `base_p` and go around. Only NameRef
        // receivers stay NameRef-shaped here; a TemplateId target
        // also feeds the CB-106 instance lookup below.
        if (!hop_alias(*class_d)) return;
        class_d = nullptr;
    }
    if (!class_d || !class_d->introduced_scope) return;
    const Node& base = *base_p;
    // For class templates, `introduced_scope` is the TemplateParams
    // wrapper — the actual member scope is the Class child. Mirror
    // the walk in `infer_type` / `deduce.cpp`.
    const Scope* class_scope = class_d->introduced_scope;
    if (class_scope->kind != ScopeKind::Class) {
        for (const Scope* c : class_scope->children) {
            if (c && c->kind == ScopeKind::Class) {
                class_scope = c;
                break;
            }
        }
    }
    // For a class-template receiver (`V<int> v; v.method(...)`), the
    // primary V's class scope still holds member templates with
    // dependent param types (e.g. `template<class... Args> emplace(T*
    // pos, Args&&...)` — T is V's outer param, unsubstituted in the
    // primary's body). The V<int> instance has the same member
    // template with T substituted to int. Look up the receiver's
    // canonical instance in the registry and use its class scope
    // when the receiver is a TemplateId; that way the picker sees
    // candidates whose param types (`int*`) match the call arg
    // shape directly without needing outer-T plumbing through
    // deduce_pattern. CB-106.
    // #1931 — a template-id receiver whose INSTANCE scope was not found
    // is read through the primary's scope below; a partial or explicit
    // specialization may declare other members, so that scope does not
    // prove which member names the receiver class has.
    bool receiver_class_proven = true;
    // #2387: lookup of the head can find an inherited injected class
    // name (A<int> inside D : A<int>). Written template arguments still
    // select their own specialization, e.g. A<char>, even when that
    // lookup result is already a concrete class.
    if (base.kind == NodeKind::TemplateId) {
        receiver_class_proven = false;
        std::string instance_canon;
        // #1049 A5/A7 — CHECK the speller's verdict. A failed spell
        // leaves the partially-appended text behind (`tuple<`,
        // `function<R(`); probing the registry with it can only ever
        // MISS (a filed key always closes its `>`), but it charged a
        // map lookup and reported a bogus `asked=` under
        // CPPLET_DBG_KEYS. Same at the three sites below.
        const Instance* inst = find_receiver_tid_instance(
            st, registry, base, "scope-walk (member-call receiver)",
            &instance_canon);
        static const bool dbg_pick = std::getenv("CPPLET_DBG_PICK") != nullptr;
        if (dbg_pick) {
            std::fprintf(stderr, "[member-call] receiver tid canon=%s inst=%p method=%s\n",
                         instance_canon.c_str(), (const void*)inst,
                         std::string(method_name_node->text).c_str());
        }
        if (const Scope* inst_scope = instance_class_scope(inst)) {
            class_scope = inst_scope;
            receiver_class_proven = true;
        } else if (!inst && base.children.size() >= 2 && base.children[1]
                   && !tree_has_dependent_name_ref(*base.children[1])) {
            // #772 — the receiver names a CONCRETE instance that the
            // registry does not hold YET (`auto r = mk(1, 5)` where
            // `mk`'s body spells `iota_view<W, B>(w, b)`: the instance
            // is born when that body is instantiated, one round after
            // this call site is first visited). Falling through pinned
            // `r.end()` to the PRIMARY's `end` — a method whose return
            // type is the dependent `iterator` / an `auto` over the
            // primary's `if constexpr` — and pins are sticky, so no
            // later round ever re-targeted it: `auto e = r.end()`
            // stayed untyped and `*e` dereferenced garbage. Leave the
            // site unpinned instead; the chain's next resolve round,
            // after `instantiate_all`, finds the instance above.
            return;
        }
    }

    // For a pseudo-destructor call, the receiver-class name is what
    // the dtor and ctor share — same `by_name` bucket. Use the
    // class name itself when the marker is set; otherwise the
    // method NameRef's text.
    std::string_view lookup_name = is_dtor_call
        ? class_path.back()
        : method_name_node->text;
    if (receiver_class_out && receiver_class_proven) {
        *receiver_class_out = class_scope;
    }
    // w10 (#1791 #1788) — the receiver class's OWN set by the one
    // producer unqualified lookup uses (lookup.h `class_own_member_set`),
    // not the raw bucket: own declarations ahead of using-introduced
    // functions ([namespace.udecl]/15) and a class-template base's
    // using-declared functions as the base INSTANCE's overload set.
    // Read raw, the bucket held `using Base<T>::f`'s PRIMARY entries
    // only, so `d.f(7)` pinned the primary's `f(int)` — no method of
    // the instance — and the IR bound the derived `f(double)`.
    std::vector<Declaration*> own_set;
    class_own_member_set(class_scope, lookup_name, own_set);
    if (!is_dtor_call) {
        note_undecided_using(class_scope, lookup_name, *method_name_node, st.target_info());
    }
    // [class.member.lookup]/5 — the class declares nothing of that
    // name: the set is the bases' merged set, by the SAME walk
    // unqualified lookup runs (collect_from_bases, whose declaring
    // base contributes ITS own set through the producer above — so
    // `r.f(7)` on `R2<int> : D<int>` sees D's `using Base<T>::f`
    // unhiding `Base<int>::f(int)`). An ambiguous merge is left
    // unpinned: the IR's member lookup reports it. Never for a
    // destructor call — a base's destructor is not the receiver's.
    if (own_set.empty() && !is_dtor_call && class_scope->owning_decl
        && !class_scope->owning_decl->bases.empty()) {
        bool base_ambiguous = false;
        collect_class_base_members(class_scope->owning_decl, lookup_name,
                                   own_set, base_ambiguous);
        if (base_ambiguous) return;
        // [class.member.lookup] finds ONE declaration set, but calling a
        // non-static member through it also needs an unambiguous
        // derived-to-base conversion of the object ([P5c], #528: `D :
        // L, R` over `L, R : H`, `d.f()`). The Declaration graph does
        // not record which base edges are virtual, so a candidate
        // whose class is reached along more than one path is left
        // unpinned — the IR's member lookup, which counts subobjects,
        // decides it as before.
        std::function<int(const Declaration*, const Declaration*, int)>
            paths = [&](const Declaration* from, const Declaration* to,
                        int depth) -> int {
            if (!from || depth > 64) return 0;
            if (from == to) return 1;
            int n = 0;
            for (const Declaration* b : from->bases) {
                n += paths(b, to, depth + 1);
                if (n > 1) return n;
            }
            return n;
        };
        for (const Declaration* d : own_set) {
            const Declaration* owner =
                (d && d->owning_scope) ? d->owning_scope->owning_decl
                                       : nullptr;
            if (owner && paths(class_scope->owning_decl, owner, 0) > 1) {
                return;
            }
        }
    }
    const std::vector<Declaration*>* hit = &own_set;
    if (hit->empty()) return;
    std::vector<const Declaration*> member_fns =
        member_call_candidates(*hit, is_dtor_call);
    // CB-214 step 2: field-as-callable. `parent_->fun_(arg)` where
    // `fun_` is a class-typed Field on the receiver (the lambda
    // stored inside `transform_view`). When the lookup found a
    // Variable (Field) but no Function, re-target the call through
    // that Variable's class type's `operator()`. Mirrors the
    // callable-object dispatch in `resolve_callee` (lines ~2841)
    // but on the MemberAccess-callee path. Source: every range-
    // adaptor view's iterator dereference shape.
    bool went_field_callable_object = false;
    if (member_fns.empty() && !is_dtor_call) {
        for (const Declaration* d : *hit) {
            if (d->kind != DeclKind::Variable) continue;
            // Peel the Field's type slot to the class TID/NameRef.
            const Node* t = nullptr;
            if (d->synthesized_type) t = d->synthesized_type.get();
            else if (d->ast_node
                     && (d->ast_node->kind == NodeKind::FieldDecl
                          || d->ast_node->kind == NodeKind::VarDecl)
                     && !d->ast_node->children.empty()) {
                t = d->ast_node->children[0].get();
            }
            while (t && (t->kind == NodeKind::ReferenceType
                          || t->kind == NodeKind::QualifiedType)
                   && !t->children.empty()) {
                t = t->children[0].get();
            }
            if (!t) continue;
            // Lookup path from the type slot.
            std::vector<std::string_view> tpath;
            const Node* head_for_pin = nullptr;
            if (t->kind == NodeKind::NameRef) {
                tpath.push_back(t->text);
                head_for_pin = t;
            } else if (t->kind == NodeKind::TemplateId
                       && !t->children.empty() && t->children[0]) {
                head_for_pin = t->children[0].get();
                if (head_for_pin->kind == NodeKind::QualifiedName
                    && !head_for_pin->children.empty()
                    && head_for_pin->children.back()) {
                    head_for_pin = head_for_pin->children.back().get();
                }
                if (head_for_pin->kind == NodeKind::NameRef) {
                    tpath.push_back(head_for_pin->text);
                }
            } else if (t->kind == NodeKind::QualifiedName) {
                for (const auto& c : t->children) {
                    if (c && c->kind == NodeKind::NameRef) {
                        tpath.push_back(c->text);
                    }
                }
                if (!t->children.empty() && t->children.back()) {
                    head_for_pin = t->children.back().get();
                }
            }
            const Declaration* pinned_type = nullptr;
            if (head_for_pin
                && head_for_pin->resolved_decl
                && head_for_pin->resolved_decl->kind == DeclKind::Type
                && head_for_pin->resolved_decl->introduced_scope) {
                pinned_type = head_for_pin->resolved_decl;
            }
            if (tpath.empty() && !pinned_type) continue;
            LookupRequest tr;
            tr.path = tpath;
            tr.from_scope = (d->owning_scope ? d->owning_scope : scope);
            tr.kind = LookupKind::Ordinary;
            LookupResult tres = pinned_type ? LookupResult{}
                                            : lookup(st, tr);
            if (pinned_type) {
                tres.candidates.push_back(
                    const_cast<Declaration*>(pinned_type));
            }
            const Declaration* fcls = nullptr;
            for (const Declaration* cand : tres.candidates) {
                if (cand->kind == DeclKind::Type
                    && cand->introduced_scope) {
                    fcls = cand;
                    break;
                }
            }
            if (!fcls) continue;
            const Scope* fcls_scope = fcls->introduced_scope;
            if (fcls_scope->kind != ScopeKind::Class) {
                for (Scope* child : fcls_scope->children) {
                    if (child && child->kind == ScopeKind::Class) {
                        fcls_scope = child;
                        break;
                    }
                }
            }
            const auto* op_hit = fcls_scope->find_direct(
                std::string_view("operator()"));
            if (!op_hit) continue;
            for (Declaration* op : *op_hit) {
                if (op->kind == DeclKind::Function) member_fns.push_back(op);
            }
            if (!member_fns.empty()) {
                went_field_callable_object = true;
                break;
            }
        }
    }
    if (member_fns.empty()) return;

    std::vector<const Node*> args_v;
    if (args.kind == NodeKind::ArgList) {
        args_v.reserve(args.children.size());
        for (const auto& c : args.children) args_v.push_back(c.get());
    }
    // pick_best handles both concrete and template Declarations,
    // routing template candidates through `rank_template_candidate`
    // for argument-driven deduction. The instantiator side
    // (`materialise_pick`) then materialises the concrete instance
    // and threads `owning_class` through so the method's body sees
    // `this` in lower_call_expr.
    // pick_best handles both concrete and template Declarations,
    // routing template candidates through `rank_template_candidate`
    // for argument-driven deduction. The instantiator side
    // (`materialise_pick`) then materialises the concrete instance
    // and threads `owning_class` through so the method's body sees
    // `this` in lower_call_expr.
    if (member_fns.empty()) return;
    // Ref-qualified overload narrowing (CB-162): for the
    // `optional`/`expected` monadic-op set (`foo() & / const& / && /
    // const&&`) keep only the candidate matching the receiver's value
    // category and const-ness, so the single-pick instantiation path
    // materialises the right template overload (the IR-layer
    // `find_method` applies the same rule among collected instances).
    //
    // #2043 — superseded for the member's OWN call by the implicit
    // object parameter, ranked as the first argument inside
    // `pick_best` (`object_param_rank`): a const receiver makes a
    // non-const member NOT VIABLE, a const member on a non-const
    // receiver is viable but worse only where the argument
    // conversions tie, a static member is untouched by the receiver.
    // The field-as-callable re-target keeps the narrowing: there the
    // object is the FIELD, whose `mutable`-ness this does not model.
    // A receiver whose cv is not known keeps the narrowing too (see
    // `RecvCv`: an unknown cv never pins a member by a guess).
    ObjectArg object;
    const bool object_known = !went_field_callable_object
        && member_object_arg(member_access, scope, object, &st);
    if (!object_known) {
        narrow_ref_qualified_members(member_fns, member_access);
    }
    PickProbe member_probe;
    PickResult pick = pick_best(member_fns, args_v, st, scope,
                                 member_explicit_targs, nullptr,
                                 &member_probe,
                                 object_known ? &object : nullptr);
    if (!pick.concrete && !pick.template_decl) {
        note_nondeduced_braced_call(method, args_v, member_probe);
        note_excess_explicit_args(method, member_fns,
                                  member_explicit_targs, member_probe,
                                  args_v.size(), /*member_call=*/true, st.target_info());
    }
    // #2218: preserve a proven refusal in instance trees as well. The
    // lowerer owns reachability for eagerly instantiated unused bodies.
    if (object_known && object.is_volatile && !pick.concrete && !pick.template_decl) {
        bool all_refused = true;
        for (const Declaration* d : member_fns) {
            if (!d || object_param_rank(*d, object) != kRankIncompat) {
                all_refused = false;
                break;
            }
        }
        member_access.volatile_receiver_unviable = all_refused;
    }
    // #2043 — the one verdict the object parameter PROVES on its own:
    // every candidate is a non-static member the receiver cannot bind
    // (a non-const member on a const object, `&` on an rvalue, `&&` on
    // an lvalue). Recorded like #1394's refusals, drained only after
    // the resolve fixpoint converged, never in an uninstantiated body.
    if (object_known && !pick.concrete && !pick.template_decl
        && unviable_verdict_wanted() && g_template_body_depth == 0
        && !g_requirement_depth && !g_verdict_mute_depth) {
        bool all_refused = true;
        for (const Declaration* d : member_fns) {
            if (!d || object_param_rank(*d, object) != kRankIncompat) {
                all_refused = false;
                break;
            }
        }
        if (all_refused) {
            UnviableCall rec;
            rec.loc.line =
                static_cast<std::uint32_t>(method.start_loc.line);
            rec.loc.column =
                static_cast<std::uint32_t>(method.start_loc.column);
            rec.message = "no viable member function '"
                + std::string(method_name_node->text) + "': the object is "
                + (object.is_const ? "const" : "non-const")
                + (object.is_volatile ? " volatile" : "")
                + (object.is_rvalue ? " (an rvalue)" : " (an lvalue)")
                + " and no candidate's implicit object parameter binds it";
            record_or_stamp_unviable(method, method, std::move(rec.message));
        } else if (member_probe.ambiguous) {
            // #2043 r2 — the receiver's cv AND value category are KNOWN
            // and the ranker PROVED two candidates' conversion vectors
            // (object argument first) cross: [over.match.best]/2 says
            // ill-formed. Without this the call stays unpinned and the
            // IR's `find_method` → `pick_by_const` picks by constness
            // SILENTLY. An unknown receiver keeps that old path.
            UnviableCall rec;
            rec.loc.line =
                static_cast<std::uint32_t>(method.start_loc.line);
            rec.loc.column =
                static_cast<std::uint32_t>(method.start_loc.column);
            rec.message = "call to member function '"
                + std::string(method_name_node->text)
                + "' is ambiguous (the implicit object argument and the "
                  "arguments rank no candidate best)";
            record_or_stamp_unviable(method, method, std::move(rec.message));
        }
    }
    // refbind S4 — every candidate refused, each for a PROVEN reason:
    // its implicit object parameter cannot bind the object, or an
    // argument cannot bind its parameter. The set must be exactly the
    // class's functions of that name (no data member or field-as-
    // callable in it). An all-object refusal at the TU root is #2043's
    // verdict above, reported once.
    if (object_known && !pick.concrete && !pick.template_decl
        && !member_probe.ambiguous
        && std::all_of(hit->begin(), hit->end(),
                       [](const Declaration* d) {
                           return d && d->kind == DeclKind::Function;
                       })
        && !class_using_set_undecided(class_scope, lookup_name)) {
        bool all_object_refused = true;
        for (const Declaration* d : member_fns) {
            if (!d || object_param_rank(*d, object) != kRankIncompat) {
                all_object_refused = false;
                break;
            }
        }
        if (!(all_object_refused && g_record_unviable)) {
            note_unviable_member_call(method, method_name_node->text,
                                      member_fns, args_v, member_probe,
                                      object, st, scope);
        }
    }
    // Member-template-of-class-template path: if the receiver is a
    // class-template instance (`v.eb(3, 4)` where `v: V<int>`) and
    // the picker landed on the inner method template, find the
    // substituted spec instance Declaration for the receiver type
    // and pass it through to `materialise_pick`. That lets the
    // instantiator:
    //   * augment the mapping with the outer template's params
    //     (`T → int`) so field references in the body lower
    //     correctly,
    //   * use the substituted class name as canonical prefix
    //     (`V<int>::eb<int, int>`, not `V::eb<int, int>`), so
    //     downstream resolution unambiguously identifies the
    //     owning class instance,
    //   * register the new method instance in the substituted
    //     class's scope so `collect_functions` can pick up
    //     `owning_class` for the `this` parameter.
    const Declaration* outer_class_inst = nested_template_receiver
        && class_scope && class_scope->owning_decl
        && !class_scope->owning_decl->is_template ? class_scope->owning_decl : nullptr;
    if (!outer_class_inst && pick.template_decl && base.kind == NodeKind::TemplateId) {
        // Spell the receiver type's canonical name and look it up
        // in the registry. cpplet's canonical naming strips the
        // namespace prefix (`vector<int, allocator<int>>`, not
        // `std::vector<...>`), so we also try a bare-name fallback:
        // peel any leading `ns::` prefix off the head NameRef when
        // the qualified spelling misses.
        std::string outer_canon;
        const bool spelled = spell_tid_canonical(base, outer_canon, st.target_info());
        if (!spelled) keydbg::note_unspellable(outer_canon, "member-template outer");
        keydbg::Context kctx(&base, &st, "scope-walk (member-template outer)");
        const Instance* spec = nullptr;
        if (spelled && !outer_canon.empty()) {
            spec = registry.find(outer_canon);
        }
        if (!spec) {
            // Same defaults-completed retry as the callable-object
            // path (searcher/#125 root cause).
            std::string filled;
            if (spell_tid_canonical_fill_defaults(base, filled, st.target_info())) {
                spec = registry.find(filled);
            }
        }
        if (!spec && !base.children.empty() && base.children[0]
            && base.children[0]->kind == NodeKind::QualifiedName
            && !base.children[0]->children.empty()
            && base.children[0]->children.back()) {
            // Retry with just the leaf name as the TemplateId head.
            // Synthesize a stack-local TemplateId(NameRef leaf, args)
            // and spell that.
            Node bare;
            bare.kind = NodeKind::TemplateId;
            Node leaf;
            leaf.kind = NodeKind::NameRef;
            leaf.text = base.children[0]->children.back()->text;
            bare.children.push_back(NodePtr{}); // placeholder
            // We can't move-from leaf into NodePtr easily here;
            // build via a small helper.
            auto leaf_ptr = std::make_unique<Node>();
            leaf_ptr->kind = NodeKind::NameRef;
            leaf_ptr->text = base.children[0]->children.back()->text;
            bare.children[0] = std::move(leaf_ptr);
            if (base.children.size() >= 2 && base.children[1]) {
                bare.children.push_back(deep_copy(*base.children[1]));
            }
            std::string bare_canon;
            if (spell_tid_canonical(bare, bare_canon, st.target_info())
                && !bare_canon.empty()) {
                spec = registry.find(bare_canon);
            }
        }
        if (spec && spec->decl && spec->decl->is_specialization) {
            outer_class_inst = spec->decl;
        }
    }
    const Declaration* picked = outer_class_inst
        ? materialise_pick_with_outer(pick, outer_class_inst,
                                       st, registry, diagnostics)
        : materialise_pick(pick, st, registry, diagnostics);
    if (picked) {
        // For the CB-138 TemplateId-method shape, pin on both the
        // outer TemplateId (so binding-pass picks it up via
        // `member_access.children[1]->resolved_decl`) and the inner
        // NameRef (so lookup paths that drill into the TemplateId
        // head see the same target).
        method.resolved_decl = picked;
        method.is_field_callable_pin = went_field_callable_object;
        if (method_name_node != &method) {
            method_name_node->resolved_decl = picked;
            method_name_node->is_field_callable_pin =
                went_field_callable_object;
        }
    }
}

}  // namespace

// refbind S5 (#2275) — see overload.h.
NodePtr argument_binding_type(const Node& arg, IrOperandShape operand,
                              SymbolTable& st, const Scope* scope,
                              const InstanceRegistry* registry) {
    if (operand.kind == IrOperandShape::Kind::Unknown) return nullptr;
    const Node* e = &arg;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    // A braced list initialises the parameter by [over.ics.list], not
    // by [dcl.init.ref]/5 on an expression; a string literal's array
    // type is the ranker's business.
    if (e->kind == NodeKind::InitList || e->kind == NodeKind::StringLit) {
        return nullptr;
    }
    if (tree_has_dependent_name_ref(arg)) return nullptr;
    NodePtr at = infer_operand_type(arg, st, scope, registry);
    if (!at || tree_has_dependent_name_ref(*at)) return nullptr;
    // The caller's operand must BE this expression: a site that hands
    // the converted node with a different AST (a cast whose subject was
    // lowered, a statement node) would otherwise be judged by the
    // wrong type and category. Agreement with the lowered type's shape
    // is the check — anything it cannot read vetoes nothing.
    const Node* x = at.get();
    if (x->kind == NodeKind::ReferenceType && !x->children.empty()) {
        x = x->children[0].get();
    }
    while (x && x->kind == NodeKind::QualifiedType && !x->children.empty()) {
        x = x->children[0].get();
    }
    if (!x) return nullptr;
    const KeywordId kw = x->kind == NodeKind::BuiltinType ? x->keyword_id
                                                          : KeywordId::Invalid;
    auto is_enum = [&]() {
        if (x->kind != NodeKind::NameRef && x->kind != NodeKind::QualifiedName) {
            return false;
        }
        const Node* leaf = x;
        if (x->kind == NodeKind::QualifiedName && !x->resolved_decl
            && !x->children.empty() && x->children.back()) {
            leaf = x->children.back().get();
        }
        const Declaration* d = leaf->resolved_decl;
        return d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl;
    };
    bool agrees = false;
    switch (operand.kind) {
    case IrOperandShape::Kind::Class: {
        const Declaration* d = refbind::class_of(*x, st, scope);
        agrees = d && operand.class_ast && d->ast_node == operand.class_ast;
        break;
    }
    case IrOperandShape::Kind::Bool:
        agrees = kw == KeywordId::Bool;
        break;
    case IrOperandShape::Kind::Floating:
        agrees = kw == KeywordId::Float || kw == KeywordId::Double
            || kw == KeywordId::Float16 || kw == KeywordId::Float32
            || kw == KeywordId::Float64 || kw == KeywordId::Float128
            || kw == KeywordId::BFloat16;
        break;
    case IrOperandShape::Kind::Integer:
        switch (kw) {
        case KeywordId::Char: case KeywordId::Char8T:
        case KeywordId::Char16T: case KeywordId::Char32T:
        case KeywordId::WCharT: case KeywordId::Short:
        case KeywordId::Int: case KeywordId::Long:
        case KeywordId::Signed: case KeywordId::Unsigned:
            agrees = true;
            break;
        default:
            agrees = is_enum();
            break;
        }
        break;
    case IrOperandShape::Kind::Pointer:
        agrees = x->kind == NodeKind::PointerType;
        break;
    case IrOperandShape::Kind::Unknown:
        break;
    }
    return agrees ? std::move(at) : nullptr;
}

// refbind S5 (#2275) — see overload.h.
refbind::Category argument_value_category(const Node& arg,
                                          const Node* inferred,
                                          SymbolTable& st,
                                          const Scope* scope) {
    return arg_category(arg, inferred, st, scope);
}

// refbind S5 (#2275) — see overload.h.
bool reference_param_refuses_argument(const Node& param_ref,
                                      const Node& arg_type,
                                      refbind::Category category,
                                      SymbolTable& st, const Scope* scope,
                                      const Scope* param_scope) {
    return reference_param_binding(param_ref, arg_type, category, st, scope,
                                   param_scope)
        == ReferenceParamAnswer::Refuses;
}

// refbind S6 — see overload.h.
ReferenceParamAnswer reference_param_binding(const Node& param_ref,
                                             const Node& arg_type,
                                             refbind::Category category,
                                             SymbolTable& st,
                                             const Scope* scope,
                                             const Scope* param_scope) {
    if (param_ref.kind != NodeKind::ReferenceType || param_ref.children.empty()
        || !param_ref.children[0]) {
        return ReferenceParamAnswer::Unknown;
    }
    // An unstamped ReferenceType is UNDEFINED (CLAUDE.md landmines).
    if (param_ref.punct_id != PunctuatorId::Amp
        && param_ref.punct_id != PunctuatorId::LogicalAnd) {
        return ReferenceParamAnswer::Unknown;
    }
    if (tree_has_dependent_name_ref(param_ref)) {
        return ReferenceParamAnswer::Unknown;
    }
    const refbind::Result r = refbind::ref_binding(
        arg_type, top_cv_quals(arg_type), category, param_ref, st, scope,
        param_scope, /*allow_udc=*/true);
    if (r.verdict == refbind::Verdict::Direct
        || r.verdict == refbind::Verdict::ViaTemporary) {
        return ReferenceParamAnswer::Binds;
    }
    if (r.verdict != refbind::Verdict::NotViable || !r.hard) {
        return ReferenceParamAnswer::Unknown;
    }
    switch (r.reason) {
    case refbind::Reason::CvDrop:
    case refbind::Reason::NonConstLrefNeedsTemp:
    case refbind::Reason::VolatileLrefFromRvalue:
    case refbind::Reason::RelatedLvalueToRref:
    case refbind::Reason::LvalueToRref:
    case refbind::Reason::RvalueToNonConstLref:
        return ReferenceParamAnswer::Refuses;
    default:
        // A TYPE mismatch (`IncompatibleReferent`, `ArrayExtent`) is the
        // IR scorer's own comparison of the lowered types; the veto adds
        // the binding rules only, so a semantic type the IR does not
        // share cannot take a candidate the IR finds viable out.
        return ReferenceParamAnswer::Unknown;
    }
}

// Punctuator → operator-function name. Returns empty for puncts
// that aren't overloadable operators (matches the slice-8 operator-
// name rule). Declared in overload.h (w118 r4: deduce.cpp shares it).
std::string_view op_name_for_punct(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Plus:           return "operator+";
        case PunctuatorId::Minus:          return "operator-";
        case PunctuatorId::Star:           return "operator*";
        case PunctuatorId::Slash:          return "operator/";
        case PunctuatorId::Percent:        return "operator%";
        case PunctuatorId::Amp:            return "operator&";
        case PunctuatorId::Pipe:           return "operator|";
        case PunctuatorId::Caret:          return "operator^";
        case PunctuatorId::Tilde:          return "operator~";
        case PunctuatorId::LogicalNot:     return "operator!";
        case PunctuatorId::Assign:         return "operator=";
        case PunctuatorId::Less:           return "operator<";
        case PunctuatorId::Greater:        return "operator>";
        case PunctuatorId::Equal:          return "operator==";
        case PunctuatorId::NotEqual:       return "operator!=";
        case PunctuatorId::LessEqual:      return "operator<=";
        case PunctuatorId::GreaterEqual:   return "operator>=";
        case PunctuatorId::Spaceship:      return "operator<=>";
        case PunctuatorId::LogicalAnd:     return "operator&&";
        case PunctuatorId::LogicalOr:      return "operator||";
        case PunctuatorId::LeftShift:      return "operator<<";
        case PunctuatorId::RightShift:     return "operator>>";
        case PunctuatorId::PlusAssign:     return "operator+=";
        case PunctuatorId::MinusAssign:    return "operator-=";
        case PunctuatorId::StarAssign:     return "operator*=";
        case PunctuatorId::SlashAssign:    return "operator/=";
        case PunctuatorId::PercentAssign:  return "operator%=";
        case PunctuatorId::AmpAssign:      return "operator&=";
        case PunctuatorId::PipeAssign:     return "operator|=";
        case PunctuatorId::CaretAssign:    return "operator^=";
        case PunctuatorId::LeftShiftAssign: return "operator<<=";
        case PunctuatorId::RightShiftAssign: return "operator>>=";
        case PunctuatorId::PlusPlus:       return "operator++";
        case PunctuatorId::MinusMinus:     return "operator--";
        case PunctuatorId::Arrow:          return "operator->";
        case PunctuatorId::ArrowStar:      return "operator->*";
        case PunctuatorId::Comma:          return "operator,";
        default:                           return {};
    }
}

namespace {

// Is the operand's static type a class (`struct`/`class`) rather
// than a builtin? Used by the C++20 `!=` rewrite to skip the
// `operator==` retry for `int != int` and other builtin pairs
// where the standard's rewrite doesn't apply.
// `registry` is optional but load-bearing for an operand that is a
// member call on a class-template INSTANCE (`r.begin()`): only the
// structural registry match inside `infer_type` can name the receiver
// class, so without it the inferred type is null, the operand reads as
// non-class, and every user-defined / rewritten candidate path below is
// skipped — `r.begin() == r.end()` silently degraded to a built-in
// struct comparison (#971).
bool operand_is_class_typed(const Node& expr, SymbolTable& st,
                             const Scope* scope,
                             const InstanceRegistry* registry) {
    NodePtr hold;
    const Node* t = infer_type_memo(expr, st, scope, registry, hold);
    if (!t) return false;
    const Node* probe = t;
    // Peel `ReferenceType` / `QualifiedType` wrappers to reach
    // the leaf NameRef / TemplateId / BuiltinType.
    while (probe
           && (probe->kind == NodeKind::ReferenceType
                || probe->kind == NodeKind::QualifiedType
                || probe->kind == NodeKind::PointerType)) {
        if (probe->children.empty() || !probe->children[0]) return false;
        probe = probe->children[0].get();
    }
    if (!probe) return false;
    if (probe->kind == NodeKind::BuiltinType) return false;
    if (probe->kind != NodeKind::NameRef
        && probe->kind != NodeKind::TemplateId
        && probe->kind != NodeKind::QualifiedName) return false;
    // For NameRef / QualifiedName resolve via lookup and check
    // the Declaration's kind. TemplateId we accept as class-typed
    // (it's almost always a class template instance — the picker
    // can still filter mismatched candidates later).
    if (probe->kind == NodeKind::TemplateId) return true;
    // CB-67: a class-scope `using` alias (`using reverse_iterator =
    // std::reverse_iterator<iterator>;` inside `array<T, N>`) gets
    // returned from `auto rb = a.rbegin();` as a bare NameRef whose
    // text is the alias name. The name isn't visible at the
    // outer call site, so ordinary lookup misses; but the deep-
    // copied NameRef still carries the alias's `resolved_decl`
    // pin pointing at the `UsingAliasDecl`. When that alias's
    // target is itself a class-template (TemplateId), honor the
    // pin without going through ordinary lookup. Narrow to this
    // exact shape — broader peeling (e.g. recognising any
    // resolved Type Decl as class-typed) widens the predicate
    // and trips the resolver on `optional<int> <=> std::nullopt`.
    if (probe->kind == NodeKind::NameRef
        && probe->resolved_decl
        && probe->resolved_decl->ast_node
        && probe->resolved_decl->ast_node->kind
                == NodeKind::UsingAliasDecl) {
        const Node& ad = *probe->resolved_decl->ast_node;
        if (ad.children.size() >= 2 && ad.children[1]
            && ad.children[1]->kind == NodeKind::TemplateId) {
            return true;
        }
    }
    // Auto-deduction may stash a NameRef whose `resolved_decl` is
    // pinned to a nested ClassDecl (e.g. `auto it = w.begin()`
    // where `begin` returns the inner `iterator` class of a class
    // template). At the call site `iterator` isn't visible via
    // ordinary lookup — it's nested inside the template instance —
    // so the path-based lookup below would miss. Honor the pin
    // directly when it points at a class. CB-205 follow-on:
    // without this, `it != e` skips the `!=` → `==` rewrite at
    // line 4127 and silently degrades to a bitwise BinaryOp Ne on
    // structs, breaking every view-iterator `while (it != e)`.
    if (probe->kind == NodeKind::NameRef
        && probe->resolved_decl
        && probe->resolved_decl->ast_node
        && probe->resolved_decl->ast_node->kind
                == NodeKind::ClassDecl) {
        return true;
    }
    std::vector<std::string_view> path;
    if (probe->kind == NodeKind::NameRef) {
        path.push_back(probe->text);
    } else {
        for (const auto& c : probe->children) {
            if (c->kind != NodeKind::NameRef) return false;
            path.push_back(c->text);
        }
    }
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return false;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type) return true;
    }
    return false;
}

// w93 r3 — the enumeration a TYPE node names (a NameRef /
// QualifiedName resolving to an EnumDecl), seen through top-level cv
// and, when `peel_refs`, references; null when it names none or the
// name does not resolve here. [over.match.oper]/3.3.4 compares
// PARAMETER types, where `const E&` is not `E`: pass `peel_refs =
// false` for a declared parameter.
//
// w93 r4 — it answers TYPE identity, not the spelling: a name bound to
// a plain `using EE = E;` / `typedef E ET;` (or a chain of them) names
// the SAME type ([dcl.typedef]/2), so the hop follows the alias
// declaration's own target (`ast_helpers::alias_target_of`, the same
// hop `value_category::alias_hop_through_pin` takes) and continues the
// lookup from the alias's own scope; cv / references met after a hop
// get the same treatment as at the top (`using ER = const E&;` as a
// parameter is still not `E`). An alias TEMPLATE (`Id<E>`, a
// TemplateId) and anything unresolvable answer null — the caller then
// keeps the built-in, as before.
static const Declaration* enum_decl_of_type_node(const Node* probe,
                                                 bool peel_refs,
                                                 SymbolTable& st,
                                                 const Scope* scope) {
    for (int hops = 0; hops < 8; ++hops) {
        while (probe
               && ((peel_refs && probe->kind == NodeKind::ReferenceType)
                   || probe->kind == NodeKind::QualifiedType)) {
            if (probe->children.empty() || !probe->children[0]) {
                return nullptr;
            }
            probe = probe->children[0].get();
        }
        if (!probe) return nullptr;
        if (probe->kind != NodeKind::NameRef
            && probe->kind != NodeKind::QualifiedName) return nullptr;
        const Declaration* found = nullptr;
        if (probe->resolved_decl && probe->resolved_decl->ast_node) {
            found = probe->resolved_decl;
        } else {
            std::vector<std::string_view> path;
            if (probe->kind == NodeKind::NameRef) {
                path.push_back(probe->text);
            } else {
                for (const auto& c : probe->children) {
                    if (!c || c->kind != NodeKind::NameRef) return nullptr;
                    path.push_back(c->text);
                }
            }
            if (path.empty()) return nullptr;
            LookupRequest req;
            req.path = std::move(path);
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st, req);
            if (!res.found_any() || res.is_ambiguous) return nullptr;
            for (const Declaration* d : res.candidates) {
                if (d->kind != DeclKind::Type || !d->ast_node) continue;
                const NodeKind k = d->ast_node->kind;
                if (k != NodeKind::EnumDecl && k != NodeKind::UsingAliasDecl
                    && k != NodeKind::TypedefDecl) continue;
                if (found && found->ast_node != d->ast_node) return nullptr;
                found = d;
            }
            if (!found) return nullptr;
        }
        if (found->ast_node->kind == NodeKind::EnumDecl) return found;
        if (found->kind != DeclKind::Type) return nullptr;
        const Node* tgt = ast_helpers::alias_target_of(*found->ast_node);
        if (!tgt) return nullptr;
        probe = tgt;
        if (found->owning_scope) scope = found->owning_scope;
    }
    return nullptr;
}

// c2-r2 — true when `expr`'s type is provably an ENUMERATION (seen
// through references and cv): the one class-or-enumeration operand
// kind whose operators all have a built-in reading ([over.built]:
// the operand promotes). Unknown / unresolvable → false.
bool operand_is_enum_typed(const Node& expr, SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry) {
    NodePtr hold;
    const Node* t = infer_type_memo(expr, st, scope, registry, hold);
    if (!t) return false;
    const Node* probe = t;
    while (probe
           && (probe->kind == NodeKind::ReferenceType
               || probe->kind == NodeKind::QualifiedType)) {
        if (probe->children.empty() || !probe->children[0]) return false;
        probe = probe->children[0].get();
    }
    if (!probe) return false;
    if (probe->kind != NodeKind::NameRef
        && probe->kind != NodeKind::QualifiedName) return false;
    if (probe->resolved_decl && probe->resolved_decl->ast_node) {
        return probe->resolved_decl->ast_node->kind == NodeKind::EnumDecl;
    }
    std::vector<std::string_view> path;
    if (probe->kind == NodeKind::NameRef) {
        path.push_back(probe->text);
    } else {
        for (const auto& c : probe->children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
            path.push_back(c->text);
        }
    }
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return false;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type && d->ast_node
            && d->ast_node->kind == NodeKind::EnumDecl) {
            return true;
        }
    }
    return false;
}

// Try a member-operator lookup: if `args[0]` has a class type, look
// up `name` inside that class's introduced scope and run pick_best
// against args[1..] (since `this` is the implicit first argument).
// Returns the picked Declaration or nullptr.
//
// When `registry`/`diagnostics` are non-null, a templated winner gets
// materialised on demand via `materialise_pick` — needed for
// templated member operators (`template<class X> C& operator+=(const
// C<X>&)`). The two-arg overload below preserves the caller's
// concrete-only behaviour for paths that don't (yet) thread the
// instance registry through.
const Declaration* try_member_operator(SymbolTable& st,
                                        const std::vector<const Node*>& args,
                                        const Scope* scope,
                                        std::string_view name,
                                        InstanceRegistry* registry = nullptr,
                                        Diagnostics* diagnostics = nullptr,
                                        PickProbe* outcome = nullptr,
                                        const Declaration** selected = nullptr,
                                        const InstanceRegistry* query_registry = nullptr) {
    const InstanceRegistry* active_registry = registry ? registry : query_registry;
    if (selected) *selected = nullptr;
    if (args.empty()) return nullptr;
    // #971 — the active_registry is what lets `infer_type` name the receiver
    // class of a member call on a class-template INSTANCE, so a
    // prvalue receiver (`r.begin() == …`) reaches its class scope here
    // the same way an lvalue one does.
    NodePtr lhs_hold;
    const Node* lhs_type =
        infer_type_memo(*args[0], st, scope, active_registry, lhs_hold);
    if (!lhs_type) return nullptr;
    // Peel one ReferenceType / QualifiedType wrapper — `v = u` where
    // `v` is `vector<int>&` (an lvalue param) should still find
    // `vector<int>::operator=`. Mirrors the peel in
    // `operand_is_class_typed` / `resolve_member_call`.
    const Node* probe = lhs_type;
    // time7 — the rest (member lookup, `pick_best`, materialisation) does
    // not see the site's memo; `lhs_type` stays owned by it meanwhile.
    OperandTypeMemoSuspend operand_memo_off;
    // Remember the receiver's cv-qualification while peeling — the
    // const/non-const member-overload narrowing below needs it.
    bool lhs_is_const = false;
    while (probe
           && (probe->kind == NodeKind::ReferenceType
                || probe->kind == NodeKind::QualifiedType)) {
        if (probe->kind == NodeKind::QualifiedType
            && probe->keyword_id == KeywordId::Const) {
            lhs_is_const = true;
        }
        if (probe->children.empty() || !probe->children[0]) return nullptr;
        probe = probe->children[0].get();
    }
    if (!probe) return nullptr;
    // Extract the lookup path. NameRef / QualifiedName direct;
    // TemplateId routes through its head (primary template name).
    // Mirrors `resolve_member_call`'s path-extraction so a templated
    // receiver (`vector<int>`) resolves into the primary class scope
    // just like a member-call would.
    // Canonicalize TemplateId components in the lookup path. For
    // `outer<int>::iter` the receiver-type AST is
    // `QualifiedName(TemplateId outer<int>, NameRef iter)`. Plain
    // NameRef extraction gives `["iter"]` (the TemplateId head is
    // skipped) — that misses the surrounding `outer<int>` instance
    // scope, so the lookup never lands on the nested class and the
    // member-operator search returns null. Spelling the TemplateId
    // canonically (`outer<int>`) lets `walk_chain` step into the
    // registered instance and find `iter` inside it. CB-81.
    std::vector<std::string_view> class_path;
    std::vector<std::string> owned_canonical;  // keep storage alive
    auto push_component = [&](const Node& n) -> bool {
        if (n.kind == NodeKind::NameRef) {
            class_path.push_back(n.text);
            return true;
        }
        if (n.kind == NodeKind::TemplateId) {
            std::string canon;
            if (!spell_tid_canonical(n, canon, st.target_info())) return false;
            owned_canonical.push_back(std::move(canon));
            class_path.push_back(st.intern(owned_canonical.back()));
            return true;
        }
        return false;
    };
    // #1235 — the operand's type name may be a type ALIAS (`using
    // NodePtr = std::unique_ptr<Node>;`). The looked-up Declaration is
    // then the alias, which carries no member scope, and this search
    // used to give up right here: `*ty` never pinned
    // `unique_ptr::operator*`, so the expression stayed UNTYPED and
    // `pick_best` declined every overload set with more than one
    // candidate — `canonical::spell(*ty, out)` in cpplet's own
    // instantiate.cpp was left unresolved. Chase the alias target and
    // retry, bounded, exactly like the #729 loop in
    // `resolve_member_call`. Names inside an alias's target are
    // written in the ALIAS'S OWN scope (`using string =
    // basic_string<...>` spells a bare `basic_string` only resolvable
    // from inside std), so each hop looks up from there.
    const Declaration* class_d = nullptr;
    Scope* lookup_from = const_cast<Scope*>(scope);
    const Declaration* concrete_receiver = has_nested_template_head(*probe)
        ? class_decl_for_type(*probe, st, scope, active_registry) : nullptr;
    if (concrete_receiver && !concrete_receiver->is_template
        && !concrete_receiver->is_dependent
        && scope_pred::is_class(concrete_receiver->introduced_scope))
        class_d = concrete_receiver;
    for (int hop = 0; !class_d && hop < 4; ++hop) {
        class_path.clear();
        if (probe->kind == NodeKind::NameRef) {
            class_path.push_back(probe->text);
        } else if (probe->kind == NodeKind::QualifiedName) {
            // Multi-component qualified path. Try with TemplateId
            // components canonicalised first (CB-81 — needed for
            // `outer<int>::iter` to land on the nested instance). If
            // that path lookup fails, fall through to the legacy
            // single-component-of-head extraction so existing
            // single-step shapes (`n::size_type`) continue to resolve
            // through the primary-template path.
            for (const auto& c : probe->children) {
                if (!c) { class_path.clear(); break; }
                if (!push_component(*c)) { class_path.clear(); break; }
            }
        } else if (probe->kind == NodeKind::TemplateId
                   && !probe->children.empty()
                   && probe->children[0]) {
            // Plain TemplateId receiver (e.g. `vector<int>`). Use the
            // primary's bare name as the lookup key — mirrors
            // `resolve_member_call`. The picker handles the
            // template-vs-instance ranking when ordinary lookup lands
            // on the primary Type Decl.
            if (probe->children[0]->kind == NodeKind::NameRef) {
                class_path.push_back(probe->children[0]->text);
            } else if (probe->children[0]->kind
                           == NodeKind::QualifiedName) {
                for (const auto& c : probe->children[0]->children) {
                    if (c && c->kind == NodeKind::NameRef) {
                        class_path.push_back(c->text);
                    }
                }
            }
        }
        if (class_path.empty()) return nullptr;
        LookupRequest class_req;
        class_req.path = class_path;
        class_req.from_scope = lookup_from;
        class_req.kind = LookupKind::Ordinary;
        LookupResult class_res = lookup(st, class_req);
        class_d = nullptr;
        if (class_res.found_any() && !class_res.is_ambiguous) {
            for (const Declaration* d : class_res.candidates) {
                if (d && d->kind == DeclKind::Type) { class_d = d; break; }
            }
        }
        // w31 — the operand is a call of a MEMBER function (`b[2]`
        // pinned to `B<3>::operator[]`, `v.front()`) whose declared
        // return type `infer_type` hands back as written: a bare
        // `reference` names the member class of the function's OWN
        // class ([basic.lookup.general] — names in a member's
        // declarator are looked up in its class), not anything visible
        // at the operator. Retry from the function's scope, once, on
        // the first hop only (later hops already look up from the
        // alias's own scope). #1515 — the same holds for a NAMESPACE
        // function: `namespace n { S<char>& h(S<char>&); }` spells its
        // return type from inside `n`, so `n::h(s) << 2.5` (and every
        // `os << "s" << 2.5` whose first step is std's free
        // `operator<<` template) found no class at the operator and
        // silently lowered a built-in shift.
        if (!class_d && hop == 0 && args[0]->resolved_decl
            && args[0]->resolved_decl->kind == DeclKind::Function
            && args[0]->resolved_decl->owning_scope
            && (args[0]->resolved_decl->owning_scope->kind
                    == ScopeKind::Class
                || args[0]->resolved_decl->owning_scope->kind
                    == ScopeKind::Namespace)) {
            LookupRequest member_req = class_req;
            member_req.from_scope =
                const_cast<Scope*>(args[0]->resolved_decl->owning_scope);
            LookupResult member_res = lookup(st, member_req);
            if (member_res.found_any() && !member_res.is_ambiguous) {
                for (const Declaration* d : member_res.candidates) {
                    if (d && d->kind == DeclKind::Type) { class_d = d; break; }
                }
            }
            if (class_d) {
                lookup_from =
                    const_cast<Scope*>(args[0]->resolved_decl->owning_scope);
            }
        }
        // Fallback: when ordinary path lookup couldn't find the class
        // (the receiver type is a NameRef pinned to a nested Type
        // inside a class-template primary — `auto b = l.begin();`
        // deduces to the primary's `iter` since the instance
        // instantiates lazily), use the NameRef's `resolved_decl`
        // directly. CB-81 — without this the member-operator dispatch
        // falls through to a primitive struct comparison for any
        // nested-iterator type whose declaration site is inside a
        // class template body.
        if (!class_d
            && probe->kind == NodeKind::NameRef
            && probe->resolved_decl
            && probe->resolved_decl->kind == DeclKind::Type) {
            class_d = probe->resolved_decl;
        }
        if (!class_d && probe->kind == NodeKind::TemplateId) {
            // A deduced return type may retain its declaration's bare
            // template head (e.g. n::make() returns n::iterator<T>).
            // Its pinned type identity survives at a use outside n.
            concrete_receiver = class_decl_for_type(*probe, st, scope, active_registry);
            if (concrete_receiver && !concrete_receiver->is_template
                && !concrete_receiver->is_dependent
                && scope_pred::is_class(concrete_receiver->introduced_scope))
                class_d = concrete_receiver;
        }
        if (!class_d) return nullptr;
        if (class_d->introduced_scope) break;
        // An alias Declaration — retarget `probe` at what it names and
        // go around. A TemplateId target also feeds the instance
        // lookup below, which is what lets `NodePtr` reach
        // `unique_ptr<Node>::operator*` rather than the primary's.
        if (!class_d->ast_node) return nullptr;
        const Node& ad = *class_d->ast_node;
        const Node* tgt = nullptr;
        if (ad.kind == NodeKind::UsingAliasDecl
            && ad.children.size() >= 2) {
            tgt = ad.children[1].get();
        } else if (ad.kind == NodeKind::TypedefDecl
                   && !ad.children.empty()) {
            tgt = ad.children[0].get();
        }
        if (!tgt) return nullptr;
        // Keep the cv-qualification the alias itself adds (`using CP =
        // const P;`) so the const/non-const member narrowing below
        // still sees a const receiver.
        for (const Node* q = tgt;
             q && (q->kind == NodeKind::ReferenceType
                    || q->kind == NodeKind::QualifiedType);
             q = q->children.empty() ? nullptr : q->children[0].get()) {
            if (q->kind == NodeKind::QualifiedType
                && q->keyword_id == KeywordId::Const) {
                lhs_is_const = true;
            }
        }
        probe = &strip_cv_ref(*tgt);
        if (class_d->owning_scope) {
            lookup_from = const_cast<Scope*>(class_d->owning_scope);
        }
        class_d = nullptr;
    }
    if (!class_d || !class_d->introduced_scope) return nullptr;
    // For class templates, `introduced_scope` is the TemplateParams
    // wrapper — the actual member scope is the Class child. Walk one
    // level down to land on the Class scope (mirrors
    // `resolve_member_call`).
    auto class_scope_of = [](const Declaration* cd) -> const Scope* {
        if (!cd || !cd->introduced_scope) return nullptr;
        const Scope* s = cd->introduced_scope;
        if (s->kind != ScopeKind::Class) {
            for (const Scope* c : s->children) {
                if (c && c->kind == ScopeKind::Class) return c;
            }
        }
        return s->kind == ScopeKind::Class ? s : nullptr;
    };
    // Member name lookup walks base classes: a derived instance whose
    // own scope lacks `operator<op>` inherits the base's. Search
    // breadth-first from the most-derived class and stop at the first
    // level that declares the name — derived hides base
    // ([class.member.lookup]). CB-167: `D : Base` with `Base::
    // operator==` and no `D::operator==` must still dispatch the base
    // operator instead of degrading to a default struct compare.
    // w59-r2 (#1515) — a class-template INSTANCE records each base
    // whose specifier names a template (`struct SS<C> : S<C>`) as that
    // template's PRIMARY (scope_builder's CB-211 approximation), so a
    // walk from the instance continued among the primary's members,
    // whose parameter types are still dependent. Its own ClassDecl
    // carries the SUBSTITUTED base specifier (`S<char>`): name the
    // base instance through it, and keep the recorded base when that
    // does not resolve. A primary's own walk is unchanged (its
    // specifiers are dependent).
    auto collect_member_fns =
        [&](const Declaration* root,
            std::vector<const Declaration*>& out) {
        std::unordered_set<const Node*> seen;
        std::vector<const Declaration*> level{root};
        std::unordered_set<const Declaration*> visited{root};
        while (!level.empty() && out.empty()) {
            std::vector<const Declaration*> next;
            for (const Declaration* cd : level) {
                const Scope* cs = class_scope_of(cd);
                if (cs) {
                    // #2133 — the class's OWN set by the one producer
                    // member access and unqualified lookup read
                    // (lookup.h `class_own_member_set`), never the raw
                    // bucket: [over.match.oper]/3.1 takes the member
                    // candidates by qualified lookup of `operator@` in
                    // the class, so a using-declaration's operators
                    // join it ([namespace.udecl]/15 — own declarations
                    // first, so a same-signature derived member hides
                    // the base's), and a class-template base's
                    // using-declared operators are the base INSTANCE's.
                    // Read raw, an instance's bucket held `using
                    // Bs<T>::operator[]`'s PRIMARY entries, which the
                    // picker cannot score (dependent `this`), so
                    // `d[1]` bound the derived `operator[](double)`.
                    std::vector<Declaration*> own;
                    class_own_member_set(cs, name, own);
                    note_undecided_using(cs, name, *args[0], st.target_info());
                    for (const Declaration* d : own) {
                        if (d->kind != DeclKind::Function) continue;
                        if (d->ast_node
                            && !seen.insert(d->ast_node).second) continue;
                        out.push_back(d);
                    }
                }
                for (const Declaration* b : concrete_member_bases(cd, st, active_registry)) {
                    if (b && visited.insert(b).second) next.push_back(b);
                }
            }
            level = std::move(next);
        }
    };
    // The materialised instance / explicit specialization behind a
    // TemplateId receiver — `complex<double>` is registered under its
    // canonical name in the primary's owning scope. Needed twice: as
    // a fallback member-lookup root here, and as the outer instance
    // `materialise_pick_with_outer` binds the winner into below.
    const Declaration* tid_inst = class_d == concrete_receiver
        && class_d->is_specialization ? class_d : nullptr;
    // #805 — the same instance, found through the active_registry instead of
    // the owning scope. See the note at its assignment below.
    const Declaration* registry_inst = nullptr;
    if (!tid_inst && probe->kind == NodeKind::TemplateId
        && !probe->children.empty()
        && probe->children[0]
        && class_d->owning_scope) {
        std::string canon;
        if (spell_tid_canonical(*probe, canon, st.target_info())) {
            if (const auto* bucket =
                    class_d->owning_scope->find_direct(canon)) {
                for (Declaration* inst : *bucket) {
                    if (inst && inst->introduced_scope) {
                        tid_inst = inst;
                        break;
                    }
                }
            }
            // #805 — the scope-bucket probe above misses whenever the
            // receiver is spelled QUALIFIED (`std::map<int,int>`): the
            // canonical spelling then carries the `std::` prefix while
            // the active_registry entry is keyed on the bare template name.
            // Ask the active_registry directly, with the same bare-name retry
            // `resolve_member_call` uses for its CB-106 instance-scope
            // swap. Kept in a SEPARATE variable so every pre-existing
            // `tid_inst` consumer (the CB-107 empty-member_fns rescue,
            // the outer binding for `materialise_pick_with_outer`) sees
            // exactly what it saw before; only the #805 retry below
            // reads it, and only that retry may promote it.
            if (!tid_inst && active_registry) {
                const Instance* inst = active_registry->find(canon);
                if (!inst
                    && probe->children[0]->kind == NodeKind::QualifiedName
                    && !probe->children[0]->children.empty()
                    && probe->children[0]->children.back()) {
                    Node bare;
                    bare.kind = NodeKind::TemplateId;
                    auto leaf = std::make_unique<Node>();
                    leaf->kind = NodeKind::NameRef;
                    leaf->text = probe->children[0]->children.back()->text;
                    bare.children.push_back(std::move(leaf));
                    if (probe->children.size() >= 2 && probe->children[1]) {
                        bare.children.push_back(deep_copy(*probe->children[1]));
                    }
                    std::string bare_canon;
                    if (spell_tid_canonical(bare, bare_canon, st.target_info())) {
                        inst = active_registry->find(bare_canon);
                    }
                }
                if (inst && inst->decl && inst->decl->introduced_scope) {
                    registry_inst = inst->decl;
                }
            }
        }
    }
    // w31 — a receiver `Tmpl<args>` that an explicit / partial
    // specialisation matches is an object of THAT class, not of the
    // primary: the walk above landed on the primary's head, whose
    // members belong to a different class ([temp.spec.partial.general]/7).
    // `v[1] = true` on `vector<bool>` pinned the primary's `T&
    // operator[]`, so the `=` read a `bool&` LHS and stayed a builtin
    // assignment onto the `reference` proxy the instance really returns
    // (a trap). Root the search at the materialised instance when there
    // is one (its members carry the substituted types), else at the
    // specialisation's own pattern.
    if (probe->kind == NodeKind::TemplateId) {
        if (const Declaration* spec =
                specialization_for_template_id(st, *class_d, *probe)) {
            const Declaration* inst = tid_inst ? tid_inst : registry_inst;
            class_d = inst ? inst : spec;
            if (inst) tid_inst = inst;
        }
    }
    std::vector<const Declaration*> member_fns;
    collect_member_fns(class_d, member_fns);
    // The lookup path above names the PRIMARY template, but a
    // user-written specialization (`template<> class complex<double>`)
    // declares its members on itself: the primary walk comes back
    // empty and member-operator dispatch bails out, leaving the
    // IR-layer picker to choose. That picker can rank CONCRETE member
    // overloads, but it cannot instantiate a member TEMPLATE — for
    // `complex<double> += complex<float>` it took the scalar
    // `operator+=(double)` and the compound assignment silently did
    // nothing. So retry from the materialised instance, and keep the
    // rescued set only when it actually contains a member template:
    // a concrete-only set is exactly what the IR layer already
    // handles, and re-ranking it here would change long-settled
    // picks (shared_ptr's copy-/move-assign pair among them).
    // CB-107 / #108.
    if (member_fns.empty() && tid_inst && tid_inst != class_d) {
        std::vector<const Declaration*> from_inst;
        collect_member_fns(tid_inst, from_inst);
        for (const Declaration* d : from_inst) {
            if (d->is_template) { member_fns = std::move(from_inst); break; }
        }
    }
    if (member_fns.empty()) return nullptr;
    std::vector<const Node*> explicit_args(args.begin() + 1, args.end());
    // CB-198 — pass concrete + template member-operators to
    // `pick_best` together so per-arg conversion-rank decides.
    // The previous two-tier approach (concrete-only first; templates
    // only when no concrete exists) silently picked the copy-assign
    // `operator=(const T&)` over a `template<class U> operator=(U)`
    // even when the U-template was an exact match and the copy
    // required a user-defined-conversion sequence on the RHS
    // (`any = 2.5` going through `2.5 → any(double) → const any&`
    // instead of `template<U=double> operator=(double)`). `pick_best`
    // already prefers concrete over template at equal rank — so the
    // historical anchor case (`any = static_cast<any&&>(x)` picking
    // move-assign over a templated forwarding overload) still wins
    // through the tier partition.
    ObjectArg object;
    const bool object_known = expression_object_arg(*args[0], scope, object, &st);
    PickProbe member_probe;
    PickResult pick = pick_best(member_fns, explicit_args, st, scope, nullptr,
                                active_registry, &member_probe, object_known ? &object : nullptr,
                                outcome != nullptr);
    // When the full object cv/category is unknown, retain the older
    // type-only const tie-break. A known object was ranked above by
    // the same implicit-object rule as ordinary member calls (#2260).
    if (!object_known && !pick.concrete && !pick.template_decl
        && member_fns.size() > 1) {
        std::vector<const Declaration*> matched, fallback;
        for (const Declaration* d : member_fns) {
            if (d->is_const_method == lhs_is_const) matched.push_back(d);
            else if (d->is_const_method && !lhs_is_const) fallback.push_back(d);
        }
        const std::vector<const Declaration*>& narrowed =
            !matched.empty() ? matched : fallback;
        if (!narrowed.empty() && narrowed.size() < member_fns.size()) {
            pick = pick_best(narrowed, explicit_args, st, scope, nullptr, active_registry);
        }
    }
    // #805 — the walk above starts at the PRIMARY template, so a member
    // operator whose parameter type is the class template's own parameter
    // (`template<class K> struct Map { T& operator[](K); }` — exactly
    // `std::map::operator[]`) is scored with that parameter still
    // dependent: `conversion_rank(int, K)` is incompatible, `pick_best`
    // returns nothing, and the subscript never gets pinned. The enclosing
    // expression then can't type its operand either, so an outer
    // `o << m[k]` degrades to the BUILT-IN `<<` and silently vanishes.
    // `resolve_member_call` already handles this by re-rooting the member
    // search at the materialised instance (CB-106), whose members carry
    // substituted (`int`) parameter types. Do the same here, but ONLY on
    // the path where the primary produced no candidate at all: a set the
    // picker could rank stays ranked by it, so no settled pick moves.
    //
    // w59-r2 (#1515) — and on EVERY path when the receiver is a
    // class-template instance: the primary scores a member whose
    // parameter is spelled in the class's own parameters (`S<C>::
    // operator<<(Buf<C>*)`) against a DEPENDENT type — incompatible —
    // so a viable but worse member (`operator<<(const void*)`) won
    // alone: `os << in.rdbuf()` printed the buffer's ADDRESS
    // ([over.match.funcs]/1: the candidates are the members of the
    // receiver's class, i.e. of the specialization). One rule: rank
    // the instance's members, whose parameter types are substituted;
    // the primary's pick stands only when the instance ranks nothing.
    const Declaration* retry_root = tid_inst ? tid_inst : registry_inst;
    if (retry_root && retry_root != class_d) {
        std::vector<const Declaration*> from_inst;
        collect_member_fns(retry_root, from_inst);
        if (!from_inst.empty()) {
            PickProbe instance_probe;
            PickResult inst_pick =
                pick_best(from_inst, explicit_args, st, scope, nullptr, active_registry,
                          &instance_probe, object_known ? &object : nullptr,
                          outcome != nullptr);
            member_probe = std::move(instance_probe);
            // A concrete instance's proven ambiguity cannot fall back to
            // a primary whose dependent bases collapsed to one candidate.
            if (member_probe.ambiguous && !member_probe.undecided) {
                pick = PickResult{};
                tid_inst = retry_root;
            }
            if (!object_known && !inst_pick.concrete && !inst_pick.template_decl
                && from_inst.size() > 1) {
                // Same const/non-const tie-break as above — the
                // instance carries the `operator[]` PAIR too.
                std::vector<const Declaration*> matched, fallback;
                for (const Declaration* d : from_inst) {
                    if (d->is_const_method == lhs_is_const) matched.push_back(d);
                    else if (d->is_const_method && !lhs_is_const)
                        fallback.push_back(d);
                }
                const std::vector<const Declaration*>& narrowed =
                    !matched.empty() ? matched : fallback;
                if (!narrowed.empty() && narrowed.size() < from_inst.size()) {
                    inst_pick = pick_best(narrowed, explicit_args, st, scope, nullptr, active_registry);
                }
            }
            const bool primary_ranked = pick.concrete || pick.template_decl;
            if (primary_ranked) {
                // w59-r2 — the primary DID rank a winner: keep pinning a
                // PRIMARY declaration (every downstream consumer —
                // `auto` deduction from its return type, the IR binder's
                // clone-by-position mapping — reads that pin), but the
                // one whose instance CLONE won with substituted types.
                // The clone keeps its declaration's source position.
                //
                // #2127 — and the INSTANCE's verdict decides, whichever
                // kind the primary's was: a member TEMPLATE the
                // instance ranks best is materialised from the
                // instance's clone with the instance as its outer — the
                // pick `resolve_member_call` makes from the same class
                // scope (CB-106). Kept from the primary, its body still
                // named the class's own parameters (`Types...` of
                // `template<class... Types> struct V`), and its
                // requires-clause was judged with them unbound (#1909:
                // `requires (same<T, Types>::value || ...)` read as
                // satisfied, so `x = short(5)` took the constrained
                // template over the copy assignment). A concrete
                // instance winner keeps the primary pin by position, as
                // before — now also when the primary had ranked a
                // template.
                // #2133 — except a winner that is a member of a BASE
                // instance (`using Bs<T>::operator[];` in the receiver,
                // or in a base of it: `TD2<T> : TD<T>` declaring
                // nothing): the winner is no member of the receiver's
                // class scope. A primary
                // pin of a BASE member has no clone in the receiver's
                // class to map to, and the IR's name-only fallback
                // (lower_subscript_expr / find_method) then finds the
                // receiver's own same-name operator, which hides the
                // base's by name: `d[1]` called `operator[](double)`.
                // Pin the base instance's member itself — it is
                // concrete and lowered, as for a non-template receiver
                // (`struct E : Bs<int> { using Bs<int>::operator[]; }`).
                const Scope* recv_cs = class_scope_of(retry_root);
                const bool via_using =
                    inst_pick.concrete && recv_cs
                    && inst_pick.concrete->owning_scope != recv_cs
                    && inst_pick.concrete->owning_scope
                    && inst_pick.concrete->owning_scope->kind
                           == ScopeKind::Class
                    && !scope_pred::is_template_params(
                           inst_pick.concrete->owning_scope->parent);
                if (via_using) {
                    pick = std::move(inst_pick);
                    tid_inst = retry_root;
                } else if (inst_pick.concrete
                           && inst_pick.concrete->ast_node) {
                    const SourceLocation& il =
                        inst_pick.concrete->ast_node->start_loc;
                    const Declaration* by_pos = nullptr;
                    for (const Declaration* d : member_fns) {
                        if (d->is_template || !d->ast_node) continue;
                        const SourceLocation& dl = d->ast_node->start_loc;
                        if (dl.offset == il.offset && dl.line == il.line
                            && dl.column == il.column) {
                            by_pos = d;
                            break;
                        }
                    }
                    if (by_pos) {
                        PickResult chosen;
                        chosen.concrete = by_pos;
                        pick = std::move(chosen);
                    } else if (!pick.concrete) {
                        pick = std::move(inst_pick);
                        tid_inst = retry_root;
                    }
                } else if (inst_pick.template_decl) {
                    pick = std::move(inst_pick);
                    tid_inst = retry_root;
                }
            } else if (inst_pick.concrete || inst_pick.template_decl) {
                pick = std::move(inst_pick);
                // The winner came out of the instance, so the outer
                // binding below has to name that instance too.
                tid_inst = retry_root;
            }
        }
    }
    if (outcome) *outcome = std::move(member_probe);
    if (selected) *selected = pick.concrete ? pick.concrete : pick.template_decl;
    if (pick.concrete) return pick.concrete;
    if (registry && diagnostics) {
        // For a templated member belonging to a class template (e.g.
        // `template<class T> struct C { template<class X> C&
        // operator+=(const C<X>&); }`), the substituted method body
        // references the OUTER class's params (T) — pass the
        // canonical class-instance Declaration so
        // `instantiate_on_demand` wires the inner template into the
        // right `C<int>` instance scope. CB-107.
        const Declaration* outer_inst = tid_inst;
        if (outer_inst) {
            return materialise_pick_with_outer(pick, outer_inst, st,
                                                  *registry, *diagnostics);
        }
        return materialise_pick(pick, st, *registry, *diagnostics);
    }
    return nullptr;
}

// [over.match.oper]/3 assembles the member and the non-member
// operator candidates into ONE set and lets [over.match.best] decide;
// `resolve_operator` instead pins the member candidate the moment
// `try_member_operator` finds one, so a member reachable only through
// a conversion beat an exact-match free operator (#339).
//
// Merging the two sets outright means teaching `pick_best` about the
// implicit object parameter, so this is the narrow form of the rule:
// the member pick stands unless a free/ADL candidate is a *better
// function* for the explicit arguments. The member's implicit object
// argument is scored optimistically (kRankExact — the best any
// candidate can do), so the free operator must bind the receiver
// through its first parameter with no more than a cv/reference
// adjustment of its own AND beat the member on some explicit argument
// without losing on any. Every shape where the two tie still resolves
// to the member, as before.
//
// Deliberately conservative in two more places: unary operators (no
// explicit argument to differ on) and template members keep the member
// pick. A free operator TEMPLATE competes since #1515.
// H6 r4 — the RECEIVER slot of the merged candidate set, compared by
// rank like every other argument slot ([over.match.oper]/3,
// [over.match.funcs]/5, [over.ics.rank]/4.4) instead of by "does the
// free parameter name the member's own class". The member's implicit
// object parameter binds the receiver exactly when the receiver's class
// IS the member's class (or an instance of its template), and through a
// derived-to-base conversion when the member is INHERITED. The free
// operator's first parameter is not worse there when
//   * it is no worse than a cv / reference adjustment, or
//   * the member is inherited and the free parameter is a derived-to-
//     base binding too, to a class that is NOT a proper base of the
//     member's class: two conversions to unrelated bases (`struct D :
//     B, Other`), or to the same class, are indistinguishable; only a
//     conversion to a base of the member's class is worse (/4.4.2).
// `Unknown` when the receiver's or the free parameter's class cannot be
// read (the caller then keeps the member unless the member won only
// through an enum promotion, which then stays loud). The free
// parameter's class is read through the WHOLE alias chain (the one
// alias peel, `peel_type_alias_chain`, qualified names included).
enum class ReceiverSlot { NotWorse, Worse, Unknown };

static ReceiverSlot free_receiver_slot(
        const Declaration& member, const Node* p0, const Node& recv,
        int free_rank0, SymbolTable& st, const Scope* scope,
        int* reach = nullptr) {
    if (reach) *reach = -1;
    if (free_rank0 != kRankIncompat && free_rank0 <= kRankCvAdjust) {
        return ReceiverSlot::NotWorse;
    }
    const Declaration* mcls =
        member.owning_scope && member.owning_scope->kind == ScopeKind::Class
            ? member.owning_scope->owning_decl
            : nullptr;
    if (!mcls || !p0) return ReceiverSlot::Unknown;
    auto peel = [](const Node* n) {
        while (n && (n->kind == NodeKind::ReferenceType
                     || n->kind == NodeKind::QualifiedType)
               && !n->children.empty() && n->children[0]) {
            n = n->children[0].get();
        }
        return n;
    };
    // The class (template) a type node names, through its whole alias
    // chain: a TemplateId's primary, or a class name's own declaration.
    auto class_of = [&](const Node* t) -> const Declaration* {
        for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
            t = peel(t);
            if (!t) return nullptr;
            if (t->kind == NodeKind::TemplateId && !t->children.empty()
                && t->children[0]) {
                return class_template_primary(*t->children[0]);
            }
            if (t->kind != NodeKind::NameRef
                && t->kind != NodeKind::QualifiedName) {
                return nullptr;
            }
            const Node* u = peel_type_alias_chain(t, st, scope, nullptr);
            if (u && u != t) { t = u; continue; }
            const Node* leaf = t;
            if (t->kind == NodeKind::QualifiedName && !t->children.empty()) {
                leaf = t->children.back().get();
            }
            const Declaration* d = leaf ? leaf->resolved_decl : nullptr;
            if (!d) d = t->resolved_decl;
            if (!d || d->kind != DeclKind::Type || !d->ast_node) return nullptr;
            // Still an alias the peel could not follow: undecided.
            if (ast_helpers::alias_target_of(*d->ast_node)) return nullptr;
            return d;
        }
        return nullptr;
    };
    // `inst` is `tmpl` itself or one of its INSTANCES — filed in the
    // primary's owning scope under its key `[ns::]Name<args>` (the
    // bucket `try_member_operator`'s `tid_inst` probe reads).
    auto same_class_or_instance = [](const Declaration* inst,
                                     const Declaration* tmpl) {
        if (!inst || !tmpl) return false;
        if (inst == tmpl) return true;
        if (!tmpl->template_decl_node || inst->template_decl_node
            || inst->owning_scope != tmpl->owning_scope) {
            return false;
        }
        std::string_view n = inst->name;
        const std::size_t lt = n.find('<');
        if (lt == std::string_view::npos) return false;
        n = n.substr(0, lt);
        const std::size_t colons = n.rfind("::");
        if (colons != std::string_view::npos) n = n.substr(colons + 2);
        return n == tmpl->name;
    };
    NodePtr rt = infer_type(recv, st, scope);
    if (!rt) return ReceiverSlot::Unknown;
    // The receiver's own class: its instance through the one type ->
    // class resolver (alias pins, instance keys), else what its
    // peeled spelling names.
    const Declaration* rcls = nullptr;
    if (const Node* rp = peel(rt.get())) {
        rcls = class_decl_for_type(*rp, st, scope, nullptr);
        if (!rcls) rcls = class_of(rp);
    }
    if (!rcls) return ReceiverSlot::Unknown;
    if (reach) {
        // Probe mode (the undecided-enum check of `better_free_operator`):
        // can the receiver's class provably (not) bind the free first
        // parameter's class — itself or one of its transitive bases?
        const Declaration* fcls = class_of(p0);
        if (!fcls) return ReceiverSlot::Unknown;
        std::vector<const Declaration*> stack{rcls};
        std::unordered_set<const Declaration*> seen;
        while (!stack.empty()) {
            const Declaration* b = stack.back();
            stack.pop_back();
            if (!b || !seen.insert(b).second) continue;
            if (b == fcls || same_class_or_instance(b, fcls)
                || same_class_or_instance(fcls, b)) {
                *reach = 1;
                return ReceiverSlot::Unknown;
            }
            for (const Declaration* bb : b->bases) stack.push_back(bb);
        }
        *reach = 0;
        return ReceiverSlot::Unknown;
    }
    // The member's own class: its implicit object binds exactly, and a
    // free parameter needing more than a cv adjustment is worse.
    if (rcls == mcls || same_class_or_instance(mcls, rcls)
        || same_class_or_instance(rcls, mcls)) {
        return ReceiverSlot::Worse;
    }
    // Inherited member: the free parameter must be a derived-to-base
    // binding itself (never a user-defined conversion).
    if (free_rank0 == kRankIncompat || free_rank0 >= kRankUserConversion
        || free_rank0 < kRankConversion) {
        return ReceiverSlot::Worse;
    }
    const Declaration* fcls = class_of(p0);
    if (!fcls) return ReceiverSlot::Unknown;
    if (same_class_or_instance(mcls, fcls) || same_class_or_instance(fcls, mcls)) {
        return ReceiverSlot::NotWorse;
    }
    // A proper base of the member's class is a worse conversion target
    // ([over.ics.rank]/4.4.2) — read on the concrete member class.
    if (is_derived_from(mcls, fcls)) return ReceiverSlot::Worse;
    return ReceiverSlot::NotWorse;
}

static const Declaration* better_free_operator_ranked(
        SymbolTable& st, const Declaration& member,
        const std::vector<const Node*>& args, const Scope* scope,
        std::string_view name, InstanceRegistry& registry,
        Diagnostics& diagnostics) {
    if (args.size() < 2) return nullptr;
    if (member.is_template) return nullptr;

    // The member ranks only the explicit arguments; args[0] is the
    // receiver, which it takes as its implicit object parameter.
    std::vector<const Node*> explicit_args(args.begin() + 1, args.end());
    std::vector<int> member_ranks;
    if (rank_args_vec(member, explicit_args, st, scope, &member_ranks)
            == kRankIncompat) {
        return nullptr;
    }
    if (member_ranks.size() != explicit_args.size()) return nullptr;

    // Same candidate assembly as the free-operator path below:
    // ordinary lookup minus class members, plus ADL (which is what
    // brings hidden friends back in).
    LookupRequest req;
    req.path = {name};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    auto functions = filter_functions(res);
    functions.erase(
        std::remove_if(functions.begin(), functions.end(),
            [](const Declaration* d) {
                return d && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class;
            }),
        functions.end());
    if (adl_allowed(res)) {
        auto assoc = associated_entities(args, st, scope, &registry);
        auto adl = adl_lookup_functions(name, assoc.namespaces, assoc.classes);
        if (!adl.empty()) {
            functions = dedupe_by_ast_node(functions, adl);
            drop_forward_redeclarations(functions);
        }
    }
    if (functions.empty()) return nullptr;

    PickResult pick = pick_best(functions, args, st, scope, nullptr, &registry);
    std::vector<int> free_ranks;
    if (pick.concrete) {
        if (rank_args_vec(*pick.concrete, args, st, scope, &free_ranks)
                == kRankIncompat) {
            return nullptr;
        }
    } else if (pick.template_decl) {
        // #1515 — a free operator TEMPLATE is a candidate like any
        // other ([over.match.oper]/3): its specialisation is ranked by
        // the same per-argument sequences, with the arguments it
        // deduced. `os << "hi"` on a `basic_ostream` must pick the
        // exact-match `operator<<(basic_ostream<char, Tr>&, const
        // char*)` over the member `operator<<(const void*)`, and
        // `os << 'c'` the `char` template over the member
        // `operator<<(int)` — [over.match.best]/2.5 prefers the
        // non-template only when neither sequence is better, which is
        // the `strictly_better` test below.
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> storage;
        if (rank_template_candidate(*pick.template_decl, args, st, scope,
                                    nullptr, mapping, pack_mapping, storage,
                                    &free_ranks) == kRankIncompat) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    if (free_ranks.size() != args.size()) return nullptr;
    // [over.match.viable]/4 + [dcl.init.ref]/5.4 — an rvalue reference
    // parameter does not bind an lvalue receiver. The rankers charge
    // that pair a penalty rather than refusing it (#1943), so without
    // this check the [ostream.rvalue] inserter
    // `operator<<(basic_ostream<C, T>&&, const U&)` "beat" the member
    // manipulator inserter for `std::cout << std::boolalpha` (its
    // `const U&` binds the function exactly, the member needs a
    // function-to-pointer conversion) and recursed forever. A
    // forwarding reference, and a parameter that COLLAPSES to an
    // lvalue reference (deduction's `reference_param_kind`,
    // w59-r3) is not refused.
    const Node* p0 = nullptr;
    {
        const Node* fn_ast = nullptr;
        if (pick.concrete) {
            fn_ast = pick.concrete->ast_node;
        } else if (pick.template_decl->template_decl_node) {
            fn_ast = template_wrapped_decl(*pick.template_decl->template_decl_node);
        }
        if (fn_ast && fn_ast->children.size() >= 3 && fn_ast->children[2]
            && fn_ast->children[2]->kind == NodeKind::ParamList) {
            for (const auto& pd : fn_ast->children[2]->children) {
                if (pd && pd->kind == NodeKind::ParamDecl) {
                    if (!pd->children.empty()) p0 = pd->children[0].get();
                    break;
                }
            }
        }
        if (p0
            && reference_param_kind(
                   pick.concrete ? nullptr
                                 : pick.template_decl->template_decl_node,
                   *p0) == ReferenceParamKind::RValue
            && args[0] && value_category::is_lvalue_expr_shape(*args[0])) {
            return nullptr;
        }
    }
    // Receiver slot: anything beyond a cv/reference adjustment means
    // the free candidate is (at best) no better than the member there,
    // and the member's own object-argument sequence is unknown to us —
    // except for an INHERITED member (w59-r2, [over.match.funcs]/5):
    // when the receiver's class is not the member's class, the
    // member's implicit object parameter binds it through a
    // derived-to-base conversion too, and when the free operator's
    // first parameter names that SAME class (template), the two
    // receiver sequences are the same conversion — indistinguishable
    // ([over.ics.rank]/4.4 orders only conversions to DIFFERENT
    // bases). `ostringstream os; os << "x"` then picks the exact-match
    // `operator<<(basic_ostream<char, Tr>&, const char*)` over the
    // inherited member `operator<<(const void*)`, as it does through a
    // `basic_ostream&`.
    const ReceiverSlot slot = free_receiver_slot(
        member, p0, *args[0], free_ranks[0], st, scope);
    if (slot == ReceiverSlot::Worse) return nullptr;
    if (slot == ReceiverSlot::Unknown) return nullptr;
    bool strictly_better = false;
    for (std::size_t i = 1; i < free_ranks.size(); ++i) {
        if (free_ranks[i] > member_ranks[i - 1]) return nullptr;
        if (free_ranks[i] < member_ranks[i - 1]) strictly_better = true;
    }
    if (!strictly_better) return nullptr;
    if (pick.concrete) return pick.concrete;
    const Declaration* instance = materialise_pick(pick, st, registry, diagnostics);
    operand_type_memo_invalidate();
    return instance;
}

// H6 r4 — the member pick stands when no free operator is proven the
// better function — EXCEPT when the member is viable only through an
// UNSCOPED-ENUM argument's promotion / conversion (ranked since H6; the
// prefix found such a member non-viable) while a free / ADL operator
// takes that very ENUMERATION at the same position: that free candidate
// is the user's inserter for the enum (`operator<<(std::ostream&,
// Color)`), and when the receiver slot could not be proven not worse
// (an alias spelling the ranker cannot see through, an unreadable
// class) a silent member pick would print the number. `*undecided` then
// asks the caller to leave the operator unresolved — loud, as before.
const Declaration* better_free_operator(SymbolTable& st,
                                         const Declaration& member,
                                         const std::vector<const Node*>& args,
                                         const Scope* scope,
                                         std::string_view name,
                                         InstanceRegistry& registry,
                                         Diagnostics& diagnostics,
                                         bool* undecided = nullptr) {
    const Declaration* r = better_free_operator_ranked(
        st, member, args, scope, name, registry, diagnostics);
    if (r || !undecided || args.size() < 2 || member.is_template) return r;
    std::vector<const Node*> explicit_args(args.begin() + 1, args.end());
    std::vector<int> member_ranks;
    if (rank_args_vec(member, explicit_args, st, scope, &member_ranks)
            == kRankIncompat
        || member_ranks.size() != explicit_args.size()) {
        return nullptr;
    }
    std::vector<std::pair<std::size_t, const Node*>> enum_slots;
    for (std::size_t i = 0; i < explicit_args.size(); ++i) {
        if (!explicit_args[i] || member_ranks[i] < kRankPromotion) continue;
        NodePtr hold;
        const Node* t = infer_type_memo(*explicit_args[i], st, scope,
                                        &registry, hold);
        const Declaration* ed =
            t ? enum_decl_of_type_node(t, true, st, scope) : nullptr;
        if (ed && ed->ast_node
            && ed->ast_node->keyword_id != KeywordId::Class
            && ed->ast_node->keyword_id != KeywordId::Struct) {
            enum_slots.emplace_back(i + 1, ed->ast_node);
        }
        operand_type_memo_invalidate();
    }
    if (enum_slots.empty()) return nullptr;
    LookupRequest req;
    req.path = {name};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    auto functions = filter_functions(res);
    if (adl_allowed(res)) {
        auto assoc = associated_entities(args, st, scope, &registry);
        auto adl = adl_lookup_functions(name, assoc.namespaces, assoc.classes);
        if (!adl.empty()) functions = dedupe_by_ast_node(functions, adl);
    }
    for (const Declaration* f : functions) {
        if (!f || !f->ast_node || f->is_template) continue;
        if (f->owning_scope && f->owning_scope->kind == ScopeKind::Class) {
            continue;
        }
        const Node& fd = *f->ast_node;
        if (fd.children.size() < 3 || !fd.children[2]
            || fd.children[2]->kind != NodeKind::ParamList) {
            continue;
        }
        std::vector<const Node*> ptypes;
        for (const auto& pd : fd.children[2]->children) {
            if (pd && pd->kind == NodeKind::ParamDecl && !pd->children.empty()) {
                ptypes.push_back(pd->children[0].get());
            }
        }
        if (ptypes.size() != args.size()) continue;
        // A free operator whose first parameter provably names a class the
        // receiver is not (nor derives from) is no candidate at all.
        int reach = -1;
        (void)free_receiver_slot(member, ptypes[0], *args[0], kRankIncompat,
                                 st, scope, &reach);
        if (reach == 0) continue;
        for (const auto& [pos, en] : enum_slots) {
            const Declaration* pe = enum_decl_of_type_node(
                ptypes[pos], true, st,
                f->owning_scope ? f->owning_scope : scope);
            if (pe && pe->ast_node == en) {
                *undecided = true;
                return nullptr;
            }
        }
    }
    return nullptr;
}

// Resolve an operator-shaped node (BinaryOp / UnaryOp /
// PostfixUnaryOp / SubscriptExpr) by looking up the corresponding
// `operator<X>` function and picking the best overload. Considers
// both free `operator<X>(L, R)` and member `L::operator<X>(R)`
// declarations; the member form is preferred when both yield a
// viable unique candidate (matching the C++ convention that
// member operators "own" the receiver type) unless the free one is a
// better function for the explicit arguments (#339).
void resolve_operator(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& op_node, Scope* scope,
                       const std::vector<const Node*>& args,
                       std::string_view name) {
    if (name.empty()) return;
    op_node.operator_proven_ambiguous = false;
    op_node.call_proven_unviable = false;
    // time7 — one memo of the operands' types for this site; every step
    // below that can instantiate or pin (`try_member_operator`,
    // `pick_best`, `materialise_pick`) is followed by an invalidation.
    OperandTypeMemoScope operand_memo(op_node);

    // refbind S2 — [over.match.oper]/3: the candidate set of `x == y`
    // is the member, non-member and built-in candidates of `x == y`
    // TOGETHER with the reversed rewritten candidates `y == x`, ranked
    // in ONE comparison ([over.match.best]/2.1), and only an
    // INDISTINGUISHABLE pair falls to the /2.8 tie-break that prefers
    // the non-rewritten candidate. #404's "an in-order candidate beats
    // any reversed one" took the in-order pick whatever its conversions
    // cost, so `d == x` with `bool operator==(const B&, const P&)` (D →
    // B a derived-to-base conversion) beat the reversed member
    // `x.operator==(const D&)` (two exact matches). The reversed set is
    // read only for `==` with a class-typed RIGHT operand (the #404
    // gate `try_rewritten` keeps) and only when the in-order winner is
    // not already an exact match on both operands.
    const bool eq_reversible = ((op_node.punct_id == PunctuatorId::Equal && name == "operator==")
        || (op_node.punct_id == PunctuatorId::Spaceship && name == "operator<=>"))
        && args.size() == 2 && args[0] && args[1]
        && operand_is_class_typed(*args[1], st, scope, &registry);
    const Declaration* member_in_order = nullptr;
    bool member_in_order_is_free = false;
    PickProbe member_probe;
    const Declaration* m = try_member_operator(st, args, scope, name,
                                               &registry, &diagnostics, &member_probe);
    operand_type_memo_invalidate();
    // refbind S4 — a class assignment with no viable `operator=`.
    if (!m && name == "operator=" && op_node.punct_id == PunctuatorId::Assign) {
        note_unviable_assignment(op_node, args, st, scope, &registry);
        operand_type_memo_invalidate();
    }
    if (m) {
        bool undecided = false;
        const Declaration* freer =
            better_free_operator(st, *m, args, scope, name, registry,
                                 diagnostics, &undecided);
        // H6 r4 — see `free_receiver_slot`: an undecidable receiver slot
        // where the member is viable only through an enum promotion is
        // left unresolved (the built-in-on-a-class Placeholder, loud).
        if (undecided) return;
        // refbind S2 — an in-order `==` competes with its REVERSED
        // rewritten candidates ([over.match.oper]/3.4.4): decided below,
        // once the rewrite machinery exists.
        if (!eq_reversible) {
            op_node.resolved_decl = freer ? freer : m;
            op_node.is_reversed_operands = false;
            return;
        }
        member_in_order = freer ? freer : m;
        member_in_order_is_free = freer != nullptr;
    }

    LookupRequest req;
    req.path = {name};
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    // c2-r2 — [basic.lookup.unqual]/1 + [basic.scope.pdecl]: the
    // unqualified half of an operator's candidate set is looked up AT
    // the operator, the same ONE rule a call's callee uses (#1601 r2
    // `lookup_visible_at` + #682 `drop_declarations_after`, below after
    // the ADL merge). The set is kept RAW until then — the forward-
    // redeclaration collapse would discard the early declaration a
    // later definition is visible through.
    LookupResult res = lookup_visible_at(st, req, op_node.tu_order);
    auto functions = function_decls_of(res);
    // Drop class-member candidates from the free-operator search.
    // `try_member_operator` above already ran the member-operator
    // path against the LHS's class scope; if it didn't pick a
    // target, no class member should hide a built-in primitive
    // operator on a non-class LHS. CB-71: without this filter,
    // ordinary lookup from inside a method body sees the enclosing
    // class's own `operator++` overloads and pick_best happily
    // picks one for `++int_field` — leading to a recursive call
    // with the field's `int*` shoved into a `Class*` `this` slot
    // and the body's next field access fails on a non-struct
    // value.
    functions.erase(
        std::remove_if(functions.begin(), functions.end(),
            [](const Declaration* d) {
                return d && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class;
            }),
        functions.end());
    // Built-in / primitive-only fallback (CB-45): when neither
    // operand is class-typed (both are BuiltinType / pointer /
    // etc.) the operator should resolve via the language's
    // built-in operator semantics, not via a user-defined free
    // operator overload. ordinary lookup happily surfaces a
    // `template<class T> X operator+(const X&, const X&)` from
    // some unrelated header; pick_best then fails to reject it
    // cleanly when one side's deduction picks up the int through
    // an SFINAE-trapped substitution path, and the call lowering
    // routes `int + int` through the wrong overload. Restrict the
    // free-operator search to candidate sets that include at
    // least one operand whose type is class-shaped — matching the
    // C++ overload-resolution rule that built-in candidates only
    // compete with user-defined operators when at least one
    // operand is of class / enumeration type ([over.match.oper]/3.4).
    {
        bool any_class_operand = false;
        for (const Node* a : args) {
            if (a && operand_is_class_typed(*a, st, scope, &registry)) {
                any_class_operand = true;
                break;
            }
        }
        if (!any_class_operand) {
            functions.clear();
        }
    }

    // ADL for free operators: `a + b` may find `operator+` in the
    // namespace of `a` or `b`. Same merge-and-dedupe approach as the
    // call-site path, including hidden-friend ADL via associated
    // classes (`friend bool operator==(X, X) { … }` declared inline
    // inside `X` is reachable here even though ordinary lookup
    // doesn't surface it). Operators are always unqualified at the
    // call site (no `ns::operator+` syntax), so the qualification-
    // suppression check used by resolve_callee doesn't apply here.
    //
    // c2-r2 — the position rule covers the ADL half too: outside a
    // template, ADL runs at the operator, and a declaration made after
    // it is not visible there ([basic.lookup.argdep]/4 looks in the
    // associated namespaces as they are at that point). Inside a
    // template (the primary's body, or an instance's copy walked through
    // `resolve_one_instance_tree`, which carries the DEFINITION's
    // `tu_order` — `g_instance_body_depth`) the ADL half is the point-of-
    // instantiation lookup of [temp.dep.candidate] and is exempt, so a
    // dependent `(t, 7)` still finds an `operator,` declared between the
    // template and its instantiation; the ordinary half is filtered at
    // the definition either way. When NOTHING is visible the operator
    // has no user candidate (`NoneVisible::DropLate`, below): the
    // built-in reading — the comma's, an enum's promoted `+`. A
    // later-only operator used to WIN
    // (`a + 1` on an enum returned the later `operator+`; `(c, 42)` the
    // later `operator,`).
    std::unordered_set<const Node*> poi_exempt;
    if (adl_allowed(res)) {
        auto assoc = associated_entities(args, st, scope, &registry);
        auto adl = adl_lookup_functions(name, assoc.namespaces, assoc.classes);
        if (!adl.empty()) {
            if (g_instance_body_depth > 0 || g_template_body_depth > 0
                || scope_inside_template(scope)) {
                for (const Declaration* d : adl) {
                    if (d && d->ast_node) poi_exempt.insert(d->ast_node);
                }
            }
            functions = dedupe_by_ast_node(functions, adl);
        }
    }
    // "Nothing visible ⇒ no user candidate" needs a built-in reading to
    // fall back on: the comma always has one ([expr.comma]); any other
    // operator has one when no operand is of CLASS type (an enumeration
    // promotes, [over.built]). With a class operand the #682 policy
    // stays (`KeepAll`): cpplet keeps accepting a later-only operator
    // there, as it accepts a later-only callee — std/chrono's
    // `year_month{ym.year() + dy, …}` uses `operator+(year, years)`
    // before its declaration, and turning that into an unresolved
    // operator is a diagnostics change, not this fix.
    bool builtin_reading = name == "operator,";
    if (!builtin_reading) {
        builtin_reading = true;
        for (const Node* a : args) {
            if (a && operand_is_class_typed(*a, st, scope, &registry)
                && !operand_is_enum_typed(*a, st, scope, &registry)) {
                builtin_reading = false;
                break;
            }
        }
    }
    drop_declarations_after(functions, op_node,
                            builtin_reading ? NoneVisible::DropLate
                                            : NoneVisible::KeepAll,
                            poi_exempt.empty() ? nullptr : &poi_exempt);
    // The collapse runs once, over the merged set: ADL can re-add a
    // friend forward-declaration (or any free forward decl), re-tying
    // the picker against the body-bearing definition. CB-167.
    drop_forward_redeclarations(functions);

    // [over.match.oper]/3.2: when no operand is a class, an enum-only
    // nonmember candidate must take the corresponding enumeration (or
    // a reference to it). A converting constructor of an unrelated class
    // does not make that function an eligible operator candidate.
    std::vector<const Declaration*> operand_enums;
    bool enum_only = true;
    for (const Node* arg : args) {
        NodePtr type = arg ? infer_type(*arg, st, scope, &registry) : nullptr;
        const Node* core = type ? list_type_core(type.get(), st, scope, &registry) : nullptr;
        const Declaration* ed = core ? enum_decl_of_type_node(core, true, st, scope) : nullptr;
        operand_enums.push_back(ed);
        if (!core || (core->kind == NodeKind::BuiltinType && core->keyword_id == KeywordId::Auto)
            || (!ed && core->kind != NodeKind::BuiltinType
            && core->kind != NodeKind::PointerType && core->kind != NodeKind::MemberPointerType))
            enum_only = false;
    }
    if (enum_only) {
        const std::size_t before_filter = functions.size();
        functions.erase(std::remove_if(functions.begin(), functions.end(),
            [&](const Declaration* fn) {
                if (!fn || fn->is_template || param_count(*fn) != static_cast<int>(args.size()))
                    return false;
                bool unknown = false;
                for (std::size_t i = 0; i < args.size(); ++i) {
                    const Node* pt = param_type_at(*fn, static_cast<int>(i));
                    pt = pt ? list_type_core(pt, st, fn->owning_scope, &registry) : nullptr;
                    if (!pt) { unknown = true; continue; }
                    const Declaration* ed = enum_decl_of_type_node(pt, true, st, fn->owning_scope);
                    if (ed && ed == operand_enums[i]) return false;
                    if (!ed && pt->kind != NodeKind::BuiltinType
                        && pt->kind != NodeKind::PointerType && pt->kind != NodeKind::MemberPointerType
                        && !class_decl_for_type(*pt, st, fn->owning_scope, &registry)) unknown = true;
                }
                return !unknown;
            }), functions.end());
        if (functions.empty() && before_filter && args.size() == 2
            && operand_enums[0] != operand_enums[1]) {
            bool scoped_enum = false;
            for (const Declaration* ed : operand_enums)
                scoped_enum |= ed && ed->ast_node
                    && (ed->ast_node->keyword_id == KeywordId::Class
                        || ed->ast_node->keyword_id == KeywordId::Struct);
            const auto p = op_node.punct_id;
            const bool comparison = p == PunctuatorId::Equal || p == PunctuatorId::NotEqual
                || p == PunctuatorId::Less || p == PunctuatorId::Greater
                || p == PunctuatorId::LessEqual || p == PunctuatorId::GreaterEqual
                || p == PunctuatorId::Spaceship;
            if (scoped_enum && comparison && unviable_verdict_wanted()
                && !g_template_body_depth && !g_requirement_depth && !g_verdict_mute_depth) {
                record_or_stamp_unviable(op_node, op_node,
                    "no eligible operator for comparison of a scoped enumeration with a different type");
                return;
            }
        }
    }

    // C++20 [over.match.oper]/3.4 — the REWRITTEN candidates of the six
    // equality / relational operators, ranked in ONE place (#2026 r2).
    //
    //   `x != y`  : `!(x == y)` and the reversed `!(y == x)`;
    //   `x == y`  : the reversed `y == x` (the in-order `==` IS the
    //               non-rewritten set above);
    //   `x @ y`   : `(x <=> y) @ 0` and the reversed `0 @ (y <=> x)`
    //               for `<` `>` `<=` `>=`.
    //
    // They are reached when the non-rewritten user set (`functions` /
    // the member form) has no viable candidate — CB-109: an unrelated
    // template that ranked incompat must not suppress the synthesised
    // path. From there every surviving candidate competes in ONE
    // ranking by its per-argument conversion sequences
    // ([over.match.best]/2.1), with the two C++20 tie-breaks:
    //   /2.8 — a NON-rewritten candidate beats a rewritten one: here the
    //          built-in candidates of [over.built] (reached through a
    //          class operand's conversion function, [over.match.oper]/7)
    //          — `struct S { operator int() const; }; struct Q { Q(S); };
    //          strong_ordering operator<=>(int, const Q&);  s < 5` ties
    //          the built-in `int < int` (S → int user-defined, 5 exact)
    //          with the reversed `0 < (5 <=> Q(s))` (5 exact, S → Q
    //          user-defined), and the BUILT-IN wins (w93rv-r / r2);
    //   /2.9 — among rewritten candidates the in-order one beats the
    //          reversed one.
    // Before, a "try in order, then reversed, then fall to the
    // built-in" LADDER took the first viable rewrite whatever the
    // built-in candidate's conversions were.
    //
    // A built-in candidate is modelled one-sidedly: only arithmetic
    // `operator@(L, R)` over promoted arithmetic types ([over.built]
    // /13–/14), and only when EVERY operand's conversion to one of them
    // is provable (a class operand through a non-explicit conversion
    // function); a pointer / member-pointer / enumeration-pair built-in
    // is never assumed, so such a site keeps the rewritten candidate.

    // One rewritten candidate over one operand order: member form first
    // (receiver = `cand_args[0]`), then ordinary lookup + ADL. Nothing
    // is materialised here — only the ranking's winner is (below).
    // The implicit object parameter of member operator `d` against the
    // receiver EXPRESSION `recv` — `object_param_rank`, the rule every
    // member ranker applies — when the receiver's cv and category are
    // known; otherwise (and for a static member) Exact, the historical
    // stand-in. Derived-to-base on the object is not charged.
    auto receiver_object_rank = [&](const Declaration& d,
                                    const Node& recv) -> int {
        ObjectArg obj;
        if (!expression_object_arg(recv, scope, obj, &st)) return kRankExact;
        const int r = object_param_rank(d, obj);
        return r == kNoObjectIcs ? kRankExact : r;
    };
    struct RewriteCand {
        bool found = false;
        const Declaration* member = nullptr;  // materialised already
        PickResult pick;                      // a free candidate
        std::vector<int> ranks;  // per `cand_args` slot; empty = unknown
    };
    auto find_rewrite_candidate =
            [&](std::string_view target,
                const std::vector<const Node*>& cand_args) -> RewriteCand {
        RewriteCand rc;
        const Declaration* mem =
            try_member_operator(st, cand_args, scope, target,
                                &registry, &diagnostics);
        operand_type_memo_invalidate();
        // refbind S2 — a member the receiver cannot bind (a non-const
        // member on a const object, a ref-qualifier against the
        // receiver's category: `object_param_rank`) is no candidate of
        // this order; the non-member candidates are.
        const int mem_obj = mem && !cand_args.empty() && cand_args[0]
            ? receiver_object_rank(*mem, *cand_args[0]) : kRankExact;
        if (mem && mem_obj != kRankIncompat) {
            rc.found = true;
            rc.member = mem;
            if (!mem->is_template && cand_args.size() >= 1) {
                std::vector<const Node*> explicit_args(cand_args.begin() + 1,
                                                       cand_args.end());
                std::vector<int> r;
                if (rank_args_vec(*mem, explicit_args, st, scope, &r)
                        != kRankIncompat
                    && r.size() == explicit_args.size()) {
                    // The implicit object parameter binds the receiver.
                    rc.ranks.push_back(mem_obj);
                    rc.ranks.insert(rc.ranks.end(), r.begin(), r.end());
                }
            }
            operand_type_memo_invalidate();
            return rc;
        }
        LookupRequest t_req;
        t_req.path = {target};
        t_req.from_scope = scope;
        t_req.kind = LookupKind::Ordinary;
        LookupResult t_res = lookup(st, t_req);
        auto t_fns = filter_functions(t_res);
        if (adl_allowed(t_res)) {
            auto assoc = associated_entities(cand_args, st, scope, &registry);
            auto adl = adl_lookup_functions(target, assoc.namespaces,
                                             assoc.classes);
            if (!adl.empty()) {
                t_fns = dedupe_by_ast_node(t_fns, adl);
                drop_forward_redeclarations(t_fns);
            }
        }
        if (t_fns.empty()) return rc;
        rc.pick = pick_best(t_fns, cand_args, st, scope, nullptr, &registry);
        operand_type_memo_invalidate();
        if (rc.pick.concrete) {
            rc.found = true;
            if (rank_args_vec(*rc.pick.concrete, cand_args, st, scope,
                              &rc.ranks) == kRankIncompat) {
                rc.ranks.clear();
            }
        } else if (rc.pick.template_decl) {
            rc.found = true;
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            if (rank_template_candidate(*rc.pick.template_decl, cand_args,
                                        st, scope, nullptr, mapping,
                                        pack_mapping, storage, &rc.ranks)
                    == kRankIncompat) {
                rc.ranks.clear();
            }
        }
        operand_type_memo_invalidate();
        if (rc.ranks.size() != cand_args.size()) rc.ranks.clear();
        return rc;
    };
    auto materialise_rewrite = [&](RewriteCand& rc) -> const Declaration* {
        if (!rc.found) return nullptr;
        if (rc.member) return rc.member;
        const Declaration* d =
            materialise_pick(rc.pick, st, registry, diagnostics);
        operand_type_memo_invalidate();
        return d;
    };
    // [over.match.best]/2.1 over two per-argument rank vectors in the
    // WRITTEN operand order (a lower rank is a better sequence): +1 when
    // `a` is better, -1 when `b` is, 0 when neither (equal or mixed).
    auto compare_ranks = [](const std::vector<int>& a,
                            const std::vector<int>& b) -> int {
        if (a.empty() || a.size() != b.size()) return 0;
        bool a_better = false, b_better = false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (a[i] < b[i]) a_better = true;
            if (b[i] < a[i]) b_better = true;
        }
        if (a_better && !b_better) return 1;
        if (b_better && !a_better) return -1;
        return 0;
    };
    // The best built-in arithmetic candidate's per-operand ranks, in the
    // written order, or empty when one is not provable (see above).
    // `with_enum_family` adds the [over.built]/16 `operator@(T, T)` of an
    // enumeration T — a candidate of the equality / relational operators
    // only; an arithmetic or bitwise operator's built-in candidates are
    // the promoted-arithmetic ones of /13–/14 alone (#2116).
    auto builtin_operand_ranks =
            [&](const std::vector<const RewriteCand*>& user_cands,
                bool with_enum_family)
            -> std::vector<std::vector<int>> {
        // Static-lifetime synthesised types, as `size_t_builtin_node`.
        auto mk = [](KeywordId k, std::uint8_t mods) -> const Node* {
            Node* n = new Node;
            n->kind = NodeKind::BuiltinType;
            n->keyword_id = k;
            n->type_modifiers = mods;
            return n;
        };
        // [over.built]/13: L and R range over the PROMOTED arithmetic
        // types — the targets a scalar operand is ranked against.
        static const std::vector<const Node*> promoted = {
            mk(KeywordId::Int, 0),
            mk(KeywordId::Int, kTypeModUnsigned),
            mk(KeywordId::Int, kTypeModLong),
            mk(KeywordId::Int, kTypeModUnsigned | kTypeModLong),
            mk(KeywordId::Int, kTypeModLongLong),
            mk(KeywordId::Int, kTypeModUnsigned | kTypeModLongLong),
            mk(KeywordId::Float, 0),
            mk(KeywordId::Double, 0),
            mk(KeywordId::Double, kTypeModLong),
        };
        // A class operand reaches them through a conversion function to
        // ANY arithmetic type (a user-defined conversion followed by a
        // promotion / conversion is still user-defined rank), and the
        // conversion-function probe is by the function's target name.
        static const std::vector<const Node*> via_class = {
            mk(KeywordId::Bool, 0),
            mk(KeywordId::Char, 0),
            mk(KeywordId::Char, kTypeModSigned),
            mk(KeywordId::Char, kTypeModUnsigned),
            mk(KeywordId::Short, 0),
            mk(KeywordId::Short, kTypeModUnsigned),
        };
        if (args.size() != 2) return {};
        // [over.built]/16 — `operator@(T, T)` for an enumeration T: an
        // enum operand's own type is a target for BOTH operands (the
        // enum type may be spelled so no promotion to int is provable
        // here; `kind == ObjectLValue` inside the enum's class).
        std::vector<NodePtr> enum_holds;
        std::vector<const Node*> enum_targets;
        for (const Node* a : args) {
            if (!a || !operand_is_enum_typed(*a, st, scope, &registry)) {
                continue;
            }
            NodePtr hold;
            const Node* t = infer_type_memo(*a, st, scope, &registry, hold);
            if (!t) continue;
            if (!hold) {
                enum_holds.push_back(deep_copy(*t));
                t = enum_holds.back().get();
            } else {
                enum_holds.push_back(std::move(hold));
            }
            enum_targets.push_back(t);
        }
        operand_type_memo_invalidate();
        // Per-operand ranks against ONE built-in candidate family: each
        // operand's best conversion to a type of `targets`, or empty when
        // an operand reaches none of them.
        auto rank_family = [&](const std::vector<const Node*>& targets,
                               bool with_via_class) -> std::vector<int> {
            // `with_via_class` marks the promoted-arithmetic family.
            std::vector<int> out;
            for (const Node* a : args) {
                if (!a) return {};
                NodePtr hold;
                const Node* t =
                    infer_type_memo(*a, st, scope, &registry, hold);
                if (!t) return {};
                const bool is_cls =
                    operand_is_class_typed(*a, st, scope, &registry)
                    && !operand_is_enum_typed(*a, st, scope, &registry);
                const refbind::Category cat = arg_category(*a, t, st, scope);
                int best = kRankIncompat;
                auto probe = [&](const std::vector<const Node*>& ts) {
                    for (const Node* p : ts) {
                        const int r = conversion_rank(*t, *p, st, scope, scope,
                                                      /*allow_udc=*/is_cls, cat);
                        if (r == kRankIncompat) continue;
                        if (best == kRankIncompat || r < best) best = r;
                    }
                };
                probe(targets);
                if (is_cls && with_via_class) probe(via_class);
                // #2116 — [conv.prom]/3-/4: an UNSCOPED enumeration
                // operand promotes to an integral type (its promoted
                // underlying type), which is one of the promoted
                // arithmetic targets — so its best conversion into this
                // family is a promotion, whatever spelling the enum's
                // type has here. A scoped enumeration has no implicit
                // conversion at all (/16's `operator@(T, T)` is its only
                // built-in reading).
                if (with_via_class && !is_cls
                    && (best == kRankIncompat || best > kRankPromotion)
                    && operand_is_enum_typed(*a, st, scope, &registry)) {
                    const Declaration* ed =
                        enum_decl_of_type_node(t, true, st, scope);
                    if (ed && ed->ast_node
                        && ed->ast_node->kind == NodeKind::EnumDecl
                        && ed->ast_node->keyword_id != KeywordId::Class
                        && ed->ast_node->keyword_id != KeywordId::Struct) {
                        best = kRankPromotion;
                    }
                }
                operand_type_memo_invalidate();
                if (best == kRankIncompat) return {};
                // A class operand's conversion is user-defined whatever
                // the standard conversion after it ([over.best.ics]/6).
                if (is_cls && best < kRankUserConversion) return {};
                out.push_back(best);
            }
            return out;
        };
        std::vector<std::vector<int>> fams;
        // [over.built]/13-/14: `operator@(L, R)`, L and R promoted
        // arithmetic, chosen independently per operand.
        std::vector<int> arith = rank_family(promoted, true);
        if (!arith.empty()) fams.push_back(std::move(arith));
        // [over.built]/16: `operator@(T, T)`, one enumeration T for BOTH.
        if (!with_enum_family) enum_targets.clear();
        for (const Node* et : enum_targets) {
            // [over.match.oper]/3.3.4: the built-in `operator@(T, T)` is
            // NOT a candidate when a non-member candidate or rewritten
            // non-member candidate that is not a function template
            // specialization has the same parameter-type-list — here a
            // free non-template rewrite target declared `(T, T)` (by
            // value, top-level cv ignored; its reversed synthesis has
            // the same list). A member target, a template, a `const T&`
            // parameter or an unresolvable spelling keeps the built-in.
            const Declaration* ed =
                enum_decl_of_type_node(et, true, st, scope);
            bool same_list = false;
            for (const RewriteCand* rc : user_cands) {
                if (!ed || !rc || !rc->found || rc->member) continue;
                const Declaration* f = rc->pick.concrete;
                if (!f || f->is_template || param_count(*f) != 2) continue;
                if (f->owning_scope
                    && f->owning_scope->kind == ScopeKind::Class) continue;
                const Scope* fs = f->owning_scope ? f->owning_scope : scope;
                const Declaration* p0 = enum_decl_of_type_node(
                    param_type_at(*f, 0), false, st, fs);
                const Declaration* p1 = enum_decl_of_type_node(
                    param_type_at(*f, 1), false, st, fs);
                if (p0 && p1 && p0->ast_node == ed->ast_node
                    && p1->ast_node == ed->ast_node) {
                    same_list = true;
                }
            }
            if (same_list) continue;
            const std::vector<const Node*> one_enum = {et};
            std::vector<int> er = rank_family(one_enum, false);
            if (!er.empty()) fams.push_back(std::move(er));
        }
        return fams;
    };

    // [over.match.oper]/8 — the rewritten `r @ 0` (reversed: `0 @ r`)
    // is itself an operator expression over the spaceship's result `r`.
    // For a comparison-category result it is the category's own free
    // `operator@(C, int)` / `operator@(int, C)` ([cmp.categories]: for
    // `partial_ordering::unordered` every one of them is false). Found
    // HERE, at the producer — ordinary lookup at the operator plus ADL
    // on the category class — and recorded on the node for the lowerer.
    // Null for a scalar result (the built-in `@`) and for a shape this
    // does not model (a member `operator@` on the category).
    auto find_zero_compare = [&](const Declaration& spaceship,
                                 bool rev) -> const Declaration* {
        const Node* ret = spaceship.ast_node
            && (spaceship.ast_node->kind == NodeKind::FuncDef
                || spaceship.ast_node->kind == NodeKind::FuncDecl)
            && !spaceship.ast_node->children.empty()
                ? spaceship.ast_node->children[0].get() : nullptr;
        const Node* declared_return = ret;
        while (ret && (ret->kind == NodeKind::ReferenceType
                       || ret->kind == NodeKind::QualifiedType)) {
            ret = ret->children.empty() ? nullptr : ret->children[0].get();
        }
        if (!ret) return nullptr;
        const Scope* ret_scope = spaceship.owning_scope
            ? spaceship.owning_scope : scope;
        const Declaration* cat =
            class_decl_for_type(*ret, st, ret_scope, &registry);
        if (!cat || !cat->owning_scope) return nullptr;
        const std::string_view zname = op_name_for_punct(op_node.punct_id);
        if (zname.empty()) return nullptr;
        LookupRequest z_req;
        z_req.path = {zname};
        z_req.from_scope = scope;
        z_req.kind = LookupKind::Ordinary;
        auto z_fns = filter_functions(lookup(st, z_req));
        std::vector<Scope*> ns;
        for (Scope* sc = cat->owning_scope; sc; sc = sc->parent) {
            if (sc->kind == ScopeKind::Namespace
                || sc->kind == ScopeKind::Global) {
                ns.push_back(sc);
                break;
            }
        }
        auto adl = adl_lookup_functions(zname, ns, {cat});
        z_fns = dedupe_by_ast_node(z_fns, adl);
        drop_forward_redeclarations(z_fns);
        const std::size_t ci = rev ? 1 : 0;
        const Declaration* found = nullptr;
        std::vector<const Declaration*> direct_candidates;
        for (const Declaration* f : z_fns) {
            if (!f || f->is_template || param_count(*f) != 2) continue;
            if (f->owning_scope && f->owning_scope->kind == ScopeKind::Class
                && !f->ast_node) continue;
            const Node* cp = param_type_at(*f, static_cast<int>(ci));
            const Node* ip = param_type_at(*f, static_cast<int>(1 - ci));
            if (!cp || !ip) continue;
            while (cp && (cp->kind == NodeKind::ReferenceType
                          || cp->kind == NodeKind::QualifiedType)) {
                cp = cp->children.empty() ? nullptr : cp->children[0].get();
            }
            while (ip && ip->kind == NodeKind::QualifiedType) {
                ip = ip->children.empty() ? nullptr : ip->children[0].get();
            }
            if (!cp || !ip || ip->kind != NodeKind::BuiltinType) continue;
            const Scope* fs = f->owning_scope ? f->owning_scope : scope;
            const Declaration* pc = class_decl_for_type(*cp, st, fs, &registry);
            if (pc != cat) continue;
            if (op_node.punct_id == PunctuatorId::Spaceship) {
                direct_candidates.push_back(f);
            } else {
                if (found && found->ast_node != f->ast_node) return nullptr;
                found = f;
            }
        }
        if (op_node.punct_id == PunctuatorId::Spaceship && declared_return) {
            // The synthesized result has the category/cv of the declared
            // return type. Run the common picker; a shape match cannot
            // prove that a prvalue binds R& or an lvalue binds R&&.
            Node result;
            result.kind = NodeKind::CastExpr;
            const Node* type = peel_type_alias_chain(declared_return, st, ret_scope, &registry);
            if (!type) return nullptr;
            result.children.push_back(deep_copy(*type));
            Node* core = result.children[0].get();
            while (core && (core->kind == NodeKind::ReferenceType || core->kind == NodeKind::QualifiedType))
                core = core->children.empty() ? nullptr : core->children[0].get();
            if (core && core->kind == NodeKind::NameRef && !core->resolved_decl)
                core->resolved_decl = cat;
            auto dummy = std::make_unique<Node>();
            dummy->kind = NodeKind::IntegerLit;
            result.children.push_back(std::move(dummy));
            Node zero;
            zero.kind = NodeKind::IntegerLit;
            zero.text = "0";
            const std::vector<const Node*> operands = rev
                ? std::vector<const Node*>{&zero, &result}
                : std::vector<const Node*>{&result, &zero};
            PickProbe probe;
            PickResult pick = pick_best(direct_candidates, operands, st, scope, nullptr, &registry, &probe);
            return pick.concrete && !pick.concrete->is_deleted ? pick.concrete : nullptr;
        }
        return found;
    };

    auto try_rewritten = [&]() -> bool {
        const PunctuatorId p = op_node.punct_id;
        const bool relational = p == PunctuatorId::Less
            || p == PunctuatorId::Greater || p == PunctuatorId::LessEqual
            || p == PunctuatorId::GreaterEqual;
        const bool eq = p == PunctuatorId::Equal;
        const bool ne = p == PunctuatorId::NotEqual;
        const bool spaceship = p == PunctuatorId::Spaceship;
        if (!relational && !eq && !ne && !spaceship) return false;
        if (args.size() != 2) return false;
        const bool l_cls = operand_is_class_typed(*args[0], st, scope, &registry);
        const bool r_cls = operand_is_class_typed(*args[1], st, scope, &registry);
        if (!l_cls && !r_cls) return false;
        const std::string_view target =
            (relational || spaceship) ? std::string_view("operator<=>")
                       : std::string_view("operator==");
        // The in-order rewritten candidate (`==` has none: its in-order
        // candidates are the non-rewritten set). A member form needs a
        // class receiver; `try_member_operator` declines otherwise.
        // The equality rewrites keep their established operand gates:
        // `!(x == y)` in order needs a class-typed LEFT operand (CB-109),
        // the reversed `y == x` a class-typed RIGHT one (#404).
        RewriteCand in_order;
        if (relational || (ne && l_cls)) {
            in_order = find_rewrite_candidate(target, args);
        }
        const std::vector<const Node*> rev_args = {args[1], args[0]};
        RewriteCand reversed;
        if (relational || r_cls) {
            reversed = find_rewrite_candidate(target, rev_args);
        }
        // Ranks of the reversed candidate in the WRITTEN operand order.
        std::vector<int> rev_ranks;
        if (reversed.ranks.size() == 2) {
            rev_ranks = {reversed.ranks[1], reversed.ranks[0]};
        }
        // /2.1 then /2.9 between the two rewritten candidates: the
        // reversed one wins only when STRICTLY better (or alone).
        bool take_reversed = false;
        if (reversed.found && !in_order.found) {
            take_reversed = true;
        } else if (reversed.found && in_order.found
                   && compare_ranks(rev_ranks, in_order.ranks) > 0) {
            take_reversed = true;
        }
        RewriteCand* win = take_reversed ? &reversed
                         : (in_order.found ? &in_order : nullptr);
        RewriteCand* other = take_reversed
            ? (in_order.found ? &in_order : nullptr)
            : (reversed.found ? &reversed : nullptr);
        if (!win) return false;
        // /2.1 then /2.8 against the built-in candidate: the rewritten
        // winner is taken only when it is STRICTLY better.
        // The rewritten winner must be better than EVERY viable built-in
        // candidate family to be the best viable function.
        const std::vector<int>& win_ranks =
            take_reversed ? rev_ranks : win->ranks;
        bool builtin_wins = false;
        if (!win_ranks.empty()) {
            std::vector<const RewriteCand*> user_cands;
            user_cands.push_back(&in_order);
            user_cands.push_back(&reversed);
            const std::vector<std::vector<int>> fams =
                builtin_operand_ranks(user_cands, /*with_enum_family=*/true);
            for (const std::vector<int>& bi : fams) {
                if (compare_ranks(win_ranks, bi) <= 0) builtin_wins = true;
            }
        }
        if (builtin_wins) {
            // The built-in operator: no user candidate on the node.
            op_node.resolved_decl = nullptr;
            op_node.is_rewritten_eq = false;
            op_node.is_rewritten_spaceship = false;
            op_node.is_reversed_operands = false;
            op_node.rewritten_zero_cmp = nullptr;
            return true;
        }
        const Declaration* picked = materialise_rewrite(*win);
        bool reversed_pick = take_reversed;
        if (!picked && other) {
            // The winner could not be materialised: the other order.
            picked = materialise_rewrite(*other);
            reversed_pick = !take_reversed;
        }
        if (!picked) return false;
        const Declaration* zero_compare = (relational || spaceship)
            ? find_zero_compare(*picked, reversed_pick) : nullptr;
        // An actual reversed <=> is 0 <=> (rhs <=> lhs). A class
        // result is handled by its selected zero comparison, whose
        // return type is retained by lowering.
        if (spaceship && (!reversed_pick || !zero_compare)) return false;
        op_node.resolved_decl = picked;
        op_node.is_reversed_operands = reversed_pick;
        if (relational || spaceship) {
            op_node.is_rewritten_spaceship = true;
            op_node.rewritten_zero_cmp = zero_compare;
        }
        // `x != y` (either order) is `!(x == y)` — both marks apply.
        if (ne) op_node.is_rewritten_eq = true;
        return true;
    };

    // #2116 — [over.match.oper]/3 + [over.match.best]/2.1: the IN-ORDER
    // user candidate (the non-rewritten set above) competes with the
    // built-in candidates of [over.built] exactly as a rewritten one
    // does below, and the built-in operator is the best viable function
    // when its conversion sequences are STRICTLY better. Before, only
    // `try_rewritten` asked: an in-order user candidate won whatever it
    // cost — `a.kind == b` over two enumerators of `MP::Kind` picked
    // `operator==(MP, MP::Kind)` through MP's converting constructor (a
    // user-defined conversion against the built-in `Kind == Kind`'s
    // exact match), so that operator's own body `return a.kind == b;`
    // called itself without end (src/semantics/value_category.h's
    // `MemberProof` under self-interpretation: the #2116 runaway). A tie
    // or a mixed comparison keeps the user candidate (as before); an
    // exact match on every operand cannot be beaten and skips the probe.
    bool builtin_operator_ambiguous = false;
    auto builtin_beats_in_order = [&](const PickResult& p) -> bool {
        if (args.size() != 2 || !args[0] || !args[1]) return false;
        const PunctuatorId pid = op_node.punct_id;
        const bool cmp = pid == PunctuatorId::Equal
            || pid == PunctuatorId::NotEqual || pid == PunctuatorId::Less
            || pid == PunctuatorId::Greater || pid == PunctuatorId::LessEqual
            || pid == PunctuatorId::GreaterEqual
            // #2117 — [over.built]/19–21: `<=>` has the same built-in
            // families (promoted arithmetic, and `T <=> T` of an
            // enumeration T).
            || pid == PunctuatorId::Spaceship;
        const bool arith = pid == PunctuatorId::Plus
            || pid == PunctuatorId::Minus || pid == PunctuatorId::Star
            || pid == PunctuatorId::Slash || pid == PunctuatorId::Percent
            || pid == PunctuatorId::Amp || pid == PunctuatorId::Pipe
            || pid == PunctuatorId::Caret || pid == PunctuatorId::LeftShift
            || pid == PunctuatorId::RightShift;
        bool compound = false;
        bool integral_only = false;
        switch (pid) {
        case PunctuatorId::PercentAssign: case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign: case PunctuatorId::RightShiftAssign:
            integral_only = true; [[fallthrough]];
        case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign:
            compound = true; break;
        default: break;
        }
        if (!cmp && !arith && !compound) return false;
        RewriteCand rc;   // the in-order pick, in the shape the probe reads
        rc.pick.concrete = p.concrete;   // all the probe reads of a pick
        if (p.concrete) {
            rc.found = true;
            if (rank_args_vec(*p.concrete, args, st, scope, &rc.ranks)
                    == kRankIncompat) {
                rc.ranks.clear();
            }
        } else if (p.template_decl) {
            rc.found = true;
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            if (rank_template_candidate(*p.template_decl, args, st, scope,
                                        nullptr, mapping, pack_mapping,
                                        storage, &rc.ranks)
                    == kRankIncompat) {
                rc.ranks.clear();
            }
        }
        operand_type_memo_invalidate();
        if (rc.ranks.size() != 2) return false;
        if (rc.ranks[0] == kRankExact && rc.ranks[1] == kRankExact) {
            return false;
        }
        if (compound) {
            // [over.built]/22-25: the left parameter is the exact
            // arithmetic lvalue type, not its promoted value type.
            NodePtr lhs = infer_type(*args[0], st, scope, &registry);
            NodePtr rhs = infer_type(*args[1], st, scope, &registry);
            const Node* l = lhs ? list_type_core(lhs.get(), st, scope, &registry) : nullptr;
            const Node* r = rhs ? list_type_core(rhs.get(), st, scope, &registry) : nullptr;
            if (!l || !r || l->kind != NodeKind::BuiltinType
                || arg_category(*args[0], lhs.get(), st, scope) != refbind::Category::LValue
                || value_category::is_const_qualified_type(lhs.get(), {})) return false;
            const auto li = semantics::int_kind_of(*l);
            const bool lf = l->keyword_id == KeywordId::Float || l->keyword_id == KeywordId::Double;
            if (!li && (!lf || integral_only)) return false;
            int right_rank = kRankIncompat;
            if (const Declaration* ed = enum_decl_of_type_node(r, true, st, scope)) {
                if (!ed->ast_node || ed->ast_node->keyword_id == KeywordId::Class
                    || ed->ast_node->keyword_id == KeywordId::Struct) return false;
                right_rank = kRankPromotion;
            } else if (const auto ri = semantics::int_kind_of(*r)) {
                right_rank = semantics::promoted_int_kind(*ri, st.target_info()) == *ri
                    ? kRankExact : kRankPromotion;
            } else if (!integral_only && r->kind == NodeKind::BuiltinType
                && (r->keyword_id == KeywordId::Float || r->keyword_id == KeywordId::Double)) {
                right_rank = kRankExact;
            }
            if (right_rank == kRankIncompat) return false;
            const std::vector<int> bi{kRankExact, right_rank};
            bool user_better = false, builtin_better = false;
            for (std::size_t i = 0; i < 2; ++i) {
                user_better |= rc.ranks[i] < bi[i];
                builtin_better |= bi[i] < rc.ranks[i];
            }
            builtin_operator_ambiguous = user_better && builtin_better;
            return builtin_better && !user_better;
        }
        const std::vector<const RewriteCand*> user_cands = {&rc};
        const std::vector<std::vector<int>> fams =
            builtin_operand_ranks(user_cands, cmp);
        for (const std::vector<int>& bi : fams) {
            if (compare_ranks(rc.ranks, bi) < 0) return true;
        }
        return false;
    };

    // refbind S2 — the in-order `==` winner's per-operand ranks (written
    // order) against the reversed rewritten candidate's: the reversed
    // one is taken when it is STRICTLY better (/2.1); equal ranks keep
    // the in-order, non-rewritten candidate (/2.8). A mixed comparison
    // is ambiguous by the standard and keeps the in-order pick, as
    // before (one-sided: never a new rejection). `try_rewritten` then
    // runs its own built-in competition and materialisation.
    auto reversed_beats_in_order = [&](std::vector<int> in_ranks) -> bool {
        if (!eq_reversible || in_ranks.size() != 2) return false;
        if (in_ranks[0] == kRankExact && in_ranks[1] == kRankExact) {
            return false;   // nothing is strictly better
        }
        const std::vector<const Node*> rev_args = {args[1], args[0]};
        RewriteCand reversed = find_rewrite_candidate(
            op_node.punct_id == PunctuatorId::Spaceship ? "operator<=>" : "operator==", rev_args);
        if (!reversed.found || reversed.ranks.size() != 2) return false;
        const std::vector<int> rev_ranks = {reversed.ranks[1],
                                            reversed.ranks[0]};
        return compare_ranks(rev_ranks, in_ranks) > 0;
    };
    auto pick_ranks = [&](const PickResult& p) -> std::vector<int> {
        std::vector<int> r;
        if (p.concrete) {
            if (rank_args_vec(*p.concrete, args, st, scope, &r)
                    == kRankIncompat) {
                r.clear();
            }
        } else if (p.template_decl) {
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            if (rank_template_candidate(*p.template_decl, args, st, scope,
                                        nullptr, mapping, pack_mapping,
                                        storage, &r)
                    == kRankIncompat) {
                r.clear();
            }
        }
        operand_type_memo_invalidate();
        return r;
    };
    if (member_in_order) {
        std::vector<int> in_ranks;
        if (member_in_order_is_free) {
            PickResult p;
            p.concrete = member_in_order;
            in_ranks = pick_ranks(p);
        } else if (!member_in_order->is_template) {
            // The receiver binds the implicit object parameter, ranked
            // as `find_rewrite_candidate` ranks the reversed member.
            const std::vector<const Node*> explicit_args(args.begin() + 1,
                                                         args.end());
            std::vector<int> r;
            const int obj = receiver_object_rank(*member_in_order, *args[0]);
            if (obj != kRankIncompat
                && rank_args_vec(*member_in_order, explicit_args, st, scope, &r)
                    != kRankIncompat
                && r.size() == explicit_args.size()) {
                in_ranks.push_back(obj);
                in_ranks.insert(in_ranks.end(), r.begin(), r.end());
            }
            operand_type_memo_invalidate();
        }
        if (reversed_beats_in_order(in_ranks) && try_rewritten()) return;
        op_node.resolved_decl = member_in_order;
        op_node.is_reversed_operands = false;
        return;
    }
    if (functions.empty()) {
        // A compound assignment has no rewritten candidates. With no free
        // candidates and no scalar conversion of the class receiver, the
        // member set is the complete viable set, so its ambiguity is final.
        bool compound = false;
        switch (op_node.punct_id) {
        case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign: case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign: case PunctuatorId::RightShiftAssign:
            compound = true; break;
        default: break;
        }
        if (compound && member_probe.ambiguous && !member_probe.undecided
            && unviable_verdict_wanted() && !g_template_body_depth
            && !g_requirement_depth && !g_verdict_mute_depth && !args.empty() && args[0]) {
            NodePtr type = infer_type(*args[0], st, scope, &registry);
            const Declaration* cls = type ? class_decl_for_type(*type, st, scope, &registry) : nullptr;
            if (cls && class_has_no_conversion_function(*cls, 0, &st, &registry)) {
                if (g_record_unviable)
                    record_or_stamp_unviable(op_node, op_node,
                        "call to '" + std::string(name) + "' is ambiguous");
                else op_node.operator_proven_ambiguous = true;
                return;
            }
        }
        if (!m) note_unviable_operator(op_node, args, name, functions, st,
                                       scope, &registry);
        try_rewritten();
        return;
    }
    PickResult pick = pick_best(functions, args, st, scope, nullptr, &registry);
    operand_type_memo_invalidate();
    if ((pick.concrete || pick.template_decl) && eq_reversible
        && reversed_beats_in_order(pick_ranks(pick)) && try_rewritten()) {
        return;
    }
    const bool builtin_wins = (pick.concrete || pick.template_decl) && builtin_beats_in_order(pick);
    if (builtin_operator_ambiguous && unviable_verdict_wanted()
        && !g_template_body_depth && !g_requirement_depth && !g_verdict_mute_depth) {
        if (g_record_unviable)
            record_or_stamp_unviable(op_node, op_node,
                "operator is ambiguous between a user function and a built-in candidate");
        else op_node.operator_proven_ambiguous = true;
        return;
    }
    if (builtin_wins) {
        // The built-in operator: no user candidate on the node.
        op_node.resolved_decl = nullptr;
        op_node.is_rewritten_eq = false;
        op_node.is_rewritten_spaceship = false;
        op_node.is_reversed_operands = false;
        op_node.rewritten_zero_cmp = nullptr;
        return;
    }
    const Declaration* main_picked =
        materialise_pick(pick, st, registry, diagnostics);
    operand_type_memo_invalidate();
    if (const Declaration* picked = main_picked) {
        op_node.resolved_decl = picked;
        op_node.is_reversed_operands = false;  // in-order wins (#404)
        return;
    }
    // No viable user-defined operator from the picked set. Try the
    // `!=` → `==`, reversed-`==` and relational → `<=>` rewrites as a
    // fallback so an unrelated template that ranked incompat doesn't
    // suppress the synthesised path.
    if (!m && !pick.concrete && !pick.template_decl) {
        note_unviable_operator(op_node, args, name, functions, st, scope,
                               &registry);
    }
    try_rewritten();
}

// The protocol is a signature contract, not a conversion rank. Normalize
// aliases through the same scoped authorities used for ordinary operands.
const Node* numeric_literal_parameter_type(const Node* type,
        const Declaration& d, SymbolTable& st, const Scope* scope,
        NodePtr& decltype_type) {
    const Scope* declared_scope = d.owning_scope ? d.owning_scope : scope;
    for (int hops = 0; type && hops < 16; ++hops) {
        const Node* next = peel_type_alias_chain(type, st, declared_scope,
                                                 st.instance_registry());
        if (next != type) { type = next; continue; }
        if (type->kind == NodeKind::QualifiedType && !type->children.empty()) {
            type = type->children[0].get();
            continue;
        }
        if (type->kind == NodeKind::DecltypeExpr
            && !tree_has_dependent_name_ref(*type)) {
            NodePtr denoted = infer_decltype_type(*type, st, declared_scope,
                                                   st.instance_registry());
            if (denoted) {
                decltype_type = std::move(denoted);
                type = decltype_type.get();
                continue;
            }
        }
        break;
    }
    return type;
}

NumericLiteralProtocol numeric_literal_protocol_impl(const Declaration& d,
        const Node& lit, SymbolTable& st, const Scope* scope) {
    if (!d.ast_node) return NumericLiteralProtocol::Unknown;
    if (d.is_template) {
        const Node* td = d.template_decl_node;
        if (!td || td->children.empty() || !td->children[0]
            || td->children[0]->kind != NodeKind::TemplateParamList
            || td->children[0]->children.size() != 1)
            return NumericLiteralProtocol::Unknown;
        const Node* param = td->children[0]->children[0].get();
        if (!param || param->kind != NodeKind::TemplateNonTypeParam
            || !param->is_pack || param->children.empty())
            return NumericLiteralProtocol::Unknown;
        NodePtr storage;
        const Node* type = numeric_literal_parameter_type(
            param->children[0].get(), d, st, scope, storage);
        if (!type || type->kind != NodeKind::BuiltinType
            || type->keyword_id != KeywordId::Char || type->type_modifiers)
            return NumericLiteralProtocol::Unknown;
        const Node* fn = template_wrapped_decl(*td);
        if (!fn || fn->children.size() < 3 || !fn->children[2]
            || fn->children[2]->kind != NodeKind::ParamList
            || !fn->children[2]->children.empty()) return NumericLiteralProtocol::Unknown;
        return NumericLiteralProtocol::CharacterPack;
    }
    const Node& fn = *d.ast_node;
    if (d.is_dependent
        || (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl)
        || fn.children.size() < 3 || !fn.children[2]
        || fn.children[2]->kind != NodeKind::ParamList)
        return NumericLiteralProtocol::Unknown;
    const Node& params = *fn.children[2];
    // Only a selected specialization can be the zero-argument numeric
    // protocol. Cached instances never enter a later suffix's candidate set.
    if (params.children.empty() && d.is_specialization)
        return NumericLiteralProtocol::CharacterPack;
    if (params.children.size() != 1) return NumericLiteralProtocol::Other;
    const Node* param = params.children[0].get();
    if (!param || param->kind != NodeKind::ParamDecl || param->is_pack
        || param->children.empty()) return NumericLiteralProtocol::Unknown;
    NodePtr storage;
    const Node* type = numeric_literal_parameter_type(
        param->children[0].get(), d, st, scope, storage);
    if (!type || tree_has_dependent_name_ref(*type)) return NumericLiteralProtocol::Unknown;
    // [dcl.fct]/5: an array-spelled parameter has pointer type, as in
    // lower_param_type. Compare the element, preserving its qualification.
    if ((type->kind == NodeKind::PointerType || type->kind == NodeKind::ArrayType)
        && !type->children.empty() && type->children[0]) {
        Node raw_element;
        raw_element.kind = NodeKind::QualifiedType;
        raw_element.keyword_id = KeywordId::Const;
        auto ch = std::make_unique<Node>();
        ch->kind = NodeKind::BuiltinType;
        ch->keyword_id = KeywordId::Char;
        raw_element.children.push_back(std::move(ch));
        return same_canonical_type(*type->children[0], raw_element, st.target_info())
            ? NumericLiteralProtocol::Raw : NumericLiteralProtocol::Unknown;
    }
    if (type->kind != NodeKind::BuiltinType || type->keyword_id == KeywordId::Auto)
        return NumericLiteralProtocol::Unknown;
    const auto mods = builtin_identity_modifiers(type->keyword_id, type->type_modifiers);
    const bool integer = type->keyword_id == KeywordId::Int
        && mods == (kTypeModUnsigned | kTypeModLongLong);
    const bool floating = type->keyword_id == KeywordId::Double && mods == kTypeModLong;
    return ((lit.kind == NodeKind::IntegerLit && integer)
            || (lit.kind == NodeKind::FloatLit && floating))
        ? NumericLiteralProtocol::Cooked : NumericLiteralProtocol::Other;
}

// Signature comparison is separate: a redeclaration also owes the same
// actual owner, return type, and exception/deletion contract.
bool same_literal_function_identity(const Declaration& a, const Declaration& b, const target::TargetInfo& ti) {
    return a.owning_scope && a.owning_scope == b.owning_scope
        && a.name == b.name && a.is_noexcept == b.is_noexcept && a.is_deleted == b.is_deleted
        && !a.constraint_expr && !b.constraint_expr
        && a.ast_node && !a.ast_node->children.empty() && a.ast_node->children[0]
        && b.ast_node && !b.ast_node->children.empty() && b.ast_node->children[0]
        && same_canonical_type(*a.ast_node->children[0], *b.ast_node->children[0], ti);
}

std::vector<const Declaration*> numeric_literal_functions(const LookupResult& found,
        const Node& lit, SymbolTable& st, const Scope* scope) {
    auto functions = function_decls_of(found);
    // A using-declaration introduces the declarations known at that point,
    // not later overloads. A later definition of that SAME function still
    // supplies its body; recover only those declaration-family siblings.
    const std::size_t introduced = functions.size();
    for (std::size_t i = 0; i < introduced; ++i) {
        const Declaration* forward = functions[i];
        if (function_has_body(forward) || !forward->owning_scope
            || !forward->ast_node
            || (lit.tu_order && forward->ast_node->tu_order >= lit.tu_order)) continue;
        const auto* siblings = forward->owning_scope->find_direct(forward->name);
        if (!siblings) continue;
        const auto protocol = numeric_literal_protocol_impl(*forward, lit, st, scope);
        for (const Declaration* body : *siblings) {
            if (body->owning_scope != forward->owning_scope
                || body->kind != DeclKind::Function || !function_has_body(body)
                || body->is_template != forward->is_template
                || !same_literal_function_identity(*forward, *body, st.target_info())) continue;
            bool same = protocol == NumericLiteralProtocol::Raw
                ? numeric_literal_protocol_impl(*body, lit, st, scope) == protocol
                : function_param_lists_equal(forward, body);
            if (same && std::find(functions.begin(), functions.end(), body) == functions.end())
                functions.push_back(body);
        }
    }
    // Keep a later raw definition reachable through an earlier declaration
    // even if one spells the parameter as an array and the other as a pointer.
    // The generic cutoff already preserves families with identical spellings.
    std::unordered_set<const Node*> raw_definitions;
    std::vector<const Declaration*> raw;
    for (const Declaration* d : functions)
        if (numeric_literal_protocol_impl(*d, lit, st, scope) == NumericLiteralProtocol::Raw)
            raw.push_back(d);
    for (const Declaration* d : raw) {
        if (!function_has_body(d)) continue;
        for (const Declaration* earlier : raw) {
            if (earlier->ast_node->tu_order && earlier->ast_node->tu_order < lit.tu_order
                && same_literal_function_identity(*d, *earlier, st.target_info())) {
                raw_definitions.insert(d->ast_node);
                break;
            }
        }
    }
    drop_declarations_after(functions, lit, NoneVisible::DropLate, &raw_definitions);
    return functions;
}

struct NumericLiteralCandidates {
    std::vector<const Declaration*> cooked;
    std::vector<const Declaration*> raw;
    std::vector<const Declaration*> character_packs;
    bool unknown = false;
};

NumericLiteralCandidates numeric_literal_candidates(
        const std::vector<const Declaration*>& functions, const Node& lit,
        SymbolTable& st, const Scope* scope) {
    NumericLiteralCandidates result;
    for (const Declaration* d : functions) {
        if (!d) { result.unknown = true; continue; }
        switch (numeric_literal_protocol_impl(*d, lit, st, scope)) {
            case NumericLiteralProtocol::Cooked: result.cooked.push_back(d); break;
            case NumericLiteralProtocol::Raw: {
                // Every member has the same adjusted const-char-pointer
                // signature. Preserve namespace identity while collapsing
                // a forward declaration and its array/pointer-spelled body.
                const Declaration** prior = nullptr;
                for (auto& r : result.raw) {
                    if (same_literal_function_identity(*d, *r, st.target_info())) {
                        prior = &r;
                        break;
                    }
                }
                if (!prior) result.raw.push_back(d);
                else if (!function_has_body(*prior) && function_has_body(d)) *prior = d;
                break;
            }
            case NumericLiteralProtocol::CharacterPack:
                if (d->is_template) result.character_packs.push_back(d);
                break;
            case NumericLiteralProtocol::Unknown: result.unknown = true; break;
            case NumericLiteralProtocol::Other: break;
        }
    }
    return result;
}

// Shared by selection and the read-only lowering diagnostic query.
const char* numeric_literal_selection_error(const NumericLiteralCandidates& eligible,
                                             const Node& lit) {
    if (!eligible.cooked.empty())
        return lit.literal_magnitude_overflow
            ? "integer user-defined literal exceeds unsigned long long range" : nullptr;
    if (eligible.unknown) return nullptr;
    if (!eligible.raw.empty() && !eligible.character_packs.empty())
        return "ambiguous raw and template numeric literal operators";
    if (eligible.raw.size() > 1) return "ambiguous raw numeric literal operators";
    return nullptr;
}

const char* numeric_literal_category_error(const Node& lit) {
    return lit.kind == NodeKind::IntegerLit
        ? "no matching literal operator for integer user-defined literal"
        : "no matching literal operator for floating user-defined literal";
}

// `42_kg` / `"hi"_str` / `3.14_pi` resolution: the literal carries a
// `ud_suffix`; the corresponding `operator""_<suffix>` function is
// looked up and annotated on the literal node.
void resolve_udl(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics,
                 Node& lit, Scope* scope) {
    if (lit.ud_suffix.empty()) return;
    std::string name = "operator\"\"";
    name.append(lit.ud_suffix.data(), lit.ud_suffix.size());
    LookupRequest req;
    req.path = {st.intern(name)};
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    const bool numeric = lit.kind == NodeKind::IntegerLit || lit.kind == NodeKind::FloatLit;
    if (numeric) {
        req.using_before_order = lit.tu_order;
        req.tu = lit.tu_index;
        lit.resolved_decl = nullptr;
    }
    LookupResult res = numeric ? lookup_visible_at(st, req, lit.tu_order) : lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return;
    auto functions = numeric ? numeric_literal_functions(res, lit, st, scope)
                             : function_decls_of(res);
    if (functions.empty()) return;
    if (lit.kind == NodeKind::IntegerLit || lit.kind == NodeKind::FloatLit) {
        NumericLiteralCandidates eligible = numeric_literal_candidates(functions, lit, st, scope);
        drop_forward_redeclarations(eligible.cooked);
        drop_forward_redeclarations(eligible.character_packs);
        lit.resolved_decl = nullptr;
        NumericLiteralProtocol protocol = NumericLiteralProtocol::Cooked;
        const auto* candidates = &eligible.cooked;
        const char* error = numeric_literal_selection_error(eligible, lit);
        if (!error && candidates->empty() && !eligible.unknown) {
            if (!eligible.raw.empty()) {
                protocol = NumericLiteralProtocol::Raw;
                candidates = &eligible.raw;
            } else if (!eligible.character_packs.empty()) {
                protocol = NumericLiteralProtocol::CharacterPack;
                candidates = &eligible.character_packs;
            }
        }
        if (!error && !candidates->empty()) {
            NodePtr built = numeric_literal_arguments(lit, protocol);
            if (built) {
                std::vector<const Node*> args;
                const Node* explicit_args = nullptr;
                if (protocol == NumericLiteralProtocol::CharacterPack)
                    explicit_args = built.get();
                else for (const auto& c : built->children) args.push_back(c.get());
                PickResult pick = pick_best(*candidates, args, st, scope,
                                             explicit_args, &registry);
                // The sole raw candidate has an already-proven adjusted
                // signature. Ordinary ranking does not yet adjust an array
                // parameter spelling; that cannot invalidate this protocol.
                if (protocol == NumericLiteralProtocol::Raw && candidates->size() == 1
                    && !pick.concrete) pick.concrete = candidates->front();
                lit.resolved_decl = materialise_pick(pick, st, registry, diagnostics);
                operand_type_memo_invalidate();
            }
        }
        if (!lit.resolved_decl && !eligible.unknown && !lit.literal_magnitude_overflow
            && g_record_unviable && !g_template_body_depth && !g_requirement_depth) {
            UnviableCall record;
            record.loc.line = static_cast<std::uint32_t>(lit.start_loc.line);
            record.loc.column = static_cast<std::uint32_t>(lit.start_loc.column);
            record.message = error ? error : numeric_literal_category_error(lit);
            g_unviable_calls.push_back(std::move(record));
        }
        return;
    }
    // Character/string UDL templates are separate; concrete-only here.
    drop_forward_redeclarations(functions);
    functions = drop_templates(functions);
    if (functions.empty()) return;
    // Synthetic argument: the cooked argument specified by [lex.ext],
    // not the unsuffixed literal's ordinary int/double type.
    // A previous resolution pass may already have pinned an operator;
    // infer_type then reports its return type. Rank the raw literal on
    // every pass so an operator returning a different type cannot change
    // the next overload selection (#2203).
    NodePtr raw_literal = deep_copy(lit);
    raw_literal->ud_suffix = {};
    raw_literal->resolved_decl = nullptr;
    std::vector<const Node*> args = {raw_literal.get()};
    // A STRING literal's operator takes TWO parameters — the
    // `(const charT*, size_t)` form of [lex.ext]/5 — so ranking it
    // against the literal alone always came back arity-incompatible
    // and the suffix was silently dropped (#678). Add a stack-local
    // integer literal as the length argument; only its TYPE matters
    // to the picker (same trick as the postfix `operator++` dummy),
    // the real length is computed by the lowerer.
    // [lex.ext]/5: the length is a `std::size_t` — the target's
    // `size_type` (T2 review N3; it was `unsigned long long`).
    Node length_arg;
    if (lit.kind == NodeKind::StringLit) {
        length_arg.kind = NodeKind::IntegerLit;
        semantics::stamp_int_literal_kind(length_arg, st.target_info().size_type);
        args.push_back(&length_arg);
    }
    PickResult pick = pick_best(functions, args, st, scope);
    if (pick.concrete) {
        lit.resolved_decl = pick.concrete;
    }
}

// CB-170 — instantiate a member-template CONSTRUCTOR during the
// semantics phase when a variable is direct-/brace-/copy-initialised
// from a class with such a ctor (`A a(42)` where `A` has
// `template<class T> A(T)`). The IR layer already does this lazily via
// `try_instantiate_ctor_template`, but that runs AFTER the final
// `instantiate_all`, so the substituted ctor body's nested template
// references (`p_(new H<T>(v))` → `new H<int>`) never get their own
// `H<int>` instantiated + IR-collected. Doing it here puts the ctor
// instance in the registry before `instantiate_all#chain`, whose
// body-scan then materialises `H<int>` like the non-ctor member-
// template path already does. Idempotent: the IR layer's later
// `instantiate_on_demand` for the same ctor hits the registry cache.
void maybe_instantiate_template_ctor(SymbolTable& st,
                                     InstanceRegistry& registry,
                                     Diagnostics& diagnostics,
                                     Node& var_decl, Scope* scope) {
    if (var_decl.children.size() < 3) return;
    const Node* type_n = var_decl.children[0].get();
    const Node* init_n = var_decl.children[2].get();
    if (!type_n || !init_n) return;

    // Gather the ctor-call argument nodes from the init shape.
    std::vector<const Node*> args;
    // #856 — COPY-initialization (`C<...> v = expr;`) parks the
    // initializer as a bare expression in the VarDecl's third slot, not
    // in a ParenGroup/ParenExpr/InitList. It selects a converting
    // constructor exactly like the direct-init forms below, so it has
    // to seed the registry too; `std::function<int(int)> f = dbl;` is
    // the shape that made this visible. Guarded further down: a
    // same-class initializer is copy/move construction, never a
    // converting ctor template, and must NOT seed a bogus instance.
    bool copy_init = false;
    if (init_n->kind == NodeKind::ParenGroup
        && !init_n->children.empty()
        && init_n->children[0]
        && init_n->children[0]->kind == NodeKind::ArgList) {
        for (const auto& c : init_n->children[0]->children) {
            if (c) args.push_back(c.get());
        }
    } else if (init_n->kind == NodeKind::ParenExpr
               || init_n->kind == NodeKind::InitList) {
        for (const auto& c : init_n->children) {
            if (c) args.push_back(c.get());
        }
    } else if (var_decl.kind == NodeKind::VarDecl) {
        copy_init = true;
        args.push_back(init_n);
    } else {
        return;
    }
    if (args.empty()) return;

    // #716 — `V<int, double> v(2.5)` spells its type as a TemplateId,
    // which ordinary lookup can't follow. Route it to the materialised
    // instance instead: the instance's class body already has the
    // enclosing template's params substituted, so deducing the ctor
    // template's own params against it yields a fully concrete ctor
    // instance. Without this the ctor template of a CLASS TEMPLATE was
    // never instantiated and its body ran with the dependent `T` still
    // in place.
    // c6f7 — an alias is not a type ([dcl.typedef]/2): `std::string
    // s(b, e);` names `basic_string<char>` through `using string =
    // …`, and the TemplateId route above is the one that reaches the
    // materialised instance. Peeled with the alias chase `infer_type`
    // uses; a non-alias is returned unchanged.
    if (type_n->kind != NodeKind::TemplateId) {
        if (const Node* un =
                peel_type_alias_chain(type_n, st, scope, &registry)) {
            if (un->kind == NodeKind::TemplateId) type_n = un;
        }
    }
    const Declaration* cls_decl =
        type_n->kind == NodeKind::TemplateId
            ? resolve_templateid_instance(*type_n, st.target_info())
            : resolve_class_decl(*type_n, st, scope);
    if (!cls_decl || cls_decl->kind != DeclKind::Type
        || !cls_decl->ast_node
        || cls_decl->ast_node->kind != NodeKind::ClassDecl) {
        return;
    }
    // #856 — copy-init from the SAME class type is copy/move
    // construction; the converting ctor template is not a viable
    // candidate, and seeding `C<T>::C<C<T>>` would materialise a body
    // the program never calls (for `std::function` that is a whole
    // `__fn_holder<R, function<R(Args...)>, Args...>` class). Peel
    // cv/reference off the initializer's inferred type and bail when it
    // names this very instance.
    if (copy_init) {
        if (NodePtr arg_ty = infer_type(*init_n, st, scope, &registry)) {
            const Node* bare = arg_ty.get();
            while (bare
                   && (bare->kind == NodeKind::ReferenceType
                       || bare->kind == NodeKind::QualifiedType)
                   && !bare->children.empty() && bare->children[0]) {
                bare = bare->children[0].get();
            }
            if (bare) {
                const Declaration* arg_cls =
                    bare->kind == NodeKind::TemplateId
                        ? resolve_templateid_instance(*bare, st.target_info())
                        : resolve_class_decl(*bare, st, scope);
                if (arg_cls == cls_decl) return;
            }
        }
    }

    const Node* class_body = nullptr;
    for (const auto& c : cls_decl->ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return;

    // Synthesise an ArgList for deduction.
    Node arg_list;
    arg_list.kind = NodeKind::ArgList;
    for (const Node* a : args) arg_list.children.push_back(deep_copy(*a));

    auto ctor_arity = [](const Node& ctor) -> std::size_t {
        if (ctor.children.size() < 2 || !ctor.children[1]
            || ctor.children[1]->kind != NodeKind::ParamList) return SIZE_MAX;
        std::size_t n = 0;
        for (const auto& c : ctor.children[1]->children) {
            if (c && c->kind == NodeKind::ParamDecl) ++n;
        }
        return n;
    };

    for (const auto& member : class_body->children) {
        if (!member || member->kind != NodeKind::TemplateDecl) continue;
        const Node* wrapped = nullptr;
        for (const auto& tc : member->children) {
            if (!tc) continue;
            if (tc->kind == NodeKind::CtorDef
                || tc->kind == NodeKind::CtorDecl) { wrapped = tc.get(); break; }
            if (tc->kind == NodeKind::DeclModifierList) {
                for (const auto& mc : tc->children) {
                    if (mc && (mc->kind == NodeKind::CtorDef
                                || mc->kind == NodeKind::CtorDecl)) {
                        wrapped = mc.get(); break;
                    }
                }
                if (wrapped) break;
            }
        }
        if (!wrapped) continue;
        // Conservative: only when the call's arg count fits the
        // ctor's explicit-param arity. Avoids fighting variadic shapes
        // here — the IR picker handles those at the real call site;
        // this hook only needs to seed the registry so the body-scan
        // runs.
        //
        // c6f7 — a TRAILING DEFAULTED parameter is part of that
        // arity window ([dcl.fct.default]/1: the call may omit it), so
        // the std container shape `template<class It> C(It first, It
        // last, const Alloc& a = Alloc())` called as `C c(b, e)` is
        // seeded like the exact-arity one. It used to be skipped, the
        // ctor instance was first materialised by the IR layer's lazy
        // `try_instantiate_ctor_template` — after the last
        // `resolve_auto_types` — and every `auto it = first;` in its
        // body stayed `auto`. The defaulted slots take no part in
        // deduction ([temp.deduct.call]/1 deduces from the ARGUMENTS
        // given), which is what `deduce_template_args` below sees.
        const std::size_t full_arity = ctor_arity(*wrapped);
        if (full_arity == SIZE_MAX) continue;
        std::size_t min_arity = full_arity;
        {
            const Node& pl = *wrapped->children[1];
            for (std::size_t i = pl.children.size(); i-- > 0;) {
                const Node* p = pl.children[i].get();
                if (!p || p->kind != NodeKind::ParamDecl) continue;
                const bool defaulted =
                    p->children.size() >= 3 && p->children[2];
                if (!defaulted || p->is_pack) break;
                --min_arity;
            }
        }
        if (args.size() < min_arity || args.size() > full_arity) continue;

        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> storage;
        if (!deduce_template_args(*member, arg_list, st, scope,
                                   mapping, pack_mapping, storage)) {
            continue;
        }
        // c6f7 r2 — [class.copy.ctor]/5: "A member function template is
        // never instantiated to produce such a constructor signature" —
        // a first parameter of type cv X, by VALUE, with every other
        // parameter defaulted. `template<class F> function(F)` with
        // `F = function<…>` deduced from a copy `H h(other);` (an
        // alias-typed `std::function`, reached since the alias peel
        // above) is that signature: the copy ctor is the one called
        // ([over.match.best]/2.4 prefers the non-template anyway), and
        // seeding it filed a DEAD `__fn_holder<R, function<…>, Args…>`
        // class the program never constructs. The deduced binding is
        // read through the same alias chase and cv peel the caller
        // uses; a reference-typed binding (a forwarding `U&&` deduced
        // `X&`) is a different signature and is NOT skipped.
        if (args.size() == 1 && wrapped->children.size() >= 2
            && wrapped->children[1]) {
            const Node* first = nullptr;
            for (const auto& pc : wrapped->children[1]->children) {
                if (pc && pc->kind == NodeKind::ParamDecl) {
                    first = pc.get();
                    break;
                }
            }
            const Node* pt = first && !first->children.empty()
                                 ? first->children[0].get()
                                 : nullptr;
            while (pt && pt->kind == NodeKind::QualifiedType
                   && !pt->children.empty()) {
                pt = pt->children[0].get();
            }
            const Node* bound = nullptr;
            if (pt && pt->kind == NodeKind::NameRef && !first->is_pack) {
                auto it = mapping.find(pt->text);
                if (it != mapping.end()) bound = it->second;
            }
            if (bound) {
                if (const Node* un = peel_type_alias_chain(
                        bound, st, scope, &registry)) {
                    bound = un;
                }
                while (bound && bound->kind == NodeKind::QualifiedType
                       && !bound->children.empty()) {
                    bound = bound->children[0].get();
                }
            }
            if (bound && bound->kind != NodeKind::ReferenceType) {
                const Declaration* bound_cls =
                    bound->kind == NodeKind::TemplateId
                        ? resolve_templateid_instance(*bound, st.target_info())
                        : resolve_class_decl(*bound, st, scope);
                if (bound_cls == cls_decl) continue;
            }
        }
        // #1201 — a request root: only ask for what can be filed.
        if (request_key_is_dependent(mapping, pack_mapping)) return;
        instantiate_on_demand(*member, mapping, pack_mapping, cls_decl,
                               st, registry, diagnostics);
        return;
    }
}

thread_local int resolve_overloads_change_count = 0;
// time2 — per-walk census under CPPLET_DBG_CHAIN: how many binary
// operators were decided built-in without lookup (`builtin`,
// `operand_provably_non_class`).
thread_local int g_builtin_binops = 0;

// #782 — [over.match.oper]/2-3: the comma is an overloadable binary
// operator. When an operand has class or enumeration type, a member
// `operator,` of the left operand and the non-member ones found by
// unqualified lookup + ADL are candidates, and the built-in comma
// ([expr.comma]) is what runs only when none of them is viable. The
// parser folds `a, b, c` FLAT (one CommaExpr, N operands) while the
// operator is left-associative, `(a, b), c`, so this arm left-folds
// the operands and asks the ONE operator resolver, `resolve_operator`,
// about each pair — the same call a BinaryOp makes, never a second
// candidate collection. A pair a user candidate wins becomes a
// TWO-operand CommaExpr pinned to that `operator,`
// (`value_category::is_overloaded_comma`); consecutive pairs the
// built-in comma keeps stay one flat group. So `a, b, c` with a user
// comma on the first pair only is `CommaExpr(CommaExpr[op,](a, b), c)`,
// and on the second pair only `CommaExpr[op,](CommaExpr(a, b), c)`.
// Nothing is rebuilt when no pair dispatches: the node keeps its
// children exactly as parsed.
//
// A built-in left group's type and value category ARE its last
// operand's ([expr.comma]/1), so that operand stands in for the group
// as the pair's left argument; a dispatched left pair answers for
// itself through its pin. The operands are sequenced left-to-right in
// both readings ([over.match.oper]/2 since P0145), which is the order
// the lowered call evaluates its arguments in.
void resolve_comma_operators(SymbolTable& st, InstanceRegistry& registry,
                             Diagnostics& diagnostics, Node& node,
                             Scope* here) {
    constexpr std::string_view kComma = "operator,";
    // A pair dispatched on an earlier round re-resolves exactly as a
    // BinaryOp does.
    if (value_category::is_overloaded_comma(node)) {
        std::vector<const Node*> args = {
            node.children[0].get(), node.children[1].get()
        };
        resolve_operator(st, registry, diagnostics, node, here, args,
                          kComma);
        return;
    }
    if (node.children.size() < 2) return;
    for (const auto& c : node.children) {
        if (!c) return;
    }
    auto pair_pick = [&](const Node& lhs,
                         const Node& rhs) -> const Declaration* {
        // [over.match.oper]/1 — with no operand of class or enumeration
        // type the built-in comma is the only reading; skip the lookup.
        if (!operand_is_class_typed(lhs, st, here, &registry)
            && !operand_is_class_typed(rhs, st, here, &registry)) {
            return nullptr;
        }
        Node probe;
        probe.kind = NodeKind::CommaExpr;
        probe.start_loc = node.start_loc;
        probe.end_loc = node.end_loc;
        probe.tu_order = node.tu_order;
        std::vector<const Node*> args = {&lhs, &rhs};
        resolve_operator(st, registry, diagnostics, probe, here, args,
                          kComma);
        return value_category::names_comma_operator(probe.resolved_decl)
                   ? probe.resolved_decl : nullptr;
    };
    // A first pass: which is the FIRST pair that dispatches? Only then
    // is the flat node rebuilt. Until a pair has dispatched, pair i's
    // left operand is the built-in group of operands 0..i-1, whose
    // stand-in is operand i-1. Each pair is asked once: the rebuild
    // below reuses this verdict and asks only the pairs after it.
    std::size_t first = 0;
    const Declaration* first_pick = nullptr;
    for (std::size_t i = 1; i < node.children.size(); ++i) {
        first_pick = pair_pick(*node.children[i - 1], *node.children[i]);
        if (first_pick) {
            first = i;
            break;
        }
    }
    if (!first_pick) return;
    auto make_comma = [&](std::vector<NodePtr> kids,
                          const Declaration* pin) -> NodePtr {
        auto c = std::make_unique<Node>();
        c->kind = NodeKind::CommaExpr;
        c->start_loc = kids.front()->start_loc;
        c->end_loc = kids.back()->end_loc;
        c->tu_order = node.tu_order;
        c->resolved_decl = pin;
        for (auto& k : kids) c->children.push_back(std::move(k));
        return c;
    };
    std::vector<NodePtr> operands;
    for (auto& c : node.children) operands.push_back(std::move(c));
    node.children.clear();
    std::vector<NodePtr> group;  // the current left operand, built-in
    group.push_back(std::move(operands[0]));
    bool dispatched = false;
    for (std::size_t i = 1; i < operands.size(); ++i) {
        const Declaration* pick =
            i < first ? nullptr
            : i == first ? first_pick
            : pair_pick(*group.back(), *operands[i]);
        if (!pick) {
            group.push_back(std::move(operands[i]));
            continue;
        }
        std::vector<NodePtr> pair;
        pair.push_back(group.size() == 1
                           ? std::move(group.front())
                           : make_comma(std::move(group), nullptr));
        pair.push_back(std::move(operands[i]));
        group.clear();
        group.push_back(make_comma(std::move(pair), pick));
        dispatched = true;
    }
    if (group.size() == 1 && value_category::is_overloaded_comma(*group[0])) {
        // The whole expression is one dispatched pair: the node itself
        // becomes it (its kind, and so its parent's kind cache, stays).
        Node& p = *group[0];
        node.resolved_decl = p.resolved_decl;
        node.is_reversed_operands = false;
        std::vector<NodePtr> kids;
        for (auto& k : p.children) kids.push_back(std::move(k));
        for (auto& k : kids) node.children.push_back(std::move(k));
    } else {
        for (auto& k : group) node.children.push_back(std::move(k));
    }
    if (dispatched) ++resolve_overloads_change_count;
}


// time2 — [over.match.oper]/1: "If no operand of an operator in an
// expression has a type that is a class or an enumeration, the operator
// is assumed to be a built-in operator", so there is nothing to look up
// or rank. The profile of src/compiler.cpp put ~1.4 s of every ~2.4 s
// resolve round on binary operators whose operands are integers or
// pointers (24 K of the 28 K sites a round that end unpinned), each
// ranked against every visible user `operator@` in every round. ONE-
// SIDED: only a type we can SEE is a fundamental (never the `auto`
// placeholder), a pointer, or `decltype(sizeof …)` — how std/ spells
// `size_t` ([expr.sizeof]/6) — through ref / cv wrappers and alias
// chains answers yes; an unknown type, a name, a template-id or an
// array keeps the full resolution.
static bool operand_provably_non_class(const Node& expr, SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry) {
    NodePtr hold;
    const Node* p = infer_type_memo(expr, st, scope, registry, hold);
    for (int hops = 0; p && hops < 8; ++hops) {
        if (p->kind == NodeKind::ReferenceType
            || p->kind == NodeKind::QualifiedType) {
            if (p->children.empty() || !p->children[0]) return false;
            p = p->children[0].get();
            continue;
        }
        // A `using` / `typedef` to a fundamental (`uint32_t`) is that
        // fundamental; an alias to a class peels to nothing (nullptr).
        if (p->kind == NodeKind::NameRef) {
            if (const Node* q = canonical::peel_alias_target(*p)) {
                p = q;
                continue;
            }
        }
        break;
    }
    if (!p) return false;
    if (p->kind == NodeKind::PointerType) return true;
    if (p->kind == NodeKind::DecltypeExpr && p->children.size() == 1
        && p->children[0]
        && (p->children[0]->kind == NodeKind::SizeofExpr
            || p->children[0]->kind == NodeKind::SizeofType
            || p->children[0]->kind == NodeKind::SizeofPack)) {
        return true;
    }
    return p->kind == NodeKind::BuiltinType
           && p->keyword_id != KeywordId::Auto;
}

// #1940 — [over.call.object]/1 for a call whose postfix-expression is
// an EXPRESSION of class type rather than a name: a class prvalue
// (`Less{}(1, 2)`, `Less()(1, 2)`, `Cmp<int>{}(a, b)`,
// `std::less<int*>{}(p, q)`), a call result (`make()(2)`), a
// parenthesised object. The call is a call of the class's
// `operator()`, picked from the SAME candidate set the named-object
// call `l(1, 2)` uses (`collect_call_operators_of_type`, the core of
// `collect_object_call_operators`) by the same picker, and the
// CallExpr is pinned to the pick — so `infer_type` reads the
// operator's return type. Before this the CallExpr inherited the
// CALLEE's own pin: the CLASS for a functional cast / braced
// temporary, so `Less{}(1, 2)` had the type `Less` instead of `bool`
// and every deduction from it (the #776 converting-ctor-template
// rescue of `v = Less{}(1, 2)`) deduced the wrong type. Answers
// whether the callee had a class type with a call operator; a
// callee that is not such an object keeps the caller's old path.
static bool resolve_object_expression_call(SymbolTable& st,
                                           InstanceRegistry& registry,
                                           Diagnostics& diagnostics,
                                           Node& node, const Node& callee,
                                           Scope* scope,
                                           const Node& args) {
    NodePtr hold;
    const Node* t = infer_type_memo(callee, st, scope, &registry, hold);
    if (!t) return false;
    t = &strip_cv_ref(*t);
    if (t->kind != NodeKind::NameRef && t->kind != NodeKind::TemplateId
        && t->kind != NodeKind::QualifiedName) {
        return false;
    }
    std::vector<const Declaration*> functions;
    if (!collect_call_operators_of_type(st, t, scope, &registry,
                                        functions)) {
        return false;
    }
    std::vector<const Node*> args_v;
    if (args.kind == NodeKind::ArgList) {
        for (const auto& c : args.children) args_v.push_back(c.get());
    }
    // The registry, like `call_operator_for_object_call`: constraint
    // ranking of a class-template functor's `operator()` pair reads
    // the filed instance (#1940 r2 — the two routes rank alike).
    ObjectArg object;
    const bool object_known = expression_object_arg(callee, scope, object, &st);
    PickResult pick = pick_best(functions, args_v, st, scope, nullptr,
                                &registry, nullptr, object_known ? &object : nullptr);
    const Declaration* outer = pick.template_decl
        ? outer_class_instance_of_type(st, registry, t, scope)
        : nullptr;
    const Declaration* picked = outer
        ? materialise_pick_with_outer(pick, outer, st, registry,
                                      diagnostics)
        : materialise_pick(pick, st, registry, diagnostics);
    if (picked) node.resolved_decl = picked;
    return true;
}

// w73 (#1342 / #1733) — [over.over] + [temp.deduct.funcaddr]: select
// ONE function (template specialisation) out of the set a function
// name denotes, by the TARGET function type the context supplies.
//
// Before this, the only target-type selection lived in the IR
// (`Lowerer::select_overload_by_target`, #690), which can compare only
// functions that ALREADY exist — a function template has no
// specialisation to compare until something deduces and requests it,
// and instantiation is this phase's business. So `int (*p)(int) =
// twice;`, `&f<int>` with a pack left to the target, `o << endl_t` and
// a using-declaration set of a non-template and a template all ended
// in the "ambiguous or unresolved name" Placeholder (or, for an
// operator, in NO operator at all).
//
// The rule, [over.over]/1–4:
//   * a NON-template candidate is selected when its function type is
//     the target's (compared structurally, return type included);
//   * a function TEMPLATE takes part through [temp.deduct.funcaddr]:
//     the explicit arguments of a TemplateId are bound first, then P =
//     the template's function type is deduced against A = the target
//     function type ([temp.deduct.type] — no decay, no reference
//     stripping), a trailing function-parameter pack absorbing the
//     target's remaining parameters; every template parameter must end
//     bound (a pack not otherwise deduced is empty, [temp.arg.explicit]/4);
//     the specialisation is then requested and its signature is checked
//     against the target;
//   * [over.over]/4: any selected non-template eliminates every
//     specialisation; among specialisations the most specialised
//     template wins ([temp.func.order], `is_more_specialized`); anything
//     still tied is AMBIGUOUS and nothing is selected, so the existing
//     loud path stays.
// Returns the selected Declaration or null.
namespace w73_over_over {

// The bare function type a target denotes: peels one pointer or
// reference (and cv on the pointer itself) and alias spellings.
const Node* target_function_type(const Node* t, SymbolTable& st,
                                 const Scope* scope,
                                 const InstanceRegistry* registry) {
    for (int guard = 0; t && guard < 8; ++guard) {
        const Node* peeled = peel_type_alias_chain(t, st, scope, registry);
        if (peeled) t = peeled;
        if (!t) return nullptr;
        if (t->kind == NodeKind::FunctionType) return t;
        if ((t->kind == NodeKind::PointerType
             || t->kind == NodeKind::ReferenceType
             || t->kind == NodeKind::QualifiedType)
            && !t->children.empty() && t->children[0]) {
            t = t->children[0].get();
            continue;
        }
        return nullptr;
    }
    return nullptr;
}

// [dcl.fct]/3 — does the parameter list of a FunctionType
// (`children[1]`) or of a FuncDef / FuncDecl (`children[2]`) carry
// the C-style `...`? It is part of the function's type, so `int
// vf(...)` is never the target `int (*)()` and `int ef()` never
// `int (*)(...)`. The parser files it as a `VariadicEllipsis`
// sibling of the ParamDecls, which the two splitters below skip.
bool has_c_ellipsis(const Node& fn, std::size_t pl_idx) {
    if (fn.children.size() <= pl_idx || !fn.children[pl_idx]) return false;
    const Node& pl = *fn.children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return false;
    for (const auto& c : pl.children) {
        if (c && c->kind == NodeKind::VariadicEllipsis) return true;
    }
    return false;
}

// FunctionType = (ret, ParamList(ParamDecl(type)…)).
bool split_function_type(const Node& ft, const Node*& ret,
                         std::vector<const Node*>& params) {
    if (ft.kind != NodeKind::FunctionType || ft.children.size() < 2)
        return false;
    ret = ft.children[0].get();
    const Node* pl = ft.children[1].get();
    if (!pl || pl->kind != NodeKind::ParamList) return false;
    for (const auto& pd : pl->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (pd->is_pack || pd->children.empty() || !pd->children[0])
            return false;
        // `int (*)(void)` — a lone unnamed `void` is no parameter.
        if (pl->children.size() == 1 && pd->children.size() == 1
            && pd->children[0]->kind == NodeKind::BuiltinType
            && pd->children[0]->text == "void") {
            break;
        }
        params.push_back(pd->children[0].get());
    }
    return ret != nullptr;
}

// The function declaration's own (ret, params) — FuncDef / FuncDecl
// `(ret, name, ParamList, …)`.
bool split_function_decl(const Node& fd, const Node*& ret,
                         std::vector<const Node*>& params,
                         const Node** pack_pattern) {
    if ((fd.kind != NodeKind::FuncDef && fd.kind != NodeKind::FuncDecl)
        || fd.children.size() < 3 || !fd.children[2]
        || fd.children[2]->kind != NodeKind::ParamList) {
        return false;
    }
    ret = fd.children[0].get();
    const Node& pl = *fd.children[2];
    for (std::size_t i = 0; i < pl.children.size(); ++i) {
        const auto& pd = pl.children[i];
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (pd->children.empty() || !pd->children[0]) return false;
        if (pl.children.size() == 1 && pd->children[0]->kind
                == NodeKind::BuiltinType
            && pd->children[0]->text == "void"
            && pd->children.size() == 1) {
            break;
        }
        if (pd->is_pack) {
            if (!pack_pattern || i + 1 != pl.children.size()) return false;
            *pack_pattern = pd->children[0].get();
            break;
        }
        params.push_back(pd->children[0].get());
    }
    return ret != nullptr;
}

// One type, two spellings: structural identity after peeling alias
// spellings at every level (`std::ostream&` and the specialisation's
// `basic_ostream<char, char_traits<char>>&`), or one canonical registry
// spelling (`std::char_traits<char>` written by the user and
// `char_traits<char>` in a deduced specialisation are one type).
bool same_type(const Node& a_in, const Node& b_in, SymbolTable& st) {
    if (types_equal(a_in, b_in)) return true;
    const Node* a = peel_type_alias_chain(&a_in, st, nullptr, nullptr);
    const Node* b = peel_type_alias_chain(&b_in, st, nullptr, nullptr);
    if (!a || !b) return false;
    if (a->kind == b->kind
        && (a->kind == NodeKind::ReferenceType
            || a->kind == NodeKind::PointerType)
        && a->punct_id == b->punct_id
        && a->children.size() == 1 && b->children.size() == 1
        && a->children[0] && b->children[0]) {
        return same_type(*a->children[0], *b->children[0], st);
    }
    // `std::char_traits<char>` / `char_traits<char>`: one template (the
    // head's pinned primary, or one leaf name), argument by argument.
    if (a->kind == NodeKind::TemplateId && b->kind == NodeKind::TemplateId
        && a->children.size() == 2 && b->children.size() == 2
        && a->children[0] && b->children[0] && a->children[1]
        && b->children[1]
        && a->children[1]->children.size()
               == b->children[1]->children.size()) {
        auto leaf = [](const Node& h) -> const Node& {
            if (h.kind == NodeKind::QualifiedName && !h.children.empty()
                && h.children.back()) {
                return *h.children.back();
            }
            return h;
        };
        const Node& ha = leaf(*a->children[0]);
        const Node& hb = leaf(*b->children[0]);
        const Declaration* da = ha.resolved_decl
            ? ha.resolved_decl : a->children[0]->resolved_decl;
        const Declaration* db = hb.resolved_decl
            ? hb.resolved_decl : b->children[0]->resolved_decl;
        const bool same_head = (da && db) ? da == db : ha.text == hb.text;
        if (same_head) {
            bool all = true;
            for (std::size_t i = 0; all && i < a->children[1]->children.size();
                 ++i) {
                const Node* x = a->children[1]->children[i].get();
                const Node* y = b->children[1]->children[i].get();
                all = x && y && same_type(*x, *y, st);
            }
            if (all) return true;
        }
    }
    if (types_equal(*a, *b)) return true;
    std::string sa, sb;
    return canonical::spell(*a, sa, st.target_info()) && canonical::spell(*b, sb, st.target_info()) && sa == sb;
}

bool signature_is(const Node& fd, const Node& target_ft, SymbolTable& st) {
    const Node* fr = nullptr; const Node* tr = nullptr;
    std::vector<const Node*> fp, tp;
    if (!split_function_decl(fd, fr, fp, nullptr)) return false;
    if (!split_function_type(target_ft, tr, tp)) return false;
    if (fp.size() != tp.size()) return false;
    if (has_c_ellipsis(fd, 2) != has_c_ellipsis(target_ft, 1)) return false;
    // [over.over]/1 + [conv.fctptr]: a `noexcept` function converts to
    // a pointer to a potentially-throwing one, never the reverse.
    if (target_ft.is_noexcept && !fd.is_noexcept) return false;
    if (!same_type(*fr, *tr, st)) return false;
    for (std::size_t i = 0; i < fp.size(); ++i) {
        if (!same_type(*fp[i], *tp[i], st)) return false;
    }
    return true;
}

// [temp.deduct.funcaddr] for ONE function template. `target_ft` null
// is the NO-target form of [temp.arg.explicit]/4: the explicit
// arguments, the defaults and empty trailing packs must identify the
// specialisation on their own (then a template-id is an lvalue for
// it); `allow_deducible_pack` says whether a function-parameter pack
// may be left EMPTY that way — only where no later context could
// still extend it (#992: a call extends it by deduction).
const Declaration* deduce_from_target(const Declaration& cand,
                                      const Node* explicit_args,
                                      const Node* target_ft,
                                      SymbolTable& st,
                                      InstanceRegistry* registry,
                                      Diagnostics* diagnostics,
                                      bool allow_deducible_pack = false) {
    const Node* td = cand.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()
        || !td->children[0]
        || td->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node* wrapped = template_wrapped_decl(*td);
    if (!wrapped) return nullptr;
    const Node* fr = nullptr;
    const Node* pack_pattern = nullptr;
    std::vector<const Node*> fp;
    if (!split_function_decl(*wrapped, fr, fp, &pack_pattern)) return nullptr;
    const Node* tr = nullptr;
    std::vector<const Node*> tp;
    if (target_ft) {
        if (!split_function_type(*target_ft, tr, tp)) return nullptr;
        if (has_c_ellipsis(*wrapped, 2) != has_c_ellipsis(*target_ft, 1)) {
            return nullptr;
        }
        if (tp.size() < fp.size()) return nullptr;
        if (!pack_pattern && tp.size() != fp.size()) return nullptr;
    } else if (pack_pattern && !allow_deducible_pack) {
        return nullptr;
    }

    const Node& tps = *td->children[0];
    std::unordered_set<std::string_view> names;
    std::unordered_set<std::string_view> pack_names;
    std::vector<std::string_view> order;
    for (const auto& p : tps.children) {
        if (!p) continue;
        const Node* nm = nullptr;
        if (p->kind == NodeKind::TemplateTypeParam && !p->children.empty())
            nm = p->children[0].get();
        else if (p->kind == NodeKind::TemplateNonTypeParam
                 && p->children.size() >= 2)
            nm = p->children[1].get();
        if (!nm || nm->kind != NodeKind::NameRef) return nullptr;
        names.insert(nm->text);
        order.push_back(nm->text);
        if (p->is_pack) pack_names.insert(nm->text);
    }

    SubstitutionMap mapping;
    SubstitutionPackMap pack_mapping;
    std::vector<NodePtr> storage;
    // Explicit arguments bind first, in declared order; a pack takes
    // every remaining one.
    std::size_t explicit_pack_len = 0;
    if (explicit_args) {
        std::size_t k = 0;
        for (std::string_view nm : order) {
            if (k >= explicit_args->children.size()) break;
            if (pack_names.count(nm)) {
                auto& v = pack_mapping[nm];
                for (; k < explicit_args->children.size(); ++k)
                    v.push_back(explicit_args->children[k].get());
                explicit_pack_len = v.size();
                break;
            }
            mapping[nm] = explicit_args->children[k].get();
            ++k;
        }
        if (k < explicit_args->children.size()) return nullptr;
    }
    // The names still to deduce: an explicitly bound one is a fixed
    // value in the pattern from here on (substituted below by the
    // deduction helper's consistency check).
    std::unordered_set<std::string_view> deducible;
    for (std::string_view nm : names) {
        if (!mapping.count(nm)) deducible.insert(nm);
    }
    auto deduce_one = [&](const Node& pattern, const Node& arg) -> bool {
        // An explicitly bound parameter is compared, not deduced.
        SubstitutionMap local = mapping;
        if (!deduce_pattern_public(pattern, arg, names, local, storage, st.target_info(),
                                   /*strict_partial_spec=*/false,
                                   /*out_pack_mapping=*/nullptr)) {
            return false;
        }
        for (auto& [k, v] : local) {
            auto it = mapping.find(k);
            if (it == mapping.end()) { mapping[k] = v; continue; }
            if (it->second && v && !types_equal(*it->second, *v))
                return false;
        }
        return true;
    };
    for (std::size_t i = 0; target_ft && i < fp.size(); ++i) {
        if (!deduce_one(*fp[i], *tp[i])) return nullptr;
    }
    if (pack_pattern && target_ft) {
        // The trailing function-parameter pack absorbs the rest. Its
        // pattern names the pack(s); each element deduces separately.
        std::vector<std::string_view> in_pattern;
        for (std::string_view pn : pack_names) in_pattern.push_back(pn);
        const std::size_t rest = tp.size() - fp.size();
        if (explicit_pack_len > rest) return nullptr;
        for (std::size_t i = fp.size(); i < tp.size(); ++i) {
            SubstitutionMap elem;
            for (auto& [k, v] : mapping) {
                if (!pack_names.count(k)) elem[k] = v;
            }
            if (!deduce_pattern_public(*pack_pattern, *tp[i], names, elem,
                                       storage, st.target_info(), false, nullptr)) {
                return nullptr;
            }
            const std::size_t idx = i - fp.size();
            for (std::string_view pn : in_pattern) {
                auto it = elem.find(pn);
                if (it == elem.end()) continue;
                auto& v = pack_mapping[pn];
                if (idx < explicit_pack_len) {
                    if (idx >= v.size() || !v[idx] || !it->second
                        || !types_equal(*v[idx], *it->second))
                        return nullptr;
                } else {
                    v.push_back(it->second);
                }
            }
            for (auto& [k, v] : elem) {
                if (pack_names.count(k)) continue;
                auto m = mapping.find(k);
                if (m == mapping.end()) mapping[k] = v;
                else if (m->second && v && !types_equal(*m->second, *v))
                    return nullptr;
            }
        }
    }
    // The return type takes part: A's return type is deduced against
    // P's ([temp.deduct.funcaddr]/1 — the whole function type). A
    // placeholder return (`auto`) deduces nothing.
    if (fr && tr && !(fr->kind == NodeKind::BuiltinType
                      && fr->text == "auto")) {
        if (!deduce_one(*fr, *tr)) return nullptr;
    }
    // Every template parameter ends bound: a pack nothing deduced is
    // the empty pack, a parameter nothing deduced takes its default
    // template argument ([temp.deduct]/5 — substituted with the
    // arguments bound so far), and anything else fails deduction.
    std::size_t tp_idx = 0;
    for (const auto& p : tps.children) {
        if (!p) continue;
        const std::string_view nm = order[tp_idx++];
        if (pack_names.count(nm)) {
            // No target and a pack a later call could still extend:
            // not identified yet (#992).
            if (!target_ft && !allow_deducible_pack) return nullptr;
            pack_mapping[nm];
            continue;
        }
        auto it = mapping.find(nm);
        if (it != mapping.end() && it->second) continue;
        const std::size_t def_idx =
            p->kind == NodeKind::TemplateTypeParam ? 1 : 2;
        if (p->children.size() <= def_idx || !p->children[def_idx]) {
            return nullptr;
        }
        SubstitutionResult sr = substitute(*p->children[def_idx], mapping, st.target_info());
        if (!sr.ok || !sr.tree) return nullptr;
        storage.push_back(std::move(sr.tree));
        mapping[nm] = storage.back().get();
    }
    // Pack names never live in the scalar map.
    for (std::string_view pn : pack_names) mapping.erase(pn);
    if (request_key_is_dependent(mapping, pack_mapping)) return nullptr;
    // A PROBE (overload resolution ranking an argument, no registry)
    // stops at "deduction succeeds": it must not file instances for
    // candidates that may lose.
    if (!registry || !diagnostics) return &cand;
    OperandTypeMemoSuspend operand_memo_off;
    const Declaration* inst = instantiate_on_demand(
        *td, mapping, pack_mapping, st, *registry, *diagnostics);
    if (!inst || !inst->ast_node) return nullptr;
    // [over.over]/1 — the specialisation's type must BE the target.
    if (target_ft && !signature_is(*inst->ast_node, *target_ft, st)) {
        return nullptr;
    }
    return inst;
}

// The function-name operand under `&` / parentheses, or null.
Node* function_name_operand(Node& e) {
    Node* x = &e;
    for (int g = 0; x && g < 4; ++g) {
        if (x->kind == NodeKind::ParenExpr && x->children.size() == 1) {
            x = x->children[0].get();
            continue;
        }
        if (x->kind == NodeKind::UnaryOp && x->punct_id == PunctuatorId::Amp
            && x->children.size() == 1) {
            x = x->children[0].get();
            continue;
        }
        break;
    }
    if (!x) return nullptr;
    if (x->kind == NodeKind::NameRef || x->kind == NodeKind::TemplateId
        || x->kind == NodeKind::QualifiedName) {
        return x;
    }
    return nullptr;
}

bool is_function_like(const Declaration* d) {
    if (!d) return false;
    if (d->template_decl_node) {
        const Node* w = template_wrapped_decl(*d->template_decl_node);
        return w && (w->kind == NodeKind::FuncDef
                     || w->kind == NodeKind::FuncDecl);
    }
    return d->kind == DeclKind::Function && d->ast_node
        && (d->ast_node->kind == NodeKind::FuncDef
            || d->ast_node->kind == NodeKind::FuncDecl);
}

}  // namespace w73_over_over

// #2215: redeclarations of one ordinary function do not form an
// overload set. Without a target type (notably auto), collapse them
// through the same read-only query used by expression type inference.
bool pin_single_non_template_function(SymbolTable& st, Node& operand,
                                      const Scope* scope) {
    using namespace w73_over_over;
    Node* name = function_name_operand(operand);
    if (!name || name->resolved_decl || name->kind == NodeKind::TemplateId
        || name->is_dependent)
        return false;
    LookupRequest req;
    if (name->kind == NodeKind::NameRef) req.path = {name->text};
    else {
        for (const auto& child : name->children) {
            if (!child || child->kind != NodeKind::NameRef) return false;
            req.path.push_back(child->text);
        }
    }
    req.from_scope = const_cast<Scope*>(scope ? scope : &st.root());
    req.kind = LookupKind::Ordinary;
    req.tu = name->tu_index;
    apply_global_qualifier(st, *name, req);
    LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() < 2) return false;
    const Declaration* function = single_ordinary_function(res.candidates, *name, st.target_info());
    if (!function || name->resolved_decl == function) return false;
    name->resolved_decl = function;
    if (name->kind == NodeKind::QualifiedName && !name->children.empty())
        name->children.back()->resolved_decl = function;
    ++resolve_overloads_change_count;
    return true;
}

// Select by target and PIN. `operand` is the expression (`&f<int>`,
// `twice`, `(g)`); `target_type` any spelling of a pointer / reference
// to function, or a function type. Returns true when it pinned
// something new.
// The core. `registry == nullptr` is the PROBE: answers whether the
// set has a viable member for the target without instantiating (the
// returned Declaration is then the template, not a specialisation).
// `*applies` (optional) is set when the operand is a function-name set
// this rule owns — one that contains a function template, or more
// than one function.
const Declaration* select_by_target_core(SymbolTable& st,
                                         InstanceRegistry* registry,
                                         Diagnostics* diagnostics,
                                         Node* x, const Node& target_type,
                                         const Scope* target_scope,
                                         const Scope* name_scope,
                                         bool* applies,
                                         bool* ambiguous = nullptr) {
    using namespace w73_over_over;
    if (applies) *applies = false;
    if (!x) return nullptr;
    // TWO scopes (w73 r2). The TARGET type is spelled where it was
    // declared — a parameter in its callee's scope — while the operand
    // NAMES the overload set visible at the point of use ([over.over]/1:
    // "the set of functions named"): a callee namespace's own set of
    // the same name is not the argument's set.
    const Node* ft = target_function_type(&target_type, st, target_scope,
                                          registry);
    if (!ft && name_scope != target_scope) {
        ft = target_function_type(&target_type, st, name_scope, registry);
    }
    if (!ft) return nullptr;
    // The name, the explicit arguments, the set.
    const Node* explicit_args = explicit_template_args_of(*x);
    Node* name = x;
    if (x->kind == NodeKind::TemplateId) {
        if (x->children.empty() || !x->children[0]) return nullptr;
        name = x->children[0].get();
    }
    LookupRequest req;
    if (name->kind == NodeKind::NameRef) {
        req.path = {name->text};
    } else if (name->kind == NodeKind::QualifiedName) {
        for (const auto& c : name->children) {
            if (!c || c->kind != NodeKind::NameRef) return nullptr;
            req.path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    req.from_scope =
        const_cast<Scope*>(name_scope ? name_scope : &st.root());
    req.kind = LookupKind::Ordinary;
    req.tu = name->tu_index;
    LookupResult res = lookup(st, req);
    std::vector<const Declaration*> cands;
    bool any_template = false;
    for (const Declaration* d : res.candidates) {
        if (!is_function_like(d)) {
            // A variable, a type, a member — not a function name.
            return nullptr;
        }
        if (d->is_specialization) continue;
        if (std::find(cands.begin(), cands.end(), d) != cands.end()) continue;
        if (d->template_decl_node) any_template = true;
        cands.push_back(d);
    }
    if (cands.empty()) return nullptr;
    // A lone non-template with no explicit arguments already decays
    // ([conv.func]); a non-template set is the IR's #690 route. Only a
    // set this phase must DEDUCE into is ours — plus a mixed set, where
    // [over.over]/4 decides.
    if (!any_template && cands.size() < 2) {
        // w73 r2 — the PROBE also owns a lone non-template whose
        // signature IS the target after alias reduction ([over.over]/1's
        // simplest case: `tab` at `basic_ostream& (*)(basic_ostream&)`
        // spelled through an alias, which the type-based ranking does
        // not see through). A mismatch stays with ordinary ranking —
        // the probe never rejects a lone function (a conversion the
        // structural compare misses must not turn viable into not).
        if (registry || explicit_args || cands.empty()
            || cands.front()->template_decl_node
            || !cands.front()->ast_node
            // A `noexcept` function at a potentially-throwing target is
            // the [conv.fctptr] conversion, not the identity — ranked by
            // the type-based path, which already orders it below an
            // exact `noexcept` candidate (overload_fn_ptr_noexcept).
            || cands.front()->ast_node->is_noexcept != ft->is_noexcept
            || !signature_is(*cands.front()->ast_node, *ft, st)) {
            return nullptr;
        }
        if (applies) *applies = true;
        return cands.front();
    }
    if (applies) *applies = true;
    std::vector<const Declaration*> plain, specs, spec_tpl;
    for (const Declaration* d : cands) {
        if (!d->template_decl_node) {
            if (explicit_args) continue;  // f<…> names templates only
            if (signature_is(*d->ast_node, *ft, st)) plain.push_back(d);
            continue;
        }
        if (const Declaration* inst = deduce_from_target(
                *d, explicit_args, ft, st, registry, diagnostics)) {
            // The probe (no registry) gets the TEMPLATE back; it is
            // ordered below exactly like the pick, so a set that is
            // ambiguous for THIS target is not viable here (w73 r2,
            // [over.over]/4) instead of reading the first deduction.
            if (std::find(specs.begin(), specs.end(), inst) == specs.end()) {
                specs.push_back(inst);
                spec_tpl.push_back(d);
            }
        }
    }
    const Declaration* pick = nullptr;
    if (!registry && !plain.empty()) {
        // The same [over.over]/4 as the pick below: two distinct
        // entities of one signature tie.
        for (const Declaration* d : plain) {
            if (d != plain.front()
                && d->owning_scope != plain.front()->owning_scope) {
                return nullptr;
            }
        }
        return plain.front();
    }
    if (!plain.empty()) {
        // [over.over]/4. Redeclarations of one function collapse; two
        // distinct entities stay ambiguous.
        pick = plain.front();
        for (const Declaration* d : plain) {
            if (d->ast_node && d->ast_node->kind == NodeKind::FuncDef)
                pick = d;
        }
        for (const Declaration* d : plain) {
            if (d != pick && d->owning_scope != pick->owning_scope) {
                return nullptr;
            }
        }
    } else if (specs.size() == 1) {
        pick = specs.front();
    } else if (specs.size() > 1) {
        // [temp.func.order]: a unique most specialised template.
        for (std::size_t i = 0; i < specs.size(); ++i) {
            bool best = true;
            for (std::size_t j = 0; j < specs.size() && best; ++j) {
                if (i == j) continue;
                if (!is_more_specialized(*spec_tpl[i]->template_decl_node,
                                         *spec_tpl[j]->template_decl_node, st.target_info())) {
                    best = false;
                }
            }
            if (best) { pick = specs[i]; break; }
        }
        if (!pick && ambiguous) *ambiguous = true;
    }
    return pick;
}

bool select_function_by_target(SymbolTable& st, InstanceRegistry& registry,
                               Diagnostics& diagnostics, Node& operand,
                               const Node& target_type,
                               const Scope* target_scope,
                               const Scope* name_scope) {
    Node* x = w73_over_over::function_name_operand(operand);
    if (!x) return false;
    const bool unique = pin_single_non_template_function(st, operand, name_scope);
    bool ambiguous = false;
    const Declaration* pick = select_by_target_core(
        st, &registry, &diagnostics, x, target_type, target_scope,
        name_scope, nullptr, &ambiguous);
    if (!pick && ambiguous && g_record_unviable
        && g_template_body_depth == 0) {
        // [over.over]/4 — two or more specialisations and no unique
        // most specialised template: ill-formed, never a pick. Recorded
        // like a non-viable call, so it is reported only once the
        // resolve fixpoint has converged (`report_unviable_calls`).
        UnviableCall rec;
        rec.loc.line = static_cast<std::uint32_t>(x->start_loc.line);
        rec.loc.column = static_cast<std::uint32_t>(x->start_loc.column);
        const Node* nm = x->kind == NodeKind::TemplateId
            ? x->children[0].get() : x;
        std::string text = nm && nm->kind == NodeKind::QualifiedName
                               && !nm->children.empty()
                               && nm->children.back()
            ? std::string(nm->children.back()->text)
            : std::string(nm ? nm->text : std::string_view{});
        rec.message = "address of overloaded function '" + text
                      + "' is ambiguous";
        g_unviable_calls.push_back(std::move(rec));
    }
    if (!pick) return unique;
    bool changed = x->resolved_decl != pick;
    x->resolved_decl = pick;
    if (x->kind == NodeKind::TemplateId && x->children[0]
        && x->children[0]->kind == NodeKind::NameRef) {
        x->children[0]->resolved_decl = pick;
    }
    if (x->kind == NodeKind::QualifiedName && !x->children.empty()
        && x->children.back()) {
        x->children.back()->resolved_decl = pick;
    }
    if (changed) ++resolve_overloads_change_count;
    return changed;
}

// w73 — [over.match.funcs] + [over.over]/1: an argument that names an
// overload set containing a function TEMPLATE (or several functions)
// has no type of its own; at a parameter of pointer / reference to
// function type its conversion is the identity when the set has a
// member for that target, and it is not viable otherwise. Returns
// kRankExact / kRankIncompat, or kRankNotASet (-2) when the rule does
// not apply and ordinary ranking decides.
int rank_function_set_argument(const Node& arg, const Node& param_type,
                               SymbolTable& st, const Scope* param_scope,
                               const Scope* call_scope) {
    Node* x = w73_over_over::function_name_operand(const_cast<Node&>(arg));
    if (!x) return -2;
    bool applies = false;
    const Declaration* d = select_by_target_core(
        st, nullptr, nullptr, x, param_type, param_scope, call_scope,
        &applies);
    if (!applies) return -2;
    return d ? kRankExact : kRankIncompat;
}

// w73 — [temp.arg.explicit]/4 with NO target: a template-id whose
// explicit arguments (plus defaults, plus empty trailing packs where
// `allow_empty_pack`) identify a single function template
// specialisation is an lvalue for that specialisation — its type is
// the specialisation's, so an argument `print<int>` at a DEDUCED
// parameter (`std::for_each`'s `F`) deduces `void (*)(int)`, and
// `auto p = &f<int>;` is `int (*)(int)` with the pack empty.
bool pin_single_specialization(SymbolTable& st, InstanceRegistry& registry,
                               Diagnostics& diagnostics, Node& operand,
                               const Scope* scope, bool allow_empty_pack) {
    using namespace w73_over_over;
    Node* x = function_name_operand(operand);
    if (!x) return false;
    if (x->kind != NodeKind::TemplateId)
        return pin_single_non_template_function(st, operand, scope);
    const Node* explicit_args = explicit_template_args_of(*x);
    if (!explicit_args || x->children.empty() || !x->children[0]) {
        return false;
    }
    // Already a specialisation: nothing to identify.
    if (x->resolved_decl && !x->resolved_decl->template_decl_node
        && x->resolved_decl->kind == DeclKind::Function) {
        return false;
    }
    const Node* name = x->children[0].get();
    LookupRequest req;
    if (name->kind == NodeKind::NameRef) {
        req.path = {name->text};
    } else if (name->kind == NodeKind::QualifiedName) {
        for (const auto& c : name->children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
            req.path.push_back(c->text);
        }
    } else {
        return false;
    }
    req.from_scope = const_cast<Scope*>(scope ? scope : &st.root());
    req.kind = LookupKind::Ordinary;
    req.tu = name->tu_index;
    LookupResult res = lookup(st, req);
    const Declaration* pick = nullptr;
    for (const Declaration* d : res.candidates) {
        if (!is_function_like(d)) return false;
        if (!d->template_decl_node || d->is_specialization) continue;
        const Declaration* inst = deduce_from_target(
            *d, explicit_args, nullptr, st, &registry, &diagnostics,
            allow_empty_pack);
        if (!inst) continue;
        if (pick && pick != inst) return false;  // not a single one
        pick = inst;
    }
    if (!pick) return false;
    const bool changed = x->resolved_decl != pick;
    x->resolved_decl = pick;
    if (x->children[0]->kind == NodeKind::NameRef) {
        x->children[0]->resolved_decl = pick;
    }
    if (changed) ++resolve_overloads_change_count;
    return changed;
}

// w73 — the contexts that supply an [over.over] target.
void select_by_target_sites(SymbolTable& st, InstanceRegistry& registry,
                            Diagnostics& diagnostics, Node& node,
                            const Scope* here) {
    if (node.kind == NodeKind::VarDecl && node.children.size() >= 3
        && node.children[0] && node.children[2]) {
        select_function_by_target(st, registry, diagnostics,
                                  *node.children[2], *node.children[0],
                                  here, here);
        return;
    }
    // `return e;` copy-initialises the result object of the function's
    // declared return type ([stmt.return]/2). Visited from the FuncDef
    // (post-order: the body is already resolved), not descending into a
    // nested lambda or local class, whose returns have their own type.
    if (node.kind == NodeKind::FuncDef && node.children.size() >= 4
        && node.children[0]) {
        const Node& ret_t = *node.children[0];
        if (!w73_over_over::target_function_type(&ret_t, st, here,
                                                 &registry)) {
            return;
        }
        const Scope* body_scope = here;
        std::vector<Node*> work;
        for (std::size_t i = 3; i < node.children.size(); ++i) {
            if (node.children[i]) work.push_back(node.children[i].get());
        }
        while (!work.empty()) {
            Node* n = work.back();
            work.pop_back();
            if (n->kind == NodeKind::LambdaExpr
                || n->kind == NodeKind::ClassDecl
                || n->kind == NodeKind::FuncDef) {
                continue;
            }
            if (n->kind == NodeKind::ReturnStmt && !n->children.empty()
                && n->children[0]) {
                if (const Scope* s = st.scope_for(n)) body_scope = s;
                select_function_by_target(st, registry, diagnostics,
                                          *n->children[0], ret_t,
                                          here, body_scope);
                continue;
            }
            for (auto& c : n->children) {
                if (c) work.push_back(c.get());
            }
        }
        return;
    }
    // A default argument initialises its parameter ([dcl.fct.default]).
    if (node.kind == NodeKind::ParamDecl && node.children.size() >= 3
        && node.children[0] && node.children.back()) {
        select_function_by_target(st, registry, diagnostics,
                                  *node.children.back(), *node.children[0],
                                  here, here);
        return;
    }
    // [over.over]/1 — the target of an explicit type conversion
    // (`static_cast<T>(e)` and the cast notation `(T)e`, one kind).
    if (node.kind == NodeKind::NamedCast && node.children.size() >= 2
        && node.children[0]
        && node.children[1]) {
        select_function_by_target(st, registry, diagnostics,
                                  *node.children[1], *node.children[0],
                                  here, here);
        return;
    }
    if (node.kind == NodeKind::BinaryOp && node.children.size() == 2
        && node.punct_id == PunctuatorId::Assign && node.children[1]
        && w73_over_over::function_name_operand(*node.children[1])) {
        if (NodePtr lt = infer_type(*node.children[0], st, here)) {
            select_function_by_target(st, registry, diagnostics,
                                      *node.children[1], *lt, here, here);
        }
        return;
    }
    if (node.kind == NodeKind::BinaryOp && node.children.size() == 2
        && node.resolved_decl && node.resolved_decl->ast_node
        && !node.is_reversed_operands) {
        // An overloaded operator: a member takes the right operand as
        // its one parameter, a free function both operands in order.
        const Node& fd = *node.resolved_decl->ast_node;
        if ((fd.kind != NodeKind::FuncDef && fd.kind != NodeKind::FuncDecl)
            || fd.children.size() < 3 || !fd.children[2]
            || fd.children[2]->kind != NodeKind::ParamList) {
            return;
        }
        std::vector<const Node*> ptypes;
        for (const auto& pd : fd.children[2]->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.empty()) return;
            ptypes.push_back(pd->children[0].get());
        }
        // The parameter types are spelled in the operator's own scope;
        // the operand names its set at the use (w73 r2).
        const Scope* callee_scope = node.resolved_decl->owning_scope
            ? node.resolved_decl->owning_scope : here;
        const std::size_t first = ptypes.size() == 1 ? 1 : 0;
        for (std::size_t i = 0; i < ptypes.size() && first + i < 2; ++i) {
            Node* opnd = node.children[first + i].get();
            if (!opnd || !ptypes[i]
                || !w73_over_over::function_name_operand(*opnd)) {
                continue;
            }
            select_function_by_target(st, registry, diagnostics, *opnd,
                                      *ptypes[i], callee_scope, here);
        }
        return;
    }
    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2
        && node.children[1]
        && node.children[1]->kind == NodeKind::ArgList) {
        const Declaration* d = node.resolved_decl;
        if (!d || !d->ast_node) return;
        const Node& fd = *d->ast_node;
        if ((fd.kind != NodeKind::FuncDef && fd.kind != NodeKind::FuncDecl)
            || fd.children.size() < 3 || !fd.children[2]
            || fd.children[2]->kind != NodeKind::ParamList) {
            return;
        }
        // A member call's receiver is not in the ArgList.
        const Node& pl = *fd.children[2];
        std::vector<const Node*> ptypes;
        for (const auto& pd : pl.children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            if (pd->is_pack || pd->children.empty()) break;
            ptypes.push_back(pd->children[0].get());
        }
        // As for an operator: the target through the callee's scope,
        // the argument's name through the call site's (w73 r2).
        const Scope* callee_scope = d->owning_scope ? d->owning_scope : here;
        Node& args = *node.children[1];
        for (std::size_t i = 0; i < args.children.size() && i < ptypes.size();
             ++i) {
            if (!args.children[i] || !ptypes[i]) continue;
            if (!w73_over_over::function_name_operand(*args.children[i]))
                continue;
            select_function_by_target(st, registry, diagnostics,
                                      *args.children[i], *ptypes[i],
                                      callee_scope, here);
        }
    }
}

// #2194 — [over.ref]: a class arrow is an ordinary operator-> call
// followed by another arrow. Keep that call in the owned AST so the SAME
// member picker, return-type inference and lowering carry cv/category at
// every hop. Moving the receiver preserves exactly one evaluation. Consume
// known hops here; a finite chain must not spend one global resolve round
// per hop. Unknown returns wait for the next inference/instantiation round.
void resolve_arrow_receiver(SymbolTable& st, InstanceRegistry& registry,
                            Diagnostics& diagnostics, Node& access, Scope* scope) {
    if (g_template_body_depth || g_requirement_depth
        || access.arrow_chain_error != ArrowChainError::None
        || access.kind != NodeKind::MemberAccess
        || access.punct_id != PunctuatorId::Arrow
        || access.children.size() != 2 || !access.children[0]
        || !access.children[1]) return;
    std::unordered_set<const Declaration*> selected;
    std::size_t hops = 0;
    const Node* previous = access.children[0].get();
    while (previous && previous->kind == NodeKind::CallExpr
           && previous->children.size() == 2 && previous->children[0]) {
        const Node& member = *previous->children[0];
        if (member.kind != NodeKind::MemberAccess
            || member.punct_id != PunctuatorId::Dot
            || member.children.size() != 2 || !member.children[0]
            || !member.children[1] || member.children[1]->text != "operator->") break;
        if (previous->resolved_decl) selected.insert(previous->resolved_decl);
        ++hops;
        previous = member.children[0].get();
    }
    auto fail = [&](ArrowChainError error) {
        access.arrow_chain_error = error;
        ++resolve_overloads_change_count;
    };
    auto make = [&](NodeKind kind) {
        auto result = std::make_unique<Node>();
        result->kind = kind;
        result->start_loc = access.start_loc;
        result->end_loc = access.end_loc;
        result->tu_order = access.tu_order;
        result->tu_index = access.tu_index;
        return result;
    };
    for (;;) {
        NodePtr type = infer_operand_type(*access.children[0], st, scope, &registry);
        if (!type || tree_has_dependent_name_ref(*type)) return;
        const Node& object = strip_cv_ref(*type);
        if (object.kind == NodeKind::PointerType
            || !class_decl_for_type(object, st, scope, &registry)) return;
        // Growing template-specialization chains need a resource bound even
        // when every selected declaration is different.
        if (hops >= 1024) {
            fail(ArrowChainError::Limit);
            return;
        }
        auto name = make(NodeKind::NameRef);
        name->text = "operator->";
        auto member = make(NodeKind::MemberAccess);
        member->punct_id = PunctuatorId::Dot;
        member->children.push_back(std::move(access.children[0]));
        member->children.push_back(std::move(name));
        auto call = make(NodeKind::CallExpr);
        call->children.push_back(std::move(member));
        call->children.push_back(make(NodeKind::ArgList));
        access.children[0] = std::move(call);
        access.resolved_decl = nullptr;
        access.children[1]->resolved_decl = nullptr;
        Node& hop = *access.children[0];
        resolve_member_call(st, registry, diagnostics, *hop.children[0], scope,
                            *hop.children[1]);
        hop.resolved_decl = hop.children[0]->children[1]->resolved_decl;
        ++resolve_overloads_change_count;
        ++hops;
        if (!hop.resolved_decl) return;
        if (!selected.insert(hop.resolved_decl).second) {
            fail(ArrowChainError::Cycle);
            return;
        }
    }
}

// #2235 review — a closure class written inside a template: its scope
// chain, or the `lambda_enclosing` edge back to the block the lambda was
// written in, reaches a template's parameter scope.
bool closure_inside_template(const Scope* s) {
    for (; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams) return true;
        if (s->lambda_enclosing && closure_inside_template(s->lambda_enclosing)) {
            return true;
        }
    }
    return false;
}

// #1931 — [stmt.ranged]/1.3 (as amended by P0962R1, a DR).
// `desugar_range_for` (which runs before any type is known) always
// spells the begin/end of a class range as the member calls
// `__range_K.begin()` / `__range_K.end()`. Once the range's class is
// proven, the standard picks between the two forms:
//   * class member access lookup finds a member NAMED `begin` AND one
//     named `end` (any kind, viable or not, own or inherited) → the
//     member calls stand;
//   * otherwise — neither, or only one of the two (a data member
//     `int begin;` alone included) → `begin(__range_K)` /
//     `end(__range_K)`, looked up by ADL ONLY (associated namespaces
//     and classes; ordinary unqualified lookup does not take part —
//     `is_adl_only`).
// Arrays never reach here (`rewrite_array_range_fors` turned them into
// pointer arithmetic). `name` receives `begin` / `end` for a synthesized
// range-for call, and the receiver must be the `__range_` variable the
// desugar declared (a reserved identifier, the recogniser
// `rewrite_array_range_fors` already uses).
bool range_for_member_call(const Node& call, std::string_view& name) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2) {
        return false;
    }
    const Node* callee = call.children[0].get();
    const Node* args = call.children[1].get();
    if (!callee || !args || callee->kind != NodeKind::MemberAccess
        || callee->punct_id != PunctuatorId::Dot
        || callee->children.size() != 2
        || args->kind != NodeKind::ArgList || !args->children.empty()) {
        return false;
    }
    const Node* recv = callee->children[0].get();
    const Node* mem = callee->children[1].get();
    if (!recv || !mem || recv->kind != NodeKind::NameRef
        || mem->kind != NodeKind::NameRef) {
        return false;
    }
    if (recv->text.substr(0, 8) != "__range_") return false;
    if (mem->text != "begin" && mem->text != "end") return false;
    name = mem->text;
    return true;
}

// The range-for call `rewrite_range_for_to_adl` rewrote during the
// current visit of its CallExpr; read (and cleared) by the enclosing
// `auto __it_K` / `auto __end_K` VarDecl, visited right after it.
thread_local const Node* g_range_for_rewritten_call = nullptr;

// #1931 — the synthesized `auto __it_K = …` / `auto __end_K = …` whose
// initialiser was just rewritten may already carry a type deduced from
// the MEMBER form (a resolve_auto round can run between the desugar and
// the round that proves the class): `int begin;` beside free begin/end
// stamped `int __it_K`. Re-open the slot to a bare `auto` so the next
// resolve_auto round deduces it from the ADL call.
void reopen_range_for_auto_slot(Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 3) return;
    if (!g_range_for_rewritten_call
        || vd.children[2].get() != g_range_for_rewritten_call) {
        return;
    }
    g_range_for_rewritten_call = nullptr;
    Node* nm = vd.children[1].get();
    if (!nm || nm->kind != NodeKind::NameRef
        || (nm->text.substr(0, 5) != "__it_"
            && nm->text.substr(0, 6) != "__end_")) {
        return;
    }
    Node* ty = vd.children[0].get();
    if (!ty || (ty->kind == NodeKind::BuiltinType
                && ty->keyword_id == KeywordId::Auto)) {
        return;
    }
    auto fresh = std::make_unique<Node>();
    fresh->kind = NodeKind::BuiltinType;
    fresh->keyword_id = KeywordId::Auto;
    fresh->start_loc = ty->start_loc;
    fresh->end_loc = ty->end_loc;
    fresh->tu_order = ty->tu_order;
    fresh->tu_index = ty->tu_index;
    vd.children[0] = std::move(fresh);
}

enum class MemberNamed { No, Yes, Unknown };

// Does the class whose member scope is `class_scope` have a member named
// `name` ([stmt.ranged]/1.3 "class member access lookup finds at least
// one declaration")? `Unknown` when the base walk cannot decide (a
// dependent or unresolved base) or is ambiguous.
MemberNamed class_member_named(const Scope* class_scope,
                               std::string_view name) {
    std::vector<Declaration*> found;
    class_own_member_set(class_scope, name, found);
    if (!found.empty()) return MemberNamed::Yes;
    const Declaration* cls = class_scope->owning_decl;
    if (!cls || cls->bases.empty()) return MemberNamed::No;
    bool ambiguous = false;
    bool undecided = false;
    collect_class_base_members(cls, name, found, ambiguous, &undecided);
    if (ambiguous || undecided) return MemberNamed::Unknown;
    return found.empty() ? MemberNamed::No : MemberNamed::Yes;
}

// Is `class_scope` a class nested (at any depth) inside a class template
// — its primary, an instance, or a specialization? Then its member set
// is NOT authoritative: an explicit specialization of the member class
// (`template<> struct O<int>::In { … begin() … };`) can declare other
// members, and cpplet does not yet apply one to the instance (#2162).
// Reading the primary's set there turned a loud "method not found" into
// a silent call of the free `begin`, so such a class is never proven.
bool nested_in_class_template(const Scope* class_scope) {
    for (const Scope* q = class_scope ? class_scope->parent : nullptr; q;
         q = q->parent) {
        if (q->kind == ScopeKind::TemplateParams) return true;
        if (q->kind != ScopeKind::Class) continue;
        const Declaration* d = q->owning_decl;
        if (d && (d->is_template || d->is_specialization
                  || d->specialization_of)) {
            return true;
        }
    }
    return false;
}

// The class scope of a range-for receiver proven from the receiver's
// TYPE PIN rather than by name: `auto r = ns::make();` deduces a bare
// `R` pinned where `make` was declared, a name that is not visible from
// the loop (no `using ns::R;`), so `resolve_member_call`'s by-name
// lookup from the use site bails before it reports a class. A pinned
// non-template class Declaration IS the identity of the type (the
// #1367 / #1136 argument), and an alias pin is followed through its
// target's pin; a template-id (and any unpinned hop) is left to
// `resolve_member_call`, which reads the INSTANCE scope.
const Scope* range_class_from_type_pin(SymbolTable& st,
                                       InstanceRegistry& registry,
                                       const Node& recv, Scope* scope) {
    NodePtr t = infer_operand_type(recv, st, scope, &registry);
    if (!t) return nullptr;
    const Node* base = &strip_cv_ref(*t);
    const Declaration* pin = nullptr;
    // A pinned alias (`using RA = ns::R;` / `typedef ns::R RT;`) is
    // followed through its own target's pin, bounded; an unpinned hop
    // gives up.
    for (int hop = 0; hop < 8; ++hop) {
        pin = base->resolved_decl;
        if (base->kind == NodeKind::QualifiedName) {
            if (!pin && !base->children.empty() && base->children.back()) {
                pin = base->children.back()->resolved_decl;
            }
        } else if (base->kind != NodeKind::NameRef) {
            return nullptr;
        }
        if (!pin || pin->kind != DeclKind::Type || pin->introduced_scope
            || !pin->ast_node) {
            break;
        }
        const Node* tgt = ast_helpers::alias_target_of(*pin->ast_node);
        if (!tgt) return nullptr;
        base = &strip_cv_ref(*tgt);
    }
    if (!pin || pin->kind != DeclKind::Type || pin->is_template
        || !pin->introduced_scope
        || pin->introduced_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    return pin->introduced_scope;
}

// Rewrite `__range_K.<name>()` into the ADL-only `<name>(__range_K)`
// unless the receiver class has members named both `begin` and `end`.
// Refuses — leaving the member call, and with it the IR's loud "method
// not found" or the member it already pinned — when either answer is
// undecidable, when the class sits inside a class template, and when
// ADL finds no function of that name at all, so a range with no begin
// anywhere is diagnosed where it always was.
bool rewrite_range_for_to_adl(SymbolTable& st, InstanceRegistry& registry,
                              Node& call, const Scope* class_scope,
                              Scope* scope) {
    if (!class_scope || nested_in_class_template(class_scope)) return false;
    const MemberNamed b = class_member_named(class_scope, "begin");
    const MemberNamed e = class_member_named(class_scope, "end");
    if (b == MemberNamed::Unknown || e == MemberNamed::Unknown) return false;
    if (b == MemberNamed::Yes && e == MemberNamed::Yes) return false;
    Node& access = *call.children[0];
    const std::string_view name = access.children[1]->text;
    {
        std::vector<const Node*> args_v{access.children[0].get()};
        auto assoc = associated_entities(args_v, st, scope, &registry);
        if (adl_lookup_functions(name, assoc.namespaces, assoc.classes)
                .empty()) {
            return false;
        }
    }
    g_range_for_rewritten_call = &call;
    NodePtr fn = std::move(access.children[1]);
    fn->resolved_decl = nullptr;
    fn->is_adl_only = true;
    NodePtr recv = std::move(access.children[0]);
    call.children[1]->children.push_back(std::move(recv));
    call.children[0] = std::move(fn);
    call.resolved_decl = nullptr;
    return true;
}

void walk(SymbolTable& st,
          InstanceRegistry& registry,
          Diagnostics& diagnostics,
          Node& node, Scope* current) {
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;

    // Post-order: resolve children first so chained operators
    // (`a << b << c`) and nested calls have inner `resolved_decl`
    // available when `infer_type` queries the outer's operands.
    //
    // #1394 — a `TemplateDecl` wrapper means everything below it is a
    // PRIMARY body: its calls are ranked against parameters that have
    // no arguments yet, so the viability verdict must stay silent
    // there. Instance bodies are separate trees in the registry and
    // carry no such wrapper, but they are not judged either — their
    // walk runs with recording DISARMED (`resolve_one_instance_tree`,
    // eager instantiation vs [temp.inst]/3, #1398).
    const bool tpl_wrapper = (node.kind == NodeKind::TemplateDecl);
    if (tpl_wrapper) ++g_template_body_depth;
    const bool decltype_operand = node.kind == NodeKind::DecltypeExpr;
    if (decltype_operand) ++g_decltype_depth;
    const bool requirement = node.kind == NodeKind::RequiresExpr;
    if (requirement) ++g_requirement_depth;
    const bool mute = node.kind == NodeKind::LambdaExpr
        || (node.kind == NodeKind::ClassDecl
            && node.lambda_pointer_conversion
                   != LambdaPointerConversion::NotClosure
            && closure_inside_template(here));
    if (mute) ++g_verdict_mute_depth;
    for (auto& c : node.children) {
        walk(st, registry, diagnostics, *c, here);
    }
    resolve_arrow_receiver(st, registry, diagnostics, node, here);
    if (tpl_wrapper) --g_template_body_depth;
    if (requirement) --g_requirement_depth;
    if (decltype_operand) --g_decltype_depth;
    if (mute) --g_verdict_mute_depth;

    // Address-taking and target-free expression contexts can identify a
    // redeclared ordinary function before auto/decltype inference runs.
    if ((node.kind == NodeKind::UnaryOp && node.punct_id == PunctuatorId::Amp)
        || node.kind == NodeKind::ReturnStmt || node.kind == NodeKind::DecltypeExpr) {
        if (node.children.size() == 1 && node.children[0])
            pin_single_non_template_function(st, *node.children[0], here);
    }

    // UDLs: any literal kind may carry a `ud_suffix`.
    if (!node.ud_suffix.empty()
        && (node.kind == NodeKind::IntegerLit
            || node.kind == NodeKind::FloatLit
            || node.kind == NodeKind::StringLit
            || node.kind == NodeKind::CharLit)) {
        const Declaration* before = node.resolved_decl;
        resolve_udl(st, registry, diagnostics, node, here);
        // #2214: the lexer formerly rejected every overflowing integer.
        // Only a proven raw/pack protocol may defer that lexical failure;
        // it cannot disappear in an unused template or a requires expression.
        if (node.literal_magnitude_overflow && g_record_unviable) {
            const char* error = numeric_literal_operator_error(node, st, here);
            if (error || !node.resolved_decl) {
                UnviableCall record;
                record.loc.line = static_cast<std::uint32_t>(node.start_loc.line);
                record.loc.column = static_cast<std::uint32_t>(node.start_loc.column);
                record.message = error ? error
                    : "integer user-defined literal requires a raw or template literal operator";
                g_unviable_calls.push_back(std::move(record));
            }
        }
        // #2207: this pin can be the only progress that makes a pending
        // auto initializer inferable. Keep the next auto hop reachable.
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    }

    // w73 — an argument template-id that identifies ONE specialisation
    // has that specialisation's type before the call is ranked.
    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2
        && node.children[1]
        && node.children[1]->kind == NodeKind::ArgList) {
        for (auto& a : node.children[1]->children) {
            if (a) {
                pin_single_specialization(st, registry, diagnostics, *a,
                                          here, /*allow_empty_pack=*/false);
            }
        }
    }
    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2) {
        Node& callee = *node.children[0];
        const Node& args = *node.children[1];
        const Declaration* before = node.resolved_decl;
        std::string_view range_fn;
        const Scope* range_class = nullptr;
        const bool range_for_call = callee.kind == NodeKind::MemberAccess
            && range_for_member_call(node, range_fn);
        if (callee.kind == NodeKind::MemberAccess) {
            resolve_member_call(st, registry, diagnostics, callee, here, args,
                                range_for_call ? &range_class : nullptr);
        }
        if (range_for_call && !range_class) {
            range_class = range_class_from_type_pin(
                st, registry, *callee.children[0], here);
        }
        if (range_for_call && range_class
            && rewrite_range_for_to_adl(st, registry, node, range_class,
                                        here)) {
            // #1931 — `callee` / `args` no longer name the live children.
            Node& fn = *node.children[0];
            resolve_callee(st, registry, diagnostics, fn, here,
                           *node.children[1]);
            node.resolved_decl = fn.resolved_decl;
            ++resolve_overloads_change_count;
        } else if (callee.kind == NodeKind::MemberAccess) {
            // Mirror the resolution onto the CallExpr so `infer_type`
            // reads the picked function's return type uniformly via
            // `expr.resolved_decl`. Chained calls (`a.foo().bar()`)
            // depend on this when bar()'s receiver is foo()'s result.
            if (callee.children.size() == 2) {
                node.resolved_decl = callee.children[1]->resolved_decl;
            }
        } else if (callee.kind == NodeKind::CallExpr
                    || callee.kind == NodeKind::LambdaExpr
                    || callee.kind == NodeKind::ParenExpr
                    || callee.kind == NodeKind::NamedCast
                    || callee.kind == NodeKind::CastExpr) {
            resolve_object_expression_call(st, registry, diagnostics,
                                           node, callee, here, args);
            // #1940 — an object of class type called through its
            // `operator()`; the callee's own pin (the class of a
            // functional cast, the function of a call result) never
            // describes the outer call. This also holds when the result
            // is a function pointer (#2381): it has no operator() pin.
        } else {
            resolve_callee(st, registry, diagnostics, callee, here, args);
            if (callee.resolved_decl) {
                node.resolved_decl = callee.resolved_decl;
            }
        }
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::BinaryOp && node.children.size() == 2) {
        std::vector<const Node*> args = {
            node.children[0].get(), node.children[1].get()
        };
        const Declaration* before = node.resolved_decl;
        OperandTypeMemoScope operand_memo(node);  // time7
        if (!before
            && operand_provably_non_class(*node.children[0], st, here,
                                          &registry)
            && operand_provably_non_class(*node.children[1], st, here,
                                          &registry)) {
            // Built-in operator ([over.match.oper]/1): nothing to pick.
            ++g_builtin_binops;
        } else {
            resolve_operator(st, registry, diagnostics, node, here, args,
                              op_name_for_punct(node.punct_id));
        }
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::CommaExpr
                && node.children.size() >= 2) {
        resolve_comma_operators(st, registry, diagnostics, node, here);
    } else if (node.kind == NodeKind::UnaryOp && node.children.size() == 1) {
        std::vector<const Node*> args = {node.children[0].get()};
        const Declaration* before = node.resolved_decl;
        resolve_operator(st, registry, diagnostics, node, here, args,
                          op_name_for_punct(node.punct_id));
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::PostfixUnaryOp
                && node.children.size() == 1) {
        // C++ postfix `a++` / `a--` carry a dummy `int` parameter
        // that distinguishes them from the prefix form (which is
        // unary). Build a stack-local IntegerLit so the picker
        // matches against the 2-param signature.
        Node dummy;
        dummy.kind = NodeKind::IntegerLit;
        std::vector<const Node*> args = {node.children[0].get(), &dummy};
        const Declaration* before = node.resolved_decl;
        resolve_operator(st, registry, diagnostics, node, here, args,
                          op_name_for_punct(node.punct_id));
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::SubscriptExpr
                && node.children.size() == 2) {
        std::vector<const Node*> args = {
            node.children[0].get(), node.children[1].get()
        };
        const Declaration* before = node.resolved_decl;
        resolve_operator(st, registry, diagnostics, node, here, args, "operator[]");
        if (!before && node.resolved_decl) ++resolve_overloads_change_count;
    } else if (node.kind == NodeKind::VarDecl) {
        reopen_range_for_auto_slot(node);
        // CB-170 — seed member-template ctor instances into the
        // registry during semantics so their bodies get scanned by the
        // following `instantiate_all` (materialising nested templates
        // like `new H<T>`).
        maybe_instantiate_template_ctor(st, registry, diagnostics, node, here);
    }
    // w73 — [over.over] targets: an initialiser, an argument at a
    // function-pointer parameter of the selected callee, the right
    // operand of an assignment to a function pointer.
    select_by_target_sites(st, registry, diagnostics, node, here);
}

// Yield the param-type slot at position `i` from a ctor/method
// Declaration. CtorDef/CtorDecl shape is `(NameRef, ParamList)` —
// ParamList sits at children[1], not children[2] like FuncDef.
// Returns null when the shape doesn't match or position is OOB.
const Node* ctor_param_type_at(const Declaration& decl, std::size_t i) {
    if (!decl.ast_node) return nullptr;
    const Node& d = *decl.ast_node;
    std::size_t pl_idx = SIZE_MAX;
    if (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) {
        if (d.children.size() >= 2) pl_idx = 1;
    } else if (d.kind == NodeKind::FuncDef
                || d.kind == NodeKind::FuncDecl) {
        if (d.children.size() >= 3) pl_idx = 2;
    }
    if (pl_idx == SIZE_MAX) return nullptr;
    const Node& pl = *d.children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return nullptr;
    std::size_t cur = 0;
    for (const auto& c : pl.children) {
        if (!c || c->kind != NodeKind::ParamDecl) continue;
        if (cur == i) {
            if (c->children.empty()) return nullptr;
            return c->children[0].get();
        }
        ++cur;
    }
    return nullptr;
}

// Count user-declared ParamDecls on a ctor/method. Used to compare
// against the intrinsic's arg count without dragging in pack-expansion
// logic (constructibility probes don't pass parameter packs).
std::size_t ctor_param_count(const Declaration& decl) {
    if (!decl.ast_node) return 0;
    const Node& d = *decl.ast_node;
    std::size_t pl_idx = SIZE_MAX;
    if (d.kind == NodeKind::CtorDef || d.kind == NodeKind::CtorDecl) {
        if (d.children.size() >= 2) pl_idx = 1;
    } else if (d.kind == NodeKind::FuncDef
                || d.kind == NodeKind::FuncDecl) {
        if (d.children.size() >= 3) pl_idx = 2;
    }
    if (pl_idx == SIZE_MAX) return 0;
    const Node& pl = *d.children[pl_idx];
    std::size_t n = 0;
    for (const auto& c : pl.children) {
        if (c && c->kind == NodeKind::ParamDecl) ++n;
    }
    return n;
}

// Strip top-level reference wrappers (`T&` / `T&&`) and qualified
// (`const T`) — the constructibility / assignability probes work on
// the underlying type. Standard `is_constructible<T&, U>` etc. has
// subtler reference-bind rules that we approximate by treating `T&`
// as `T` here.
const Node* unwrap_type_for_probe(const Node* t) {
    int alias_hops = 0;
    while (t) {
        if (alias_hops < 16) {
            if (const Node* alias = value_category::alias_hop_through_pin(t)) {
                ++alias_hops;
                t = alias;
                continue;
            }
        }
        if (t->kind == NodeKind::ReferenceType
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::QualifiedType
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        break;
    }
    return t;
}

// The class-BODY scope of a possibly-templated class Declaration: a
// class template's `introduced_scope` is its TemplateParams scope,
// with the members one level down (same descent as the member-lookup
// path above). Used by the deleted-member scan so `Box<int>` sees the
// ctors of `template<class T> struct Box`.
Scope* probe_class_body_scope(const Declaration& cls) {
    Scope* s = cls.introduced_scope;
    if (!s || s->kind != ScopeKind::TemplateParams) return s;
    for (Scope* c : s->children) {
        if (c && c->kind == ScopeKind::Class) return c;
    }
    return s;
}

// Leaf identifier of a type-name shape (`ns::Box<int>` → `Box`).
// Used to recognise a copy/move parameter spelled with the injected
// class name: inside `template<class T> struct Box`, the copy ctor's
// parameter is `const Box&`, which does not conversion_rank against
// the `Box<int>` the trait was asked about.
std::string_view probe_leaf_name(const Node& t) {
    const Node* cur = &t;
    if (cur->kind == NodeKind::TemplateId && !cur->children.empty()) {
        cur = cur->children[0].get();
    }
    if (!cur) return {};
    if (cur->kind == NodeKind::QualifiedName) {
        std::string_view leaf;
        for (const auto& c : cur->children) {
            if (c && c->kind == NodeKind::NameRef) leaf = c->text;
        }
        return leaf;
    }
    if (cur->kind == NodeKind::NameRef) return cur->text;
    return {};
}

// Resolve a type-name shape (NameRef / QualifiedName / TemplateId) to
// the Declaration of the class it names. Prefers the cached
// `Node::resolved_decl` from `mark_dependent_names` so we don't need
// a scope cursor here — the intrinsic-fold caller often invokes us
// with `scope == nullptr`. Falls back to ordinary lookup when the
// cache isn't populated.
const Declaration* probe_resolve_class_decl(const Node& name_node,
                                             SymbolTable& st,
                                             const Scope* scope) {
    const Node* target = &name_node;
    if (target->kind == NodeKind::TemplateId
        && !target->children.empty()) {
        target = target->children[0].get();
    }
    if (!target) return nullptr;
    // Phase-1 cache fast path.
    if (target->resolved_decl
        && target->resolved_decl->kind == DeclKind::Type) {
        return target->resolved_decl;
    }
    std::vector<std::string_view> path;
    if (target->kind == NodeKind::NameRef) {
        path.push_back(target->text);
    } else if (target->kind == NodeKind::QualifiedName) {
        for (const auto& c : target->children) {
            if (!c || c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    if (!scope) return nullptr;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    if (res.candidates.size() != 1) return nullptr;
    const Declaration* d = res.candidates.front();
    if (d->kind != DeclKind::Type) return nullptr;
    return d;
}

// True if `ctor` is "trivial enough" for the trivially-constructible
// answer: compiler-generated (defaulted) or empty user-written body.
// cpplet doesn't model "trivial" precisely; this gives a reasonable
// approximation that's monotone (a hand-written ctor body always
// reports non-trivial).
bool ctor_looks_trivial(const Declaration& decl) {
    if (!decl.ast_node) return true;
    const Node& d = *decl.ast_node;
    if (d.kind == NodeKind::CtorDef) {
        // Trivial only when defaulted (e.g. `T() = default;` — wraps
        // through CtorDecl path) or body Block has no children.
        // Plain `CtorDef` always carries a body block, so report
        // non-trivial.
        return false;
    }
    if (d.kind == NodeKind::CtorDecl) {
        // CtorDecl can be `T() = default;` (`is_defaulted = true`)
        // which is trivial, or `T();` declaration-only which we treat
        // as trivial too (no observed body).
        return true;
    }
    if (d.kind == NodeKind::FuncDef) return false;
    return true;
}

// Deleted-candidate bookkeeping for the constructibility /
// assignability probes.
//
// [dcl.fct.def.delete]/2: a deleted function still takes part in
// overload resolution — it is only the *selection* of it that makes
// the program ill-formed. So a trait may neither skip a deleted
// candidate (that would report the runner-up and answer a wrong
// `true`) nor let one match answer `true`. Rank the whole candidate
// set instead and compare the best deleted score against the best
// usable one: lower score = better match, and a deleted candidate
// only decides when it beats every usable one outright (a tie means
// the usable candidate is at least as good — the move-only shape
// `T& operator=(T&&); T& operator=(const T&) = delete;` relies on
// this, since `unwrap_type_for_probe` erases the ref/cv difference
// the real tiebreak would use).
constexpr int kProbeNoMatch = 1 << 30;

struct ProbeCandidates {
    int best_usable = kProbeNoMatch;
    int best_deleted = kProbeNoMatch;

    void add(int score, bool deleted) {
        int& slot = deleted ? best_deleted : best_usable;
        if (score < slot) slot = score;
    }
    bool has_usable() const { return best_usable != kProbeNoMatch; }
    bool deleted_wins() const {
        return best_deleted != kProbeNoMatch && best_deleted < best_usable;
    }
};

// Try `T(args...)` constructibility. Built-in / pointer / reference
// `T` handle via conversion_rank. Class `T` walks ctors. Aggregate
// classes (no user-written ctors) accept empty args (default-init).
bool probe_construct(const Node& target_type,
                      const std::vector<const Node*>& arg_types,
                      SymbolTable& st,
                      const Scope* scope,
                      bool require_trivial,
                      bool require_nothrow,
                      bool copy_init, bool* usable_copy = nullptr) {
    const Node* t = unwrap_type_for_probe(&target_type);
    if (!t) return false;

    // Non-class targets: built-in / pointer (after unwrap, references
    // already peeled). Single-arg conversion-rank check; empty args
    // accepted as default-init (built-ins are trivially default-
    // constructible, as are pointers — zero-init).
    if (t->kind == NodeKind::BuiltinType
        || t->kind == NodeKind::PointerType
        || t->kind == NodeKind::ArrayType) {
        if (arg_types.empty()) {
            // Trivial-construction of non-class types always holds;
            // built-ins / pointers are nothrow.
            return true;
        }
        if (arg_types.size() != 1) return false;
        const Node* src = unwrap_type_for_probe(arg_types[0]);
        if (!src) return false;
        int r = conversion_rank(*src, *t, st, scope, scope,
                                  /*allow_udc=*/false,
                                  refbind::Category::Unknown);   // probe types
        if (r == kRankIncompat) return false;
        // Built-in conversions are trivial and nothrow.
        return true;
    }

    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return false;
    }

    // Class target: enumerate ctors.
    const Declaration* cls_decl = probe_resolve_class_decl(*t, st, scope);
    if (!cls_decl || !cls_decl->introduced_scope) {
        // Type alias to a built-in or unresolved — empty args
        // succeed under default-init.
        return arg_types.empty();
    }
    if (cls_decl->ast_node
        && cls_decl->ast_node->kind != NodeKind::ClassDecl) {
        // Type alias (UsingAliasDecl / TypedefDecl) — we can't see
        // through to the aliased type from here. Accept empty args.
        return arg_types.empty();
    }
    Scope* cls_scope = probe_class_body_scope(*cls_decl);
    const auto* ctors = cls_scope->find_direct(cls_decl->name);

    // Implicit copy / move ctor: a single argument of the same class
    // type always constructs, unless a user-declared copy/move ctor
    // that is `= delete`d wins the match. We accept it before walking
    // user-declared ctors so structs with a user-written non-copy ctor
    // still report constructible from their own type.
    // Trivial/nothrow probes must NOT short-circuit
    // past a user-declared copy/move ctor (#341): one exists → it
    // decides; none → the implicit copy is trivial and noexcept.
    // The source type is read UNWRAPPED here: `is_copy_constructible`
    // asks `__is_constructible(T, const T&)` and
    // `is_move_constructible` asks `__is_constructible(T, T&&)`, so a
    // raw-node compare would send both down the general ctor walk,
    // where no candidate models the implicit copy (a class with any
    // user-written ctor then reported NOT copy-constructible). The
    // ref/const spelling is not lost — `probe_bind_score` below reads
    // it off the original node.
    if (arg_types.size() == 1 && arg_types[0]) {
        const Node* src_named = unwrap_type_for_probe(arg_types[0]);
        const Declaration* src_cls = src_named
            ? probe_resolve_class_decl(*src_named, st, scope)
            : nullptr;
        // A copy-initialisation from a DERIVED class (the by-value
        // slice, [dcl.init]/17.6.2) runs the same pick: the caller has
        // already proved the base accessible and unambiguous.
        if (src_cls == cls_decl
            || (src_cls && semantics::derived_to_base_convertible(src_cls, cls_decl))) {
            // Same-class ctor set, ranked with deletion in view. An
            // outright-winning `= delete`d copy/move ctor makes the
            // type non-constructible from its own type.
            ProbeCandidates same_cls;
            const ProbeRefShape arg_shape =
                probe_ref_shape(*arg_types[0]);
            Scope* body = probe_class_body_scope(*cls_decl);
            const auto* same_cls_ctors =
                body ? body->find_direct(cls_decl->name) : ctors;
            bool user_copy_ctor = false, user_move = false;
            const Declaration* best_copy = nullptr;
            bool copy_tied = false;
            // A copy / move CONSTRUCTOR is declared, so no implicit
            // one stands in when none of the declared ones takes the
            // source ([class.copy.ctor]/6, /8). `user_move` may also be
            // set by a move assignment below; this one may not.
            bool declared_copy_or_move_ctor = false;
            if (same_cls_ctors) {
                for (Declaration* ctor : *same_cls_ctors) {
                    if (!ctor || !ctor->ast_node) continue;
                    if (ctor->is_compiler_builtin) continue;
                    if (ctor->ast_node->kind != NodeKind::CtorDecl
                        && ctor->ast_node->kind != NodeKind::CtorDef) {
                        continue;
                    }
                    // Only a ctor callable with one argument can take
                    // the source — and only such a ctor is a copy /
                    // move constructor ([class.copy.ctor]/1-2: every
                    // parameter after the first defaulted, so
                    // `T(const T&, int = 0)` is one, `T(const T&, int)`
                    // is not). The declared-special-member reading
                    // below and the candidate set share this filter.
                    if (!callable_with_one_arg(*ctor)) continue;
                    // Which special members the class DECLARES
                    // ([class.copy.ctor]/1-3).
                    if (const Node* p0 = ctor_param_type_at(*ctor, 0)) {
                        const Node* d0 = unwrap_type_for_probe(p0);
                        const ProbeRefShape s0 = probe_ref_shape(*p0);
                        if (d0 && s0.is_ref
                            && (probe_leaf_name(*d0) == cls_decl->name
                                || probe_resolve_class_decl(*d0, st, scope)
                                       == cls_decl)) {
                            if (s0.is_rvalue_ref) user_move = true;
                            else user_copy_ctor = true;
                            declared_copy_or_move_ctor = true;
                        }
                    }
                    const Node* pt = ctor_param_type_at(*ctor, 0);
                    const Node* dst = pt ? unwrap_type_for_probe(pt)
                                         : nullptr;
                    if (!dst || !src_named) continue;
                    // Viability via conversion_rank (it answers
                    // without a scope cursor, which
                    // probe_resolve_class_decl cannot), then the
                    // copy-vs-move tiebreak the unwrapped rank erases.
                    int cr = conversion_rank(*src_named, *dst, st, scope,
                                              ctor->owning_scope,
                                              /*allow_udc=*/false,
                                              refbind::Category::Unknown);
                    if (cr == kRankIncompat) {
                        // Injected-class-name parameter of a class
                        // template (`Box(const Box&)` probed as
                        // `Box<int>`) — same class, exact match.
                        if (probe_leaf_name(*dst) != cls_decl->name) {
                            continue;
                        }
                        cr = kRankExact;
                    }
                    int b = probe_bind_score(probe_ref_shape(*pt),
                                              arg_shape);
                    if (b < 0) continue;
                    // [over.match.ctor]/1: a copy-initialisation
                    // considers only CONVERTING constructors; an
                    // explicit one is not a candidate at all.
                    if (copy_init && ctor->is_explicit) continue;
                    if (!ctor->is_deleted) {
                        if (cr + b < same_cls.best_usable) {
                            best_copy = ctor;
                            copy_tied = false;
                        } else if (cr + b == same_cls.best_usable) copy_tied = true;
                    }
                    same_cls.add(cr + b, ctor->is_deleted);
                }
            }
            // [class.copy.ctor]/6: a class that declares a move
            // constructor or a move assignment operator, and no copy
            // constructor, has its implicit copy constructor
            // (`T(const T&)`) DEFINED AS DELETED — it still takes part
            // in the choice (#1939: `is_convertible<M&, M>` false for a
            // move-only class, as `is_copy_constructible<M>`).
            if (!user_move && body) {
                if (const auto* assigns = body->find_direct("operator=")) {
                    for (const Declaration* a : *assigns) {
                        if (!a || !a->ast_node || a->is_compiler_builtin) {
                            continue;
                        }
                        if (ctor_param_count(*a) != 1) continue;
                        const Node* pt = ctor_param_type_at(*a, 0);
                        if (!pt || !probe_ref_shape(*pt).is_rvalue_ref) continue;
                        const Node* dst = unwrap_type_for_probe(pt);
                        if (dst && (probe_leaf_name(*dst) == cls_decl->name
                                    || probe_resolve_class_decl(*dst, st, scope)
                                           == cls_decl)) {
                            user_move = true;
                            break;
                        }
                    }
                }
            }
            if (user_move && !user_copy_ctor) {
                ProbeRefShape implicit_copy;
                implicit_copy.is_ref = true;
                implicit_copy.is_const = true;
                const int b = probe_bind_score(implicit_copy, arg_shape);
                if (b >= 0) same_cls.add(kRankExact + b, /*deleted=*/true);
            }
            if (same_cls.deleted_wins()) return false;
            // Copy-initialisation that no converting copy / move
            // constructor takes (an explicit or a non-const `T(T&)` one
            // only): ill-formed.
            if (copy_init && declared_copy_or_move_ctor
                && !same_cls.has_usable()) {
                return false;
            }
            if (usable_copy && body && !copy_tied) {
                // A successful permissive trait probe is not a proof that
                // an unevaluated call may initialize its by-value parameter.
                // Access and implicitly deleted subobject operations must be
                // known too. Unmodelled class-valued subobjects defer the type
                // answer; they must never turn an invalid default into valid.
                bool known = !best_copy || best_copy->access == Declaration::Access::Public
                    || best_copy->access == Declaration::Access::Unspecified;
                const bool user_body = best_copy && best_copy->ast_node
                    && !best_copy->ast_node->is_defaulted;
                if (!user_body && !cls_decl->bases.empty()) known = false;
                for (const auto& bucket : body->by_name) {
                    for (const Declaration* member : bucket.second) {
                        if (!member || !member->ast_node || member->owning_scope != body) continue;
                        const Node& n = *member->ast_node;
                        if ((n.kind == NodeKind::DtorDecl || n.kind == NodeKind::DtorDef)
                            && (member->is_deleted || member->access == Declaration::Access::Private
                                || member->access == Declaration::Access::Protected)) known = false;
                        if (user_body || member->kind != DeclKind::Variable
                            || member->is_static_member || n.children.empty()) continue;
                        const Node* type = peel_type_alias_chain(n.children[0].get(), st,
                            body, st.instance_registry());
                        for (int depth = 0; type && depth < 16; ++depth) {
                            type = ast_helpers::peel_cv(type);
                            if (!type || type->kind != NodeKind::ArrayType) break;
                            type = type->children.empty() ? nullptr : type->children[0].get();
                        }
                        if (!type) { known = false; continue; }
                        if (type->kind == NodeKind::ReferenceType) {
                            if (type->punct_id == PunctuatorId::LogicalAnd) known = false;
                        } else if (type->kind != NodeKind::BuiltinType
                            && type->kind != NodeKind::PointerType
                            && type->kind != NodeKind::MemberPointerType) known = false;
                    }
                }
                *usable_copy = known;
            }
            if (!require_trivial && !require_nothrow) return true;
            bool found_user_copy = false;
            bool copy_ok = true;
            if (ctors) {
                for (Declaration* ctor : *ctors) {
                    if (!ctor || !ctor->ast_node) continue;
                    if (ctor->ast_node->kind != NodeKind::CtorDecl
                        && ctor->ast_node->kind != NodeKind::CtorDef) {
                        continue;
                    }
                    if (!callable_with_one_arg(*ctor)) continue;
                    const Node* pt = ctor_param_type_at(*ctor, 0);
                    const Node* dst = pt ? unwrap_type_for_probe(pt)
                                         : nullptr;
                    if (!dst
                        || probe_resolve_class_decl(*dst, st, scope)
                               != cls_decl) {
                        continue;
                    }
                    found_user_copy = true;
                    if (require_trivial && !ctor_looks_trivial(*ctor)) {
                        copy_ok = false;
                    }
                    if (require_nothrow
                        && !ctor->ast_node->is_noexcept) {
                        copy_ok = false;
                    }
                }
            }
            return found_user_copy ? copy_ok : true;
        }
    }

    // No user-written ctors → aggregate-init / default-init.
    if (!ctors || ctors->empty()) {
        // Before treating a source as an aggregate element, try conversion
        // of the whole object. Direct initialization admits an explicit
        // conversion to this class; the shared picker owns cv/ref and ranking.
        if (arg_types.size() == 1 && arg_types[0]) {
            const Node* src = unwrap_type_for_probe(arg_types[0]);
            const Declaration* src_cls = src ? probe_resolve_class_decl(*src, st, scope) : nullptr;
            const ProbeRefShape shape = probe_ref_shape(*arg_types[0]);
            const Declaration* conversion = nullptr;
            if (src_cls && user_conversion_exists(*arg_types[0], src_cls,
                    target_type, nullptr, st, scope,
                    shape.is_ref && !shape.is_rvalue_ref, shape.is_const, false,
                    !copy_init, &conversion)) {
                if (require_trivial) return false;
                return !require_nothrow || (conversion && conversion->ast_node
                                           && conversion->ast_node->is_noexcept);
            }
        }
        if (arg_types.empty()) return true;
        // #2057 — parenthesized aggregate initialization has one
        // argument per direct element, without brace elision. Reuse the
        // shared field walk and conversion ranking for plain aggregates.
        if (!semantics::is_aggregate_class(cls_decl)) return false;
        const Node* body = semantics::class_body_of(cls_decl);
        if (!body || !cls_decl->bases.empty()
            || body->keyword_id == KeywordId::Union) return true;
        const auto fields = semantics::own_data_members(cls_decl, st);
        if (arg_types.size() > fields.size()) return false;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const Node* field = fields[i]->ast_node;
            if (!field || field->children.empty() || !field->children[0])
                return false;
            const Node& ft = *field->children[0];
            if (i >= arg_types.size()) {
                if (field->children.size() >= 3) continue; // NSDMI
                if (probe_ref_shape(ft).is_ref) return false;
                if (!probe_construct(ft, {}, st, fields[i]->owning_scope,
                                     require_trivial, require_nothrow, false))
                    return false;
                continue;
            }
            if (!arg_types[i]) return false;
            const ProbeRefShape shape = probe_ref_shape(*arg_types[i]);
            const refbind::Category category = shape.is_ref && !shape.is_rvalue_ref
                ? refbind::Category::LValue : refbind::Category::XValue;
            if (conversion_rank(*arg_types[i], ft, st, scope,
                                fields[i]->owning_scope, true, category)
                    == kRankIncompat) return false;
        }
        return true;
    }

    ProbeCandidates cands;
    for (Declaration* ctor : *ctors) {
        if (!ctor) continue;
        if (ctor->is_compiler_builtin) continue;
        if (ctor->ast_node
            && ctor->ast_node->kind != NodeKind::CtorDecl
            && ctor->ast_node->kind != NodeKind::CtorDef) continue;
        if (require_trivial && !ctor_looks_trivial(*ctor)) continue;
        if (require_nothrow && ctor->ast_node
            && !ctor->ast_node->is_noexcept) continue;
        const std::size_t pc = ctor_param_count(*ctor);
        // Match arity exactly. Default-arg handling would need a
        // walk over the trailing ParamDecls' init slots; deferred.
        // Without it, `T(int = 0)` doesn't probe-constructible-from
        // zero args, but the ordinary picker path still resolves
        // such calls at runtime.
        if (pc != arg_types.size()) continue;
        bool all_ok = true;
        int score = 0;
        for (std::size_t i = 0; i < arg_types.size(); ++i) {
            const Node* pt = ctor_param_type_at(*ctor, i);
            if (!pt) { all_ok = false; break; }
            const Node* src = unwrap_type_for_probe(arg_types[i]);
            const Node* dst = unwrap_type_for_probe(pt);
            if (!src || !dst) { all_ok = false; break; }
            int r = conversion_rank(*src, *dst, st, scope,
                                     ctor->owning_scope,
                                     /*allow_udc=*/false,
                                     refbind::Category::Unknown);
            if (r == kRankIncompat) { all_ok = false; break; }
            score += r;
        }
        if (all_ok) {
            // [over.match.ctor]/1 — see the same-class pick above.
            if (!(copy_init && ctor->is_explicit)) {
                cands.add(score, ctor->is_deleted);
            }
        }
    }
    if (cands.deleted_wins()) return false;
    return cands.has_usable();
}

bool probe_assign(const Node& target_type,
                   const Node& source_type,
                   SymbolTable& st,
                   const Scope* scope,
                   bool require_trivial,
                   bool require_nothrow) {
    const Node* t = unwrap_type_for_probe(&target_type);
    const Node* u = unwrap_type_for_probe(&source_type);
    if (!t || !u) return false;

    if (t->kind == NodeKind::BuiltinType
        || t->kind == NodeKind::PointerType
        || t->kind == NodeKind::ArrayType) {
        // `T = U` for built-in / pointer / array T is only well-formed
        // when T is an lvalue. The only way to obtain a fundamental
        // lvalue type as the LHS of `=` is for `target_type` itself to
        // be a (non-rvalue, non-const) lvalue reference — assigning to
        // a prvalue or an rvalue reference fundamental is ill-formed.
        // Rvalue-ref shape encodes punct_id == LogicalAnd (`&&`).
        const bool t_is_lvalue_ref =
            target_type.kind == NodeKind::ReferenceType
            && target_type.punct_id != PunctuatorId::LogicalAnd;
        if (!t_is_lvalue_ref) return false;
        // Const-qualified lvalue (`const int&`) is also not assignable.
        if (target_type.children.size() >= 1
            && target_type.children[0]
            && target_type.children[0]->kind == NodeKind::QualifiedType
            && target_type.children[0]->keyword_id == KeywordId::Const) {
            return false;
        }
        int r = conversion_rank(*u, *t, st, scope, scope,
                                  /*allow_udc=*/false,
                                  refbind::Category::Unknown);   // probe types
        if (r == kRankIncompat) return false;
        // Built-in assignment is trivial + nothrow.
        return true;
    }

    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return false;
    }

    const Declaration* cls_decl = probe_resolve_class_decl(*t, st, scope);
    if (!cls_decl || !cls_decl->introduced_scope) return false;
    if (cls_decl->ast_node
        && cls_decl->ast_node->kind != NodeKind::ClassDecl) {
        return false;
    }
    Scope* cls_scope = cls_decl->introduced_scope;

    // Implicit copy-assign / move-assign: same-class source is
    // assignable unless a user-declared same-class `operator=` that
    // is `= delete`d wins the match.
    // Trivial/nothrow probes must NOT short-circuit
    // past a user-declared same-class operator= (#341): one exists →
    // it decides; none → the implicit assign is trivial and noexcept.
    {
        const Declaration* src_cls = probe_resolve_class_decl(*u, st, scope);
        if (src_cls == cls_decl) {
            bool found_user_assign = false;
            bool assign_ok = true;
            ProbeCandidates same_cls;
            // Class-BODY scope: a class template's operator= sits one
            // level below `introduced_scope` (the TemplateParams
            // scope), so `Box<int>` would otherwise see no members.
            Scope* body = probe_class_body_scope(*cls_decl);
            for (auto& [_, decls] : (body ? body : cls_scope)->by_name) {
                for (Declaration* op : decls) {
                    if (!op || !op->ast_node) continue;
                    if (op->kind != DeclKind::Function) continue;
                    const Node& a = *op->ast_node;
                    if (a.kind != NodeKind::FuncDef
                        && a.kind != NodeKind::FuncDecl) continue;
                    if (a.children.size() < 2) continue;
                    const Node& name = *a.children[1];
                    if (name.kind != NodeKind::OperatorName) continue;
                    if (name.punct_id != PunctuatorId::Assign) continue;
                    if (ctor_param_count(*op) != 1) continue;
                    const Node* pt = ctor_param_type_at(*op, 0);
                    const Node* dst = pt ? unwrap_type_for_probe(pt)
                                         : nullptr;
                    if (!dst) continue;
                    // Viability via conversion_rank (it answers
                    // without a scope cursor, which
                    // probe_resolve_class_decl cannot), then the
                    // copy-vs-move tiebreak the unwrapped rank erases.
                    int cr = conversion_rank(*u, *dst, st, scope,
                                              op->owning_scope,
                                              /*allow_udc=*/false,
                                              refbind::Category::Unknown);
                    if (cr == kRankIncompat) {
                        // Injected-class-name parameter of a class
                        // template — same class, exact match.
                        if (probe_leaf_name(*dst) != cls_decl->name) {
                            continue;
                        }
                        cr = kRankExact;
                    }
                    int b = probe_bind_score(probe_ref_shape(*pt),
                                              probe_ref_shape(source_type));
                    if (b < 0) continue;
                    same_cls.add(cr + b, op->is_deleted);
                    if (op->is_deleted) continue;
                    found_user_assign = true;
                    if (require_trivial && a.kind == NodeKind::FuncDef) {
                        assign_ok = false;
                    }
                    if (require_nothrow && !a.is_noexcept) {
                        assign_ok = false;
                    }
                }
            }
            if (same_cls.deleted_wins()) return false;
            if (!require_trivial && !require_nothrow) return true;
            return found_user_assign ? assign_ok : true;
        }
    }

    // Find `operator=` overloads in class scope. Their NameRef name
    // is an OperatorName, not a NameRef text. cpplet's scope_builder
    // registers them under a synthetic spelling — find by walking
    // the class scope's direct members and matching ast_node shape.
    ProbeCandidates cands;
    for (auto& [_, decls] : cls_scope->by_name) {
        for (Declaration* op : decls) {
            if (!op || !op->ast_node) continue;
            if (op->kind != DeclKind::Function) continue;
            const Node& a = *op->ast_node;
            if (a.kind != NodeKind::FuncDef
                && a.kind != NodeKind::FuncDecl) continue;
            if (a.children.size() < 2) continue;
            const Node& name = *a.children[1];
            if (name.kind != NodeKind::OperatorName) continue;
            if (name.punct_id != PunctuatorId::Assign) continue;
            if (require_trivial && a.kind == NodeKind::FuncDef) continue;
            if (require_nothrow && !a.is_noexcept) continue;
            // operator= takes one user-visible param (`this` is implicit).
            if (ctor_param_count(*op) != 1) continue;
            const Node* pt = ctor_param_type_at(*op, 0);
            if (!pt) continue;
            const Node* dst = unwrap_type_for_probe(pt);
            if (!dst) continue;
            int r = conversion_rank(*u, *dst, st, scope, op->owning_scope,
                                      /*allow_udc=*/false,
                                      refbind::Category::Unknown);
            if (r != kRankIncompat) cands.add(r, op->is_deleted);
        }
    }
    if (cands.deleted_wins()) return false;
    if (cands.has_usable()) return true;
    // No user-written operator=: implicit copy/move-assign exists for
    // classes whose members are all assignable. Approximate via
    // conversion_rank from source to target.
    int r = conversion_rank(*u, *t, st, scope, scope, /*allow_udc=*/false,
                            refbind::Category::Unknown);
    return r != kRankIncompat;
}

}  // namespace

namespace {

// #2031 — does `n` still name a template parameter, or wait for a
// deduction (`auto` / `decltype`)? Then no type answers without
// materialising the specialisation.
bool return_needs_deduction(const Node& n) {
    if (n.is_dependent) return true;
    if (n.kind == NodeKind::BuiltinType && n.keyword_id == KeywordId::Auto) {
        return true;
    }
    if (n.kind == NodeKind::DecltypeExpr) return true;
    for (const auto& c : n.children) {
        if (c && return_needs_deduction(*c)) return true;
    }
    return false;
}

// #2031 — the return type of an unevaluated pick's winner: a concrete
// function's declared return type; a template's declared one when it
// names no template parameter, else that type with the ranker's OWN
// deduced bindings substituted (`template<class T> T* h(T*)` for
// `h("x")` → `const char*`) — the substitution instantiation performs,
// on the return type alone. Nothing when a deduction is still needed
// afterwards (an `auto` / `decltype` return, a pack binding).
UnevaluatedPick unevaluated_pick_of(const PickResult& pick, SymbolTable& st,
                                    const Scope* scope,
                                    const std::vector<const Node*>& args,
                                    bool require_usable_parameters = false) {
    const auto& ti = st.target_info();
    UnevaluatedPick up;
    up.is_template = pick.template_decl != nullptr;
    up.decl = up.is_template ? pick.template_decl : pick.concrete;
    const Declaration* d = up.decl;
    if (!d || d->kind != DeclKind::Function || !d->ast_node) return up;
    // Selection, including deletion and parameter initialization, must be
    // usable even in an unevaluated operand. Do not instantiate any body.
    if (d->is_deleted) return {};
    if (require_usable_parameters && d->ast_node->children.size() > 2
        && d->ast_node->children[2]) {
        for (const auto& param : d->ast_node->children[2]->children)
            if (param && param->is_pack) return {};
    }
    for (std::size_t i = 0; require_usable_parameters && i < args.size(); ++i) {
        const Node* pt = ctor_param_type_at(*d, i);
        NodePtr substituted;
        if (pt && up.is_template) {
            auto sr = substitute(*pt, pick.template_mapping, ti);
            if (!sr.ok || !sr.tree) continue;
            substituted = std::move(sr.tree);
            pt = substituted.get();
        }
        pt = peel_type_alias_chain(pt, st, d->owning_scope, st.instance_registry());
        pt = ast_helpers::peel_cv(pt);
        if (!pt || !args[i]) return {};
        const bool reference_parameter = pt->kind == NodeKind::ReferenceType;
        NodePtr source = infer_type(*args[i], st, scope);
        if (!source) return {};
        const auto cat = arg_category(*args[i], source.get(), st, scope);
        // A reference binding does not construct or destroy an existing
        // object. A prvalue argument still owes its own initialization.
        if (reference_parameter && (cat == refbind::Category::LValue
            || cat == refbind::Category::XValue)) continue;
        const Node* object_type = reference_parameter ? source.get() : pt;
        const Declaration* target_class = class_decl_for_type(*object_type, st,
            reference_parameter ? scope : d->owning_scope, st.instance_registry());
        if (!target_class) {
            if (object_type->kind == NodeKind::BuiltinType && object_type->keyword_id != KeywordId::Auto)
                continue;
            if (object_type->kind == NodeKind::PointerType || object_type->kind == NodeKind::MemberPointerType)
                continue;
            return {};
        }
        if (class_decl_for_type(*source, st, scope, st.instance_registry()) != target_class) return {};
        const Scope* body = probe_class_body_scope(*target_class);
        if (!body || !target_class->bases.empty()) return {};
        // Elision removes copy/move initialization, never destruction. A
        // class-valued subobject still needs a recursive destruction proof.
        for (const auto& bucket : body->by_name) {
            for (const Declaration* member : bucket.second) {
                if (!member || !member->ast_node || member->owning_scope != body) continue;
                const Node& node = *member->ast_node;
                if ((node.kind == NodeKind::DtorDecl || node.kind == NodeKind::DtorDef)
                    && (member->is_deleted || member->access == Declaration::Access::Private
                        || member->access == Declaration::Access::Protected)) return {};
                if (member->kind != DeclKind::Variable || member->is_static_member
                    || node.children.empty()) continue;
                const Node* field_type = peel_type_alias_chain(node.children[0].get(), st,
                    body, st.instance_registry());
                field_type = ast_helpers::peel_cv(field_type);
                if (!field_type) return {};
                if (field_type->kind != NodeKind::ReferenceType
                    && field_type->kind != NodeKind::PointerType
                    && field_type->kind != NodeKind::MemberPointerType
                    && field_type->kind != NodeKind::BuiltinType) return {};
            }
        }
        const Node* construction = ast_helpers::peel_parens(args[i]);
        if (construction && construction->kind == NodeKind::CallExpr
            && construction->children.size() == 2 && construction->children[0]
            && construction->children[1]
            && class_decl_for_type(*construction->children[0], st, scope, st.instance_registry())) {
            // The argument's own construction must be usable too. The new
            // default path proves empty direct/list initialization; richer
            // constructor deduction stays deferred to the existing pipeline.
            if (!construction->children[1]->children.empty()) return {};
            bool declared_ctor = false;
            bool defaulted_ctor = false;
            std::size_t usable_default = 0;
            for (const Declaration* ctor : class_constructor_candidates(*target_class)) {
                if (!ctor || ctor->is_compiler_builtin) continue;
                declared_ctor = true;
                if (param_count_min(*ctor) != 0) continue;
                if (ctor->is_template || ctor->is_deleted
                    || ctor->access == Declaration::Access::Private
                    || ctor->access == Declaration::Access::Protected) return {};
                defaulted_ctor = ctor->ast_node && ctor->ast_node->is_defaulted;
                ++usable_default;
            }
            if (declared_ctor && usable_default != 1) return {};
            if (!declared_ctor || defaulted_ctor) {
                for (const auto& bucket : body->by_name)
                    for (const Declaration* field : bucket.second) {
                        if (!field || field->kind != DeclKind::Variable || field->is_static_member
                            || !field->ast_node || field->ast_node->children.empty()) continue;
                        const Node* ft = peel_type_alias_chain(field->ast_node->children[0].get(),
                            st, body, st.instance_registry());
                        if (field->ast_node->children.size() < 3 && ft
                            && (ft->kind == NodeKind::ReferenceType
                                || (defaulted_ctor && value_category::is_cv_qualified_type(
                                    ft, KeywordId::Const, {})))) return {};
                    }
            }
        }
        // Same-type prvalues initialize the parameter directly (guaranteed
        // elision). Unknown categories cannot prove a deleted copy is needed.
        if (cat == refbind::Category::PRValue
            && class_decl_for_type(*source, st, scope, st.instance_registry()) == target_class) continue;
        if (cat != refbind::Category::LValue && cat != refbind::Category::XValue)
            return {};
        if (source->kind != NodeKind::ReferenceType) {
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::ReferenceType;
            ref->punct_id = cat == refbind::Category::LValue
                ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
            ref->children.push_back(std::move(source));
            source = std::move(ref);
        }

        bool usable_copy = false;
        (void)probe_construct(*pt, {source.get()}, st, scope, false, false,
                              true, &usable_copy);
        if (!usable_copy) return {};
    }
    const Node* fn = d->ast_node;
    if ((fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl)
        || fn->children.empty() || !fn->children[0]) {
        return up;
    }
    const Node* ret = fn->children[0].get();
    if (!up.is_template) {
        if (!d->is_dependent) up.return_type = ret;
        return up;
    }
    if (!return_needs_deduction(*ret)) {
        up.return_type = ret;
        return up;
    }
    if (!pick.template_pack_mapping.empty()
        || pick.template_mapping.empty()) {
        return up;
    }
    SubstitutionResult sr = substitute(*ret, pick.template_mapping, ti);
    if (!sr.ok || !sr.tree || return_needs_deduction(*sr.tree)) return up;
    up.owned_return = std::move(sr.tree);
    up.return_type = up.owned_return.get();
    return up;
}

}  // namespace

// #2031 — the ONE overload resolution for a call that is never
// evaluated: the operand of `decltype` (and the trait / spec-pick folds
// that type it) is a type, so `resolve_overloads` pins its CallExpr only
// LATE — after `fold_intrinsics` and the partial-specialisation picker
// have already answered from it. The candidate set is the one
// `resolve_callee` ranks (`collect_call_candidates`: lookup at the call,
// the #1601 pin re-scope, the #682 filter, the ADL merge) and the ranker
// is its `pick_best` with a `PickProbe`; nothing is materialised (no
// registry, no diagnostics). A template winner comes back as its
// PRIMARY with `is_template` set and `return_type` only when that type
// does not depend on the deduction. A callable-object re-target, an
// ambiguous lookup or no single best → an empty pick.
UnevaluatedPick pick_unevaluated_call(SymbolTable& st,
                                      const Node& callee,
                                      Scope* scope,
                                      const Node& args, bool require_usable_parameters) {
    if (callee.is_dependent || args.kind != NodeKind::ArgList) return {};
    for (const auto& c : args.children) {
        if (!c) return {};
    }
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, args, nullptr, cc)) {
        return {};
    }
    if (cc.went_callable_object || cc.res.is_ambiguous
        || cc.functions.empty()) {
        return {};
    }
    PickProbe probe;
    PickResult pick = pick_best(cc.functions, cc.args_v, st, scope,
                                explicit_template_args_of(callee),
                                nullptr, &probe);
    return unevaluated_pick_of(pick, st, scope, cc.args_v, require_usable_parameters);
}

// #2031 — the member-call half, over the SAME set `resolve_member_call`
// ranks (`member_call_candidates`: concrete methods AND member
// templates) ranked as it ranks: #2043 — the receiver is the implicit
// object argument (`ObjectArg`, `object_param_rank` inside `pick_best`)
// when its cv is known — here also when the caller read a const
// receiver TYPE (`recv_is_const`) — else the pre-#2043 ref-qualifier
// narrowing with no object ICS. Fewer than two candidates → an empty pick (the caller's
// single-candidate path answers).
UnevaluatedPick pick_unevaluated_among(
        const std::vector<Declaration*>& hit, const Node& member_access,
        bool recv_is_const, const Node& args, SymbolTable& st,
        const Scope* scope, std::size_t min_candidates) {
    if (args.kind != NodeKind::ArgList) return {};
    std::vector<const Node*> args_v;
    args_v.reserve(args.children.size());
    for (const auto& c : args.children) {
        if (!c) return {};
        args_v.push_back(c.get());
    }
    std::vector<const Declaration*> all =
        member_call_candidates(hit, /*is_dtor_call=*/false);
    if (all.empty() || all.size() < min_candidates) return {};
    // #2043 — the receiver is the implicit object argument, ranked by
    // `pick_best` exactly as `resolve_member_call` ranks it (the
    // "same constness first" stand-in is retired): a non-const member
    // is not viable on a const receiver, a static one always is.
    ObjectArg object;
    bool object_known = member_object_arg(member_access, scope, object, &st);
    if (!object_known && recv_is_const) {
        // The caller read a const-qualified receiver TYPE.
        object.is_const = true;
        object.is_rvalue = member_access.punct_id != PunctuatorId::Arrow
            && member_access.children[0]
            && member_receiver_is_rvalue(*member_access.children[0]);
        object_known = true;
    }
    if (!object_known) narrow_ref_qualified_members(all, member_access);
    PickProbe probe;
    PickResult pick = pick_best(all, args_v, st, scope, nullptr, nullptr,
                                &probe, object_known ? &object : nullptr);
    if (pick.template_decl || pick.concrete) {
        return unevaluated_pick_of(pick, st, scope, args_v);
    }
    return {};
}

namespace {

// #2150 — a parameter position the argument PROVABLY cannot reach,
// whatever the ranker's own reason was ([over.match.viable]/4: no
// implicit conversion sequence exists). Only the fundamental /
// pointer split, where no user-defined conversion can take part:
//   - a pointer (or pointer-to-member) parameter — by value or by
//     reference, a template pattern included (`T*` deduces from no
//     arithmetic argument, [temp.deduct.call]) — against an
//     ARITHMETIC argument that is not a literal (only an integer
//     literal 0 is a null pointer constant, [conv.ptr]/1);
//   - an arithmetic parameter other than `bool` against a pointer
//     argument (pointer → bool is the one boolean conversion).
// A class on either side, `nullptr_t`, an enum, anything unreadable:
// no proof.
bool builtin_is_arithmetic(const Node& n) {
    if (n.kind != NodeKind::BuiltinType) return false;
    switch (n.keyword_id) {
        case KeywordId::Void:
        case KeywordId::Auto:
        case KeywordId::Nullptr:
            return false;
        default:
            return true;
    }
}

bool arg_may_be_null_pointer_constant(const Node& arg) {
    const Node* a = &arg;
    while (a->kind == NodeKind::ParenExpr && !a->children.empty()
           && a->children[0]) {
        a = a->children[0].get();
    }
    return a->kind == NodeKind::IntegerLit;
}

bool param_provably_unreachable(const Node& param_type, const Node& arg_type,
                                const Node& arg) {
    const RefCvShape p = peel_ref_cv(param_type);
    const RefCvShape a = peel_ref_cv(arg_type);
    if (!p.core || !a.core) return false;
    if ((p.core->kind == NodeKind::PointerType
         || p.core->kind == NodeKind::MemberPointerType)
        && builtin_is_arithmetic(*a.core)
        && !arg_may_be_null_pointer_constant(arg)) {
        return true;
    }
    if (a.core->kind == NodeKind::PointerType
        && builtin_is_arithmetic(*p.core)
        && p.core->keyword_id != KeywordId::Bool) {
        return true;
    }
    return false;
}

// #2150 r2 — [dcl.fct.default]/4: the default arguments of a function
// are the UNION of those its declarations in a scope supply
// (`int f(long, int); int f(long, int = 1);` is callable with one
// argument). The candidate set is already collapsed to one survivor per
// function. Its default carry (`carry_default_args_forward`) handles
// the declarations it collapses, but does not merge every declaration
// considered by this conservative completeness proof. Here every
// declaration that MAY be the same
// function — same name, same template-ness, same parameter count, in
// the lookup's raw result or the declaring scope's own bucket — lends
// its defaulted positions; over-approximating "the same function" only
// adds defaults, so the arity proof can only get weaker (one-sided).
// -1 when a parameter list cannot be read.
const Node* function_param_list_node(const Declaration& d) {
    if (!d.ast_node) return nullptr;
    const Node& fn = *d.ast_node;
    const std::size_t pl_idx =
        (fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::CtorDecl) ? 1 : 2;
    if (fn.children.size() <= pl_idx || !fn.children[pl_idx]
        || fn.children[pl_idx]->kind != NodeKind::ParamList) {
        return nullptr;
    }
    return fn.children[pl_idx].get();
}

int merged_param_count_min(SymbolTable& st, const Declaration& d,
                           const std::vector<const Declaration*>& raw) {
    const int pc = param_count(d);
    if (pc < 0) return -1;
    std::vector<bool> defaulted(static_cast<std::size_t>(pc), false);
    auto lend_list = [&](const Node* pl) -> bool {
        if (!pl) return false;
        std::size_t k = 0;
        for (const auto& c : pl->children) {
            if (!c || c->kind != NodeKind::ParamDecl) continue;
            if (k >= defaulted.size()) return false;
            if (c->children.size() >= 3) defaulted[k] = true;
            ++k;
        }
        return k == defaulted.size();
    };
    auto lend = [&](const Declaration& x) -> bool {
        return lend_list(function_param_list_node(x));
    };
    if (!lend(d)) return -1;
    // r3 — an OUT-OF-LINE definition (`int A::f(long a, int b = 2) { … }`,
    // `int N::f(…) { … }`) binds to no Declaration, so neither list
    // below holds it, yet its defaults are added to the declaration's
    // ([dcl.fct.default]/4,6). Every qualified declarator of the same
    // leaf name and parameter count whose qualifier names the scope
    // `d` is declared in (or an enclosing scope of which that one is
    // an inline namespace, or a qualifier the scope builder could not
    // resolve) lends its defaults (over-approximation, as above); one
    // whose list cannot be read → no proof.
    auto owner_may_be_d_scope = [&](const Scope* owner) -> bool {
        if (!owner) return true;
        for (const Scope* s = d.owning_scope; s; s = s->parent) {
            if (s == owner) return true;
            if (!s->is_inline_namespace) break;
        }
        return false;
    };
    for (const SymbolTable::OutOfLineFunction& ool :
         st.out_of_line_functions_named(d.name)) {
        if (!owner_may_be_d_scope(ool.owner)) continue;
        const Node* fn = ool.fn;
        if (!fn || fn->children.size() < 3 || !fn->children[2]
            || fn->children[2]->kind != NodeKind::ParamList) {
            return -1;
        }
        int n = 0;
        for (const auto& c : fn->children[2]->children) {
            if (!c) return -1;
            if (c->kind == NodeKind::PackExpansion || c->is_pack) return -1;
            if (c->kind == NodeKind::ParamDecl) ++n;
        }
        if (n != pc) continue;
        if (!lend_list(fn->children[2].get())) return -1;
    }
    auto consider = [&](const Declaration* x) -> bool {
        if (!x || x == &d || x->kind != DeclKind::Function
            || x->name != d.name || x->is_template != d.is_template
            || param_count(*x) != pc) {
            return true;
        }
        return lend(*x);
    };
    for (const Declaration* x : raw) {
        if (!consider(x)) return -1;
    }
    if (d.owning_scope) {
        if (const auto* own = d.owning_scope->find_direct(d.name)) {
            for (const Declaration* x : *own) {
                if (!consider(x)) return -1;
            }
        }
    }
    int required = pc;
    while (required > 0 && defaulted[static_cast<std::size_t>(required - 1)]) {
        --required;
    }
    return required;
}

bool param_list_has_pack(const Declaration& d) {
    if (!d.ast_node) return true;
    const Node& fn = *d.ast_node;
    const std::size_t pl_idx =
        (fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::CtorDecl) ? 1 : 2;
    if (fn.children.size() <= pl_idx || !fn.children[pl_idx]
        || fn.children[pl_idx]->kind != NodeKind::ParamList) {
        return true;
    }
    for (const auto& c : fn.children[pl_idx]->children) {
        if (!c) return true;
        if (c->kind == NodeKind::ParamDecl && c->is_pack) return true;
        if (c->kind == NodeKind::PackExpansion) return true;
    }
    return false;
}

}  // namespace

bool call_has_excess_explicit_template_args(SymbolTable& st,
                                            const Node& call,
                                            Scope* scope) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0] || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList) {
        return false;
    }
    const Node& callee = *call.children[0];
    const Node* tpl_args = explicit_template_args_of(callee);
    if (!tpl_args) return false;
    if (callee.is_dependent || tree_has_dependent_name_ref(call)) return false;
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, *call.children[1],
                                 nullptr, cc)) {
        return false;
    }
    if (cc.went_callable_object || cc.res.is_ambiguous) return false;
    if (!explicit_args_exceed_every_candidate(cc.functions, tpl_args,
                                              nullptr)) {
        return false;
    }
    std::vector<NodePtr> arg_types;
    for (const Node* a : cc.args_v) {
        arg_types.push_back(a ? infer_operand_type(*a, st, scope, nullptr)
                              : nullptr);
    }
    return adl_set_complete(callee, arg_types, cc.args_v.size(), st.target_info());
}

// #2150 — the DECIDED half of "this call has no type": the call
// `Q::f(args)` names a COMPLETE candidate set and every candidate in it
// is provably not viable. A requires-expression's simple / type
// requirement, a SFINAE default and a decltype in a signature read a
// `true` here as a substitution failure ([expr.prim.req]/5,
// [temp.deduct]/8); `false` is "typed or unknown" — the one-sided
// silence of every other oracle. Deliberately narrow:
//   - QUALIFIED callees only: qualified lookup has no ADL leg and does
//     not depend on the scope the question is asked from, so the set
//     `collect_call_candidates` returns is the whole set wherever the
//     constraint is evaluated (an unqualified call needs the
//     definition context + ADL — not decided here);
//   - nothing dependent, every argument typed by the ranker itself
//     (`PickProbe::arg_types`), the ranker found no winner and no
//     ambiguity;
//   - and then a PROOF per candidate independent of the ranker (which
//     refuses valid calls it cannot model — #1394's lesson): the arity
//     excludes the call (no pack, no C ellipsis), or one position is
//     `param_provably_unreachable`. One unprovable candidate → false.
bool call_provably_has_no_viable_candidate(SymbolTable& st,
                                           const Node& call,
                                           Scope* scope) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0] || !call.children[1]) {
        return false;
    }
    const Node& callee = *call.children[0];
    const Node& args = *call.children[1];
    if (callee.kind != NodeKind::QualifiedName
        || args.kind != NodeKind::ArgList) {
        return false;
    }
    if (callee.is_dependent || tree_has_dependent_name_ref(call)) return false;
    std::vector<const Node*> args_v;
    for (const auto& c : args.children) {
        if (!c) return false;
        if (c->kind == NodeKind::PackExpansion
            || c->kind == NodeKind::InitList) {
            return false;
        }
        args_v.push_back(c.get());
    }
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, args, nullptr, cc)) {
        return false;
    }
    if (cc.went_callable_object || cc.res.is_ambiguous
        || cc.functions.empty()) {
        return false;
    }
    // Complete? `Scope::find_direct` answers a namespace's OWN bucket
    // whole and folds its inline-namespace children in only when the
    // own bucket is empty, so `I::f` with `f` declared in `I` AND in an
    // `inline namespace v1` of `I` names a partial set. Any declaration
    // of the name in an inline child of a candidate's scope that the set
    // does not hold → unknown.
    {
        std::string_view leaf;
        if (!callee.children.empty() && callee.children.back()) {
            const Node& l = *callee.children.back();
            if (l.kind == NodeKind::NameRef) {
                leaf = l.text;
            } else if (l.kind == NodeKind::TemplateId && !l.children.empty()
                       && l.children[0]
                       && l.children[0]->kind == NodeKind::NameRef) {
                leaf = l.children[0]->text;
            }
        }
        if (leaf.empty()) return false;
        for (const Declaration* d : cc.functions) {
            const Scope* os = d ? d->owning_scope : nullptr;
            if (!os) return false;
            if (const auto* extra = os->find_direct_inline_children(leaf)) {
                for (const Declaration* x : *extra) {
                    if (std::find(cc.functions.begin(), cc.functions.end(), x)
                        == cc.functions.end()) {
                        return false;
                    }
                }
            }
        }
    }
    // A requirement / decltype operand is UNEVALUATED: an argument that
    // is itself an unpinned call (`dv<T>()` after substitution) is typed
    // by the one unevaluated ranker (#2136), as `decltype` types it.
    UnevaluatedOperandScope unevaluated(scope);
    PickProbe probe;
    PickResult pick = pick_best(cc.functions, cc.args_v, st, scope,
                                explicit_template_args_of(callee),
                                nullptr, &probe);
    // A winner decides nothing here unless it is DELETED: the proof
    // below then still has to show every non-deleted candidate is not
    // viable (the best viable function, whatever the ranker thinks,
    // is then a deleted one — ill-formed, [over.match.best]/2 +
    // [dcl.fct.def.delete]/2).
    const Declaration* winner =
        pick.template_decl ? pick.template_decl : pick.concrete;
    if ((winner && !winner->is_deleted) || probe.ambiguous) return false;
    // The ranker's own argument types; one untyped / dependent → unknown.
    std::vector<NodePtr> arg_types;
    if (probe.arg_types.size() == args_v.size()) {
        arg_types = std::move(probe.arg_types);
    } else {
        for (const Node* a : args_v) {
            arg_types.push_back(infer_operand_type(*a, st, scope, nullptr));
        }
    }
    for (const NodePtr& t : arg_types) {
        if (!t || tree_has_dependent_name_ref(*t)) return false;
    }
    const int n_args = static_cast<int>(args_v.size());
    for (const Declaration* d : cc.functions) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) return false;
        if (d->is_deleted) continue;            // viable or not: ill-formed
        if (decl_has_c_ellipsis(*d) || param_list_has_pack(*d)) return false;
        const int pc = param_count(*d);
        const int pmin = merged_param_count_min(st, *d, cc.res.candidates);
        if (pc < 0 || pmin < 0) return false;
        if (n_args > pc || n_args < pmin) continue;     // arity excludes it
        bool proved = false;
        for (int i = 0; i < n_args && !proved; ++i) {
            const Node* pt = param_type_at(*d, i);
            if (!pt) return false;
            proved = param_provably_unreachable(*pt, *arg_types[i], *args_v[i]);
        }
        if (!proved) return false;
    }
    if (std::getenv("CPPLET_DBG_SFINAE")) {
        std::fprintf(stderr,
                     "no-viable-call: %zu candidate(s) all provably not viable"
                     " at %u:%u\n",
                     cc.functions.size(),
                     static_cast<unsigned>(call.start_loc.line),
                     static_cast<unsigned>(call.start_loc.column));
    }
    return true;
}

const Declaration* pick_ctor_template(
        const std::vector<const Declaration*>& candidates,
        const std::vector<const Node*>& args,
        SymbolTable& st,
        const Scope* scope,
        const InstanceRegistry* registry) {
    for (const Declaration* d : candidates) {
        if (!d || !d->is_template || !d->ast_node
            || (d->ast_node->kind != NodeKind::CtorDef
                && d->ast_node->kind != NodeKind::CtorDecl)) {
            return nullptr;
        }
    }
    PickResult pick = pick_best(candidates, args, st, scope,
                                /*explicit_template_args=*/nullptr, registry);
    return pick.template_decl;
}

bool function_template_signature_prunes(const Node& template_decl,
                                        const SubstitutionMap& mapping,
                                        const SubstitutionPackMap& pack_mapping,
                                        SymbolTable& st,
                                        const Scope* scope) {
    if (template_decl.kind != NodeKind::TemplateDecl
        || template_decl.children.size() < 2 || !template_decl.children[0]) {
        return false;
    }
    const Node* wrapped = template_wrapped_decl(template_decl);
    const Node* pl = (wrapped && wrapped->children.size() >= 3
                      && wrapped->children[2]
                      && wrapped->children[2]->kind == NodeKind::ParamList)
                         ? wrapped->children[2].get() : nullptr;
    const Node& tps = *template_decl.children[0];
    for (const auto& tp : tps.children) {
        if (!tp || tp->kind != NodeKind::TemplateNonTypeParam) continue;
        if (tp->children.empty() || !tp->children[0]) continue;
        if (signature_type_prunes(*tp->children[0], mapping, pack_mapping,
                                  st, scope, pl)) {
            return true;
        }
    }
    if (!wrapped || (wrapped->kind != NodeKind::FuncDef
                     && wrapped->kind != NodeKind::FuncDecl)) {
        return false;
    }
    if (!wrapped->children.empty() && wrapped->children[0]
        && signature_type_prunes(*wrapped->children[0], mapping,
                                 pack_mapping, st, scope, pl)) {
        return true;
    }
    if (pl) {
        for (const auto& c : pl->children) {
            if (!c || c->kind != NodeKind::ParamDecl
                || c->children.empty() || !c->children[0]) continue;
            if (signature_type_prunes(*c->children[0], mapping,
                                      pack_mapping, st, scope, pl)) {
                return true;
            }
        }
    }
    return false;
}

void collapse_function_redeclarations(
        std::vector<const Declaration*>& functions,
        const Node* call_site) {
    // #1601 r2 — the same order `filter_functions` uses (#682 first).
    if (call_site) drop_declarations_after(functions, *call_site);
    drop_forward_redeclarations(functions);
}

const Declaration* call_operator_for_object_call(
        const Declaration& var,
        const std::vector<const Node*>& args,
        SymbolTable& st,
        const Scope* scope,
        const InstanceRegistry* registry) {
    // The candidate set `resolve_callee` builds for the same call — the
    // ONE collector — ranked by the ONE picker (constraints included).
    std::vector<const Declaration*> ops;
    if (!collect_object_call_operators(st, var, scope, ops, registry)) {
        return nullptr;
    }
    ObjectArg object;
    const bool object_known = variable_object_arg(var, scope, object, st);
    PickResult pick = pick_best(ops, args, st, scope, nullptr, registry,
                                nullptr, object_known ? &object : nullptr);
    if (pick.concrete) return pick.concrete;
    if (!registry || !pick.template_decl
        || !pick.template_decl->template_decl_node) {
        return nullptr;
    }
    // A template winner is answered only by the instance the resolver
    // ALREADY filed for exactly this key; `infer_type` never
    // materialises (#854). No instance = no answer NOW, and the use
    // site stays untyped — loud through the census / `require_typed`,
    // never a guess from the primary's `auto`.
    const Declaration* outer =
        object_call_outer_class_instance(st, *registry, var);
    const Node& tdecl = *pick.template_decl->template_decl_node;
    if (const Declaration* hit = find_existing_instance(
            tdecl, pick.template_mapping, pick.template_pack_mapping,
            outer, st, *registry)) {
        return hit;
    }
    // The bindings as the registry keys them: a binding deduced from a
    // TRANSIENT expansion (an alias argument written `vector<int>`) was
    // never default-filled in place the way a declaration's type is,
    // and would spell a second key (`operator()<vector<int>&>` beside
    // the resolver's `operator()<vector<int, allocator<int>>&>`) — a
    // decoy. [temp.arg]/9 completes it on a copy.
    std::vector<NodePtr> completed;
    SubstitutionMap mapping = pick.template_mapping;
    SubstitutionPackMap pack_mapping = pick.template_pack_mapping;
    for (auto& [name, node] : mapping) {
        if (!node) continue;
        if (NodePtr c = complete_defaulted_template_args(*node, st.target_info())) {
            completed.push_back(std::move(c));
            node = completed.back().get();
        }
    }
    for (auto& [name, elems] : pack_mapping) {
        for (auto& e : elems) {
            if (!e) continue;
            if (NodePtr c = complete_defaulted_template_args(*e, st.target_info())) {
                completed.push_back(std::move(c));
                e = completed.back().get();
            }
        }
    }
    if (!completed.empty()) {
        if (const Declaration* hit = find_existing_instance(
                tdecl, mapping, pack_mapping, outer, st, *registry)) {
            return hit;
        }
    }
    // #1618 — but the program NEEDS it: [dcl.spec.auto.general]/12 —
    // a use of a function with a deduced return type (here inside a
    // `decltype` operand an alias template expanded, `iterator_t<V> =
    // decltype(ranges::begin(declval<V&>()))`) instantiates its
    // definition to learn that type, whether or not anything else
    // calls it. The key is fully concrete (a dependent argument never
    // reaches this line: the caller cuts it, and the request below
    // asks `request_key_is_dependent` as every request site does), so
    // RECORD the request; the resolve fixpoint files it through the
    // ONE request path at a safe point, and the next inference of the
    // same call finds the instance above.
    defer_object_call_request(st, tdecl, mapping, pack_mapping, outer);
    return nullptr;
}

// #1618 — the recorded requests and the keys ever recorded. A key
// enters `seen` once and never leaves it, so a request whose
// materialisation failed (pruned, refused, depth) is not raised again
// by the next inference of the same call — no per-node retry loop.
struct ObjectCallRequestQueue {
    struct Request {
        const Node* template_decl = nullptr;
        const Declaration* outer = nullptr;
        // Owned copies: the picker's mapping borrows nodes whose
        // lifetime is the inference call's.
        std::vector<std::pair<std::string_view, NodePtr>> mapping;
        std::vector<std::pair<std::string_view, std::vector<NodePtr>>>
            pack_mapping;
    };
    std::vector<Request> pending;
    std::unordered_set<std::string> seen;
};

void defer_object_call_request(SymbolTable& st,
                               const Node& template_decl,
                               const SubstitutionMap& mapping,
                               const SubstitutionPackMap& pack_mapping,
                               const Declaration* outer) {
    if (request_key_is_dependent(mapping, pack_mapping)) return;
    // The dedup key: the template, the enclosing instance and the
    // canonical spelling of every binding, in name order. A binding
    // the engine cannot spell has no identity to dedupe on — no
    // request (it would be a key `materialize_one` refuses anyway).
    std::vector<std::pair<std::string_view, const Node*>> single(
        mapping.begin(), mapping.end());
    std::sort(single.begin(), single.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::pair<std::string_view, std::vector<const Node*>>>
        packs(pack_mapping.begin(), pack_mapping.end());
    std::sort(packs.begin(), packs.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string key = std::to_string(
        reinterpret_cast<std::uintptr_t>(&template_decl));
    key += '@';
    key += std::to_string(reinterpret_cast<std::uintptr_t>(outer));
    for (const auto& [name, node] : single) {
        if (!node) return;
        key += '|';
        key += name;
        key += '=';
        if (!canonical::spell(*node, key, st.target_info())) return;
    }
    for (const auto& [name, elems] : packs) {
        key += '|';
        key += name;
        key += "=...";
        for (const Node* e : elems) {
            if (!e) return;
            key += ',';
            if (!canonical::spell(*e, key, st.target_info())) return;
        }
    }
    auto& q = st.object_call_requests();
    if (!q) q = std::make_shared<ObjectCallRequestQueue>();
    if (!q->seen.insert(key).second) return;
    ObjectCallRequestQueue::Request r;
    r.template_decl = &template_decl;
    r.outer = outer;
    for (const auto& [name, node] : single) {
        r.mapping.emplace_back(name, deep_copy(*node));
    }
    for (const auto& [name, elems] : packs) {
        std::vector<NodePtr> owned;
        for (const Node* e : elems) owned.push_back(deep_copy(*e));
        r.pack_mapping.emplace_back(name, std::move(owned));
    }
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[object-call-request] defer %s\n",
                     key.c_str());
    }
    q->pending.push_back(std::move(r));
}

bool has_object_call_requests(SymbolTable& st) {
    const auto& q = st.object_call_requests();
    return q && !q->pending.empty();
}

int drain_object_call_requests(SymbolTable& st,
                               InstanceRegistry& registry,
                               Diagnostics& diagnostics) {
    auto& q = st.object_call_requests();
    if (!q || q->pending.empty()) return 0;
    std::vector<ObjectCallRequestQueue::Request> batch;
    batch.swap(q->pending);
    const std::size_t before = registry.entries().size();
    for (const auto& r : batch) {
        SubstitutionMap mapping;
        for (const auto& [name, node] : r.mapping) {
            mapping[name] = node.get();
        }
        SubstitutionPackMap pack_mapping;
        for (const auto& [name, elems] : r.pack_mapping) {
            auto& v = pack_mapping[name];
            for (const auto& e : elems) v.push_back(e.get());
        }
        // The ONE request path — the same call the resolver's
        // `materialise_pick_with_outer` makes for an ordinary call.
        instantiate_on_demand(*r.template_decl, mapping, pack_mapping,
                              r.outer, st, registry, diagnostics);
    }
    return static_cast<int>(registry.entries().size() - before);
}

// #1939 — the USER-DEFINED leg of [meta.rel]/5 (`is_convertible<From,
// To>`: `To test() { return declval<From>(); }` well-formed), asked of
// types the caller has already resolved: `from_cls` / `to_cls` are the
// class Declarations of the (cv- and reference-stripped) From / To, or
// null for a non-class side; `src_lvalue` / `src_const` are the value
// category and constness of the source EXPRESSION `declval<From>()`.
// True when
//   (a) From declares a non-explicit conversion function CALLABLE on
//       that expression (its implicit object parameter: a non-const
//       member refuses a const source, a `&`-qualified one an rvalue, a
//       `&&`-qualified one an lvalue — [over.match.funcs]/4) whose
//       result converts to To by a STANDARD conversion sequence
//       ([over.match.copy]/1.2), and it is the ONE best such function:
//       a deleted one takes part ([dcl.fct.def.delete]/2) and two in one
//       rank band (`operator int` / `operator double` to `long`) are
//       ambiguous — both ill-formed, so false;
//   (b) To has a converting constructor chosen for that expression —
//       `converting_ctor_accepts` with the source shape, the same
//       statement `user_defined_conversion` ranks overloads with.
// `to_lvalue_ref` — To is a NON-CONST lvalue reference to `to_type`:
// only a conversion function returning an lvalue reference to a
// reference-compatible type binds it ([dcl.init.ref]/5.1.2); no
// constructor does (its result is a prvalue).
// Templates deduce their parameters before ranking; conversion functions
// retain the complete substituted identity without instantiating a body.
// Competition between a converting constructor and a conversion function
// remains outside this one-sided query.
// A class body the parser left with a bare `OperatorName` child — an
// `operator T` member that never folded into a FuncDecl / FuncDef
// (`operator int() const = delete;`, `operator int() &` — filed with
// #1939) and so is declared NOWHERE. Its conversion functions cannot
// be enumerated, so no answer read from them is provable.
static bool class_has_unfolded_operator_member(const Declaration& cls) {
    if (!cls.ast_node) return false;
    for (const auto& c : cls.ast_node->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& m : c->children) {
            if (m && m->kind == NodeKind::OperatorName) return true;
        }
    }
    return false;
}

bool user_conversion_exists(const Node& from_type,
                            const Declaration* from_cls,
                            const Node& to_type,
                            const Declaration* to_cls,
                            SymbolTable& st,
                            const Scope* scope,
                            bool src_lvalue,
                            bool src_const,
                            bool to_lvalue_ref,
                            bool allow_explicit,
                            const Declaration** selected_conversion,
                            bool ranking,
                            int* second_standard_rank,
                            NodePtr* selected_result,
                            std::string* specialization_identity) {
    if (selected_result) selected_result->reset();
    if (specialization_identity) specialization_identity->clear();
    if (second_standard_rank) *second_standard_rank = kRankIncompat;
    if (selected_conversion) *selected_conversion = nullptr;
    if (from_cls && from_cls->kind == DeclKind::Type
        && from_cls->introduced_scope) {
        if (class_has_unfolded_operator_member(*from_cls)) return false;
        const Scope& cs = *from_cls->introduced_scope;
        const Scope* from_scope = scope ? scope : from_cls->owning_scope;
        struct Choice {
            const Declaration* decl = nullptr;
            NodePtr result;
            std::string specialization;
            int band = 0;
            int tail = kRankIncompat;
        };
        std::vector<Choice> choices;
        ObjectArg object;
        object.is_const = src_const;
        object.is_volatile = value_category::is_cv_qualified_type(
            &from_type, KeywordId::Volatile, [&](const Node& n) {
                const Node* a = alias_target_type(n, st, from_scope);
                return a ? deep_copy(*a) : nullptr;
            });
        object.is_rvalue = !src_lvalue;
        // Gather spellings through the base graph, then let the shared
        // member lookup own hiding, public access and diamond ambiguity.
        std::unordered_set<std::string_view> conversion_names;
        std::unordered_set<const Declaration*> seen_classes;
        std::vector<const Declaration*> pending{from_cls};
        while (!pending.empty()) {
            const Declaration* cls = pending.back();
            pending.pop_back();
            if (!cls || !seen_classes.insert(cls).second) continue;
            if (const Scope* body = probe_class_body_scope(*cls)) {
                for (const auto& kv : body->by_name) {
                    if (kv.first.size() > 9 && kv.first.substr(0, 9) == "operator ")
                        conversion_names.insert(kv.first);
                }
            }
            for (const Declaration* base : cls->bases) pending.push_back(base);
        }
        for (std::string_view name : conversion_names) {
            std::vector<Declaration*> candidates;
            class_own_member_set(&cs, name, candidates);
            if (candidates.empty()) {
                bool ambiguous = false, undecided = false;
                collect_class_base_members(from_cls, name, candidates,
                                           ambiguous, &undecided);
                if (ambiguous || undecided) continue;
            }
            for (const Declaration* d : candidates) {
                if (!d || d->kind != DeclKind::Function) continue;
                if ((!allow_explicit && d->is_explicit) || !d->ast_node) continue;
                const Node& fn = *d->ast_node;
                if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) {
                    continue;
                }
                if (fn.children.empty() || !fn.children[0]) continue;
                const int obj = object_param_rank(*d, object);
                if (obj == kRankIncompat) continue;
                const Node* result = conversion_call_result_type(*fn.children[0], st, d->owning_scope);
                if (!result) continue;
                NodePtr specialized_result;
                std::string specialization;
                if (d->is_template && d->template_decl_node) {
                    const Node& td = *d->template_decl_node;
                    if (td.children.empty() || !td.children[0]) continue;
                    const Node& parameters = *td.children[0];
                    std::unordered_set<std::string_view> names;
                    for (const auto& parameter : parameters.children)
                        if (parameter) names.insert(ast_helpers::template_param_name(*parameter));
                    SubstitutionMap mapping;
                    SubstitutionPackMap packs;
                    std::vector<NodePtr> storage;
                    // [temp.deduct.conv]: references are removed before
                    // deduction, and top-level cv of a value target is ignored.
                    const Node* pattern = ast_helpers::peel_cv(result);
                    const bool reference_result = pattern && pattern->kind == NodeKind::ReferenceType;
                    if (reference_result && !pattern->children.empty()) pattern = pattern->children[0].get();
                    const Node* target = ast_helpers::peel_cv(&to_type);
                    const bool reference_target = target && target->kind == NodeKind::ReferenceType;
                    if (reference_target && !target->children.empty()) target = target->children[0].get();
                    // A value conversion initializes a temporary of the
                    // referent type; reference conversions retain its cv.
                    if (!reference_result || !reference_target) target = ast_helpers::peel_cv(target);
                    if (!pattern || !target) continue;
                    if (!deduce_pattern_public(*pattern, *target, names,
                            mapping, storage, st.target_info(), false, &packs)) {
                        mapping.clear(); packs.clear(); storage.clear();
                        const Node* unqualified = ast_helpers::peel_cv(target);
                        if (!reference_target || unqualified == target || !unqualified
                            || !deduce_pattern_public(*pattern, *unqualified, names, mapping,
                                storage, st.target_info(), false, &packs)) continue;
                    }
                    bool complete = true;
                    for (const auto& parameter : parameters.children) {
                        if (!parameter) { complete = false; break; }
                        const std::string_view name = ast_helpers::template_param_name(*parameter);
                        if (!mapping.count(name)) {
                            const Node* def = ast_helpers::template_param_default(*parameter);
                            if (parameter->is_pack || !def) { complete = false; break; }
                            auto value = substitute(*def, mapping, packs, st.target_info());
                            if (!value.ok || !value.tree) { complete = false; break; }
                            storage.push_back(std::move(value.tree));
                            mapping[name] = storage.back().get();
                        }
                        specialization += '|';
                        if (!mapping[name] || (!canonical::spell_nttp_argument(*mapping[name], *parameter,
                                specialization, st.target_info())
                            && !canonical::spell(*mapping[name], canonical::registry_key(st.target_info()),
                                specialization, canonical::Pos::Arg))) { complete = false; break; }
                    }
                    if (!complete || request_key_is_dependent(mapping, packs)) continue;
                    if (d->constraint_expr && !evaluate_constraint(*d->constraint_expr, mapping, packs, st, d->owning_scope).satisfied)
                        continue;
                    auto sub = substitute(*result, mapping, packs, st.target_info());
                    if (!sub.ok || !sub.tree) continue;
                    specialized_result = std::move(sub.tree);
                    result = specialized_result.get();
                }
                const Node& ret = *result;
                if (d->is_explicit) {
                    const Node* rt = unwrap_type_for_probe(&ret);
                    const Node* tt = unwrap_type_for_probe(&to_type);
                    const Declaration* rc = rt ? probe_resolve_class_decl(*rt, st, &cs) : nullptr;
                    const Declaration* tc = tt ? probe_resolve_class_decl(*tt, st, scope) : nullptr;
                    if (!rc || rc != tc) continue;
                }
                int r;
                if (to_lvalue_ref) {
                    const ProbeRefShape rs = probe_ref_shape(ret);
                    if (!rs.is_ref || rs.is_rvalue_ref) continue;
                    const Node* rt = unwrap_type_for_probe(&ret);
                    if (!rt) continue;
                    if (rs.is_const && !probe_ref_shape(to_type).is_const) {
                        continue;
                    }
                    r = conversion_rank(*rt, *unwrap_type_for_probe(&to_type),
                                        st, from_scope, &cs,
                                        /*allow_udc=*/false,
                                        refbind::Category::Unknown);
                    if (r == kRankIncompat || r > kRankCvAdjust) continue;
                    // #2172 — the band is not the binding: a returned
                    // `int*&` does not bind `const int*&`.
                    {
                        const Node& tr = to_type.kind == NodeKind::ReferenceType
                                && !to_type.children.empty()
                                && to_type.children[0]
                            ? *to_type.children[0] : to_type;
                        const RefBinding rb = classify_reference_binding(
                            ret, tr, st, from_scope, &cs);
                        if (rb == RefBinding::RelatedNotCompatible
                            || rb == RefBinding::Unrelated) {
                            continue;
                        }
                    }
                } else {
                    // The conversion function's CALL is the source of
                    // the second standard conversion: its category is
                    // its declared return type's ([expr.call]/14).
                    refbind::Category ret_cat = refbind::Category::Unknown;
                    switch (value_category::return_type_category(&ret)) {
                    case value_category::OpCallCategory::LValue:
                        ret_cat = refbind::Category::LValue; break;
                    case value_category::OpCallCategory::XValue:
                        ret_cat = refbind::Category::XValue; break;
                    case value_category::OpCallCategory::PRValue:
                        ret_cat = refbind::Category::PRValue; break;
                    case value_category::OpCallCategory::Builtin: break;
                    }
                    r = conversion_rank(ret, to_type, st, from_scope, &cs,
                                        /*allow_udc=*/false, ret_cat);
                }
                if (r == kRankIncompat) continue;
                if (ranking) return true;
                // [over.match.best]/2.1 before 2.2: the implicit object
                // binding decides first — a non-const source binds a
                // non-const member's object parameter better than a
                // `const` one's ([over.ics.rank]/3.2.6) — and the second
                // standard conversion's rank band only breaks a tie.
                Choice choice;
                choice.decl = d;
                choice.result = deep_copy(ret);
                choice.specialization = specialization;
                choice.band = obj * 10 + r / 10;
                choice.tail = r;
                choices.push_back(std::move(choice));
            }
        }
        auto better = [&](const Choice& a, const Choice& b) {
            if (a.band != b.band) return a.band < b.band;
            if (a.decl->is_template != b.decl->is_template) return !a.decl->is_template;
            if (a.decl->is_template && a.decl->template_decl_node && b.decl->template_decl_node)
                return conversion_template_more_specialized(*a.decl->template_decl_node,
                    *b.decl->template_decl_node, st.target_info());
            return false;
        };
        Choice* chosen = nullptr;
        for (auto& candidate : choices) {
            bool best = true;
            for (const auto& other : choices)
                if (&candidate != &other && !better(candidate, other)) { best = false; break; }
            if (best) { chosen = &candidate; break; }
        }
        if (chosen) {
            const Declaration* winner = chosen->decl;
            if (winner->is_deleted || winner->access == Declaration::Access::Private
                || winner->access == Declaration::Access::Protected) return false;
            const Scope* owner_scope = winner->owning_scope;
            const Declaration* owner = owner_scope ? owner_scope->owning_decl : nullptr;
            if (owner && owner != from_cls
                && !semantics::derived_to_base_convertible(from_cls, owner)) return false;
            if (selected_conversion) *selected_conversion = winner;
            if (second_standard_rank) *second_standard_rank = chosen->tail;
            if (selected_result) *selected_result = std::move(chosen->result);
            if (specialization_identity) *specialization_identity = std::move(chosen->specialization);
            return true;
        }
        if (!choices.empty()) return false;
    }
    if (to_lvalue_ref) return false;
    if (to_cls && to_cls->kind == DeclKind::Type && to_cls->introduced_scope) {
        const Scope* to_scope = scope ? scope : to_cls->owning_scope;
        ProbeRefShape src;
        src.is_ref = src_lvalue;
        src.is_const = src_const;
        if (converting_ctor_accepts(*to_cls, from_type,
                                    st, to_scope, &src, ranking, selected_conversion)) {
            if (second_standard_rank && selected_conversion && *selected_conversion)
                *second_standard_rank = kRankExact;
            return true;
        }
    }
    return false;
}

bool assignment_provably_deleted(const Node& expr, SymbolTable& st, const Scope* scope) {
    if (expr.kind != NodeKind::BinaryOp || expr.punct_id != PunctuatorId::Assign
        || expr.children.size() != 2 || !expr.children[0] || !expr.children[1]) return false;
    static thread_local int depth = 0;
    if (depth >= 8) return false;
    struct Guard { int& depth; explicit Guard(int& d) : depth(d) { ++depth; }
                   ~Guard() { --depth; } } guard(depth);
    UnevaluatedOperandScope unevaluated(scope);
    NodePtr lhs = infer_type(*expr.children[0], st, scope, st.instance_registry());
    NodePtr rhs = infer_type(*expr.children[1], st, scope, st.instance_registry());
    const Declaration* target = lhs ? class_decl_for_type(*lhs, st, scope, st.instance_registry()) : nullptr;
    if (!target || !rhs) return false;
    const Declaration* selected = nullptr;
    (void)try_member_operator(st, {expr.children[0].get(), expr.children[1].get()},
        scope, "operator=", nullptr, nullptr, nullptr, &selected, st.instance_registry());
    if (!selected || !selected->is_deleted) return false;
    // The implicit copy/move candidates are synthesized by lowering;
    // a same-class template winner alone cannot displace them here.
    if (selected->is_template
        && class_decl_for_type(*rhs, st, scope, st.instance_registry()) == target) return false;
    return true;
}

bool can_construct_type(const Node& target_type,
                        const std::vector<const Node*>& arg_types,
                        SymbolTable& st,
                        const Scope* scope,
                        bool require_trivial,
                        bool require_nothrow,
                        bool copy_init) {
    return probe_construct(target_type, arg_types, st, scope,
                            require_trivial, require_nothrow, copy_init);
}

bool can_assign_type(const Node& target_type,
                     const Node& source_type,
                     SymbolTable& st,
                     const Scope* scope,
                     bool require_trivial,
                     bool require_nothrow) {
    return probe_assign(target_type, source_type, st, scope,
                         require_trivial, require_nothrow);
}

// Forward decl to refer to the change counter defined inside the
// anonymous namespace above. The counter is `thread_local`; reading
// it before each pass and after walk gives a transition count.
namespace {
extern thread_local int resolve_overloads_change_count;
extern thread_local int g_builtin_binops;
}

// The per-entry half of the registry walk, shared by the two callers
// below (#855). Every materialised instance body is resolved in ITS
// OWN scope — `st.scope_for(tree)`, root only as a fallback — because
// a name inside an instance must see the instance's template params,
// not the TU root. One copy so the whole-registry pass and the
// tail-only pass can never drift apart.
static void resolve_one_instance_tree(SymbolTable& st,
                                      InstanceRegistry& registry,
                                      Diagnostics& diagnostics,
                                      Instance* entry) {
    if (!entry || entry->pruned || !entry->tree) return;
    Node* tree = entry->tree.get();
    Scope* tree_scope = st.scope_for(tree);
    // #1394 — an INSTANCE body is never judged for viability. C++
    // instantiates a class template's member only when it is USED
    // ([temp.inst]/3); cpplet instantiates every member eagerly
    // (#1398), so a member that the program never calls is present
    // here anyway, ranked against the instance's own T. Judging it
    // turns that known-silent gap into a rejection of a VALID program
    // (`template<class T> struct W { int unused(){ T c; return g(c); } };`
    // with only `used()` called). This is the ONE funnel every
    // instance-body walk goes through — both `resolve_overloads`'
    // whole-registry pass and `resolve_overloads_in_new_instances`'
    // tail-only pass — so the verdict is TU-ROOT-ONLY by construction,
    // and stays so through any re-entry (a pick during the root walk
    // that materialises an instance and resolves it on the spot).
    // RAII, not a bare pair (the round-3 review): an exception escaping
    // `walk` would otherwise leave recording disarmed for the rest of
    // the pass — silence, the failure mode this verdict exists to end.
    struct DisarmRecording {
        bool prev = g_record_unviable;
        DisarmRecording() { g_record_unviable = false; }
        ~DisarmRecording() { g_record_unviable = prev; }
    } disarm_recording;
    struct InstanceBody {
        InstanceBody() { ++g_instance_body_depth; }
        ~InstanceBody() { --g_instance_body_depth; }
    } instance_body;
    // #1701 — the discarded arm of an `if constexpr` whose condition
    // is already a constant is removed BEFORE the walk can pick (and
    // instantiate) through it ([stmt.if]/2).
    semantics::evaluate_if_constexpr_literal_conditions(*tree, st);
    // #1701 — what this body requests is one level deeper than it.
    EnclosingInstanceDepth enclosing_depth(entry->depth);
    walk(st, registry, diagnostics, *tree,
          tree_scope ? tree_scope : &st.root());
}

bool resolve_overloads(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& root) {
    resolve_overloads_change_count = 0;
    g_builtin_binops = 0;
    // #638 — the dedup memo must not survive across passes:
    // instantiation between rounds changes the candidate buckets, and
    // nothing may dangle into a later compilation stage.
    g_drop_fwd_cache.clear();
    // #1394 — recording is armed for the TU-ROOT walk only: the
    // functions and class members WRITTEN in this translation unit,
    // outside every template body. `resolve_one_instance_tree` below
    // disarms it for the registry walk (see the note there — eager
    // instantiation, #1398). Each call restarts the record: what
    // `report_unviable_calls` drains is the LAST walk's answer, and
    // the caller only drains after a walk that changed nothing.
    g_unviable_calls.clear();
    g_record_unviable = true;
    g_template_body_depth = 0;
    g_verdict_mute_depth = 0;
    g_requirement_depth = 0;
    struct RecordingGuard {
        ~RecordingGuard() { g_record_unviable = false; }
    } recording_guard;
    const std::size_t pre_instances = registry.entries().size();
    walk(st, registry, diagnostics, root, &st.root());
    // Also walk every materialised instance's body so calls *inside*
    // template bodies (e.g. `describe(x)` inside an instantiated
    // `run<T>`) get their callee resolved. The picker may itself
    // create new instances during this walk; we iterate by index so
    // newly-appended entries get visited too. Re-read `entries()` each
    // step and hold only the raw `Instance*` — an append can reallocate
    // the vector out from under a reference into it.
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        resolve_one_instance_tree(st, registry, diagnostics,
                                   registry.entries()[i].get());
    }
    const std::size_t created = registry.entries().size() - pre_instances;
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[DBG-CHAIN] resolve_overloads pins=%d"
                             " inst_created=%d builtin=%d\n",
                     resolve_overloads_change_count, (int)created,
                     g_builtin_binops);
    }
    // Progress is "this pass changed something the next pass can build
    // on" — a newly pinned callsite OR a newly materialised instance.
    // The instance half is NOT redundant: several picker paths create
    // an instance without pinning anything — `maybe_instantiate_
    // template_ctor` bypasses `pick_best` and never sets
    // `resolved_decl`, and a re-pin from a primary decl to its instance
    // is not the null→non-null transition the counter above records.
    // Without it, a round whose only outcome was instantiation reads as
    // "no progress" and the caller's fixpoints stop one hop early: the
    // AST is handed on with callsites the *next* hop would have
    // resolved still unpinned, and the IR lowerer silently falls back
    // to the first same-arity overload — a wrong-answer bug, not a
    // missing-symbol one. See #330 and
    // tests/unit/tree_interp/chain_instance_only_progress.in.
    return resolve_overloads_change_count > 0 || created > 0;
}

// #1394 — drain the LAST full walk's viability verdicts into the
// diagnostics sink. The caller (compiler.cpp `run_pipeline`) must call
// this only after the resolve fixpoint has CONVERGED — the round after
// which no instance was created, no callsite was pinned and no `auto`
// was deduced. Before that point a refusal can still mean "not yet".
// Records are deduplicated by (line, column, message) because one
// source call site inside a class-template body exists once per
// materialised instance tree.
void report_unviable_calls(Diagnostics& diagnostics) {
    std::unordered_set<std::string> seen;
    for (const UnviableCall& u : g_unviable_calls) {
        std::string key = std::to_string(u.loc.line) + ":"
                          + std::to_string(u.loc.column) + ":" + u.message;
        if (!seen.insert(std::move(key)).second) continue;
        diagnostics.error(u.loc, u.message);
    }
    g_unviable_calls.clear();
}

// #855 — `resolve_overloads` restricted to the registry tail. Same
// walk, same per-entry scope selection; it just skips the TU root and
// every entry the caller already had. Header carries the rationale.
bool resolve_overloads_in_new_instances(SymbolTable& st,
                                        InstanceRegistry& registry,
                                        Diagnostics& diagnostics,
                                        std::size_t first_entry) {
    resolve_overloads_change_count = 0;
    g_builtin_binops = 0;
    // Same reason as `resolve_overloads` (#638): the dedup memo must
    // not survive across passes — instantiation between rounds changes
    // the candidate buckets.
    g_drop_fwd_cache.clear();
    const std::size_t pre_instances = registry.entries().size();
    // Same index loop as `resolve_overloads`' registry pass, same
    // per-entry helper — only the starting index differs. Growing on
    // purpose: the walk may append further instances and those need
    // visiting too (the nested-walker chain
    // `tget<U, Head, Tail...>` → `tget<U, Tail...>` is exactly this).
    for (std::size_t i = first_entry; i < registry.entries().size(); ++i) {
        resolve_one_instance_tree(st, registry, diagnostics,
                                   registry.entries()[i].get());
    }
    const std::size_t created = registry.entries().size() - pre_instances;
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[DBG-CHAIN] resolve_overloads_in_new_instances"
                             " from=%d pins=%d inst_created=%d"
                             " builtin=%d\n",
                     (int)first_entry, resolve_overloads_change_count,
                     (int)created, g_builtin_binops);
    }
    return resolve_overloads_change_count > 0 || created > 0;
}

// #731 — expose the registry-key RETRY speller (defaults completed
// recursively from the head template's params) to `infer_type`'s
// MemberAccess receiver lookup in deduce.cpp. A receiver whose
// declared type omits defaulted args (`vector<unique_ptr<Leaf>>`)
// can only reach its instance (`vector<unique_ptr<Leaf,
// default_delete<Leaf>>, allocator<...>>`) through this spelling —
// the as-written spellers can never reconstruct the filled key.
bool spell_receiver_key_fill_defaults(const Node& receiver_tid,
                                      std::string& out, const target::TargetInfo& ti) {
    return spell_tid_canonical_fill_defaults(receiver_tid, out, ti);
}

namespace keydbg {
// #1049 A7 — the SCOPE-WALK contract, exported for the CPPLET_DBG_KEYS
// miss explainer and nothing else. Since A2 it is the engine under
// `canonical::scope_walk_path()`; this wrapper still lets the
// explainer ASK it what it would have spelled at each flag value, so
// a drift between the contracts names its own preset.
bool spell_scope_walk(const Node& n, bool allow_ns_prefix, std::string& out, const target::TargetInfo& ti) {
    return spell_tid_canonical(n, out, ti, /*allow_owner_prefix=*/true,
                               allow_ns_prefix);
}
}  // namespace keydbg

NumericLiteralProtocol numeric_literal_protocol(const Declaration& function,
        const Node& literal, SymbolTable& st, const Scope* scope) {
    return numeric_literal_protocol_impl(function, literal, st, scope);
}

NodePtr numeric_literal_arguments(const Node& literal, NumericLiteralProtocol protocol) {
    if (protocol == NumericLiteralProtocol::Unknown || protocol == NumericLiteralProtocol::Other)
        return nullptr;
    if (protocol != NumericLiteralProtocol::Cooked && literal.text.empty()) return nullptr;
    if (protocol == NumericLiteralProtocol::Cooked && literal.literal_magnitude_overflow)
        return nullptr;
    auto args = std::make_unique<Node>();
    args->kind = protocol == NumericLiteralProtocol::CharacterPack
        ? NodeKind::TemplateArgList : NodeKind::ArgList;
    args->start_loc = literal.start_loc;
    args->end_loc = literal.end_loc;
    args->tu_index = literal.tu_index;
    args->tu_order = literal.tu_order;
    if (protocol == NumericLiteralProtocol::CharacterPack) {
        for (std::size_t i = 0; i < literal.text.size(); ++i) {
            auto ch = std::make_unique<Node>();
            ch->kind = NodeKind::CharLit;
            ch->keyword_id = KeywordId::Char;
            ch->text = literal.text.substr(i, 1);
            ch->start_loc = literal.start_loc;
            ch->end_loc = literal.end_loc;
            ch->tu_index = literal.tu_index;
            ch->tu_order = literal.tu_order;
            args->children.push_back(std::move(ch));
        }
    } else if (protocol == NumericLiteralProtocol::Raw) {
        auto text = std::make_unique<Node>();
        text->kind = NodeKind::StringLit;
        text->keyword_id = KeywordId::Char;
        text->text = literal.text;
        text->start_loc = literal.start_loc;
        text->end_loc = literal.end_loc;
        text->tu_index = literal.tu_index;
        text->tu_order = literal.tu_order;
        args->children.push_back(std::move(text));
    } else {
        NodePtr cooked = deep_copy(literal);
        cooked->ud_suffix = {};
        cooked->resolved_decl = nullptr;
        cooked->text = {};
        if (literal.kind == NodeKind::IntegerLit)
            cooked->type_modifiers = kTypeModUnsigned | kTypeModLongLong;
        else {
            cooked->keyword_id = KeywordId::Double;
            cooked->type_modifiers = kTypeModLong;
        }
        args->children.push_back(std::move(cooked));
    }
    return args;
}

const char* numeric_literal_operator_error(const Node& lit, SymbolTable& st,
                                            const Scope* scope) {
    if (lit.ud_suffix.empty()
        || (lit.kind != NodeKind::IntegerLit && lit.kind != NodeKind::FloatLit))
        return nullptr;
    if (lit.resolved_decl && (lit.resolved_decl->is_deleted
        || (lit.resolved_decl->ast_node && lit.resolved_decl->ast_node->is_deleted)))
        return "call to deleted numeric literal operator";
    const char* unresolved_range_error = lit.literal_magnitude_overflow && !lit.resolved_decl
        ? "integer user-defined literal requires a raw or template literal operator" : nullptr;
    std::string name = "operator\"\"";
    name.append(lit.ud_suffix.data(), lit.ud_suffix.size());
    LookupRequest req;
    req.path = {st.intern(name)};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    req.using_before_order = lit.tu_order;
    req.tu = lit.tu_index;
    LookupResult found = lookup_visible_at(st, req, lit.tu_order);
    if (!found.found_any() || found.is_ambiguous)
        return unresolved_range_error ? unresolved_range_error : numeric_literal_category_error(lit);
    auto functions = numeric_literal_functions(found, lit, st, scope);
    if (functions.empty())
        return unresolved_range_error ? unresolved_range_error : numeric_literal_category_error(lit);
    NumericLiteralCandidates eligible = numeric_literal_candidates(functions, lit, st, scope);
    if (const char* error = numeric_literal_selection_error(eligible, lit)) return error;
    return !lit.resolved_decl && !eligible.unknown
        ? numeric_literal_category_error(lit) : unresolved_range_error;
}

const char* braced_argument_initialization_error(
    const Node& argument, const Node& target, SymbolTable& st,
    const Scope* scope, const Scope* target_scope,
    const InstanceRegistry* registry) {
    if (argument.kind != NodeKind::InitList) return nullptr;
    const ListConversion seq = list_conversion(argument, target, st, scope,
                                               target_scope, registry);
    return seq.known ? seq.error : nullptr;
}

const char* array_initialization_error(const Node& argument, const Node& target,
    SymbolTable& st, const Scope* scope) {
    const Node* core = list_type_core(&target, st, scope, st.instance_registry());
    if (!core || core->kind != NodeKind::ArrayType || argument.kind != NodeKind::InitList)
        return nullptr;
    const ListConversion seq = list_conversion(argument, target, st, scope, scope, st.instance_registry());
    if (!seq.known) return nullptr;
    if (seq.error) return seq.error;
    return seq.rank == kRankIncompat ? "array element cannot be initialized from its initializer list" : nullptr;
}

// List narrowing is checked after overload selection. In an unevaluated
// immediate context it invalidates the expression, rather than selecting
// a worse overload which happens to avoid the narrowing conversion.
const char* call_braced_initialization_error(SymbolTable& st,
                                             const Node& call, Scope* scope) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0] || !call.children[1]) return nullptr;
    const Node& args = *call.children[1];
    bool has_braces = false;
    for (const auto& arg : args.children)
        has_braces |= arg && arg->kind == NodeKind::InitList;
    if (!has_braces) return nullptr;
    const Node& callee = *call.children[0];
    UnevaluatedOperandScope unevaluated(scope);
    CallCandidates cc;
    if (!collect_call_candidates(st, callee, scope, args, nullptr, cc)
        || cc.went_callable_object || cc.res.is_ambiguous) return nullptr;
    PickProbe probe;
    PickResult pick = pick_best(cc.functions, cc.args_v, st, scope,
        explicit_template_args_of(callee), nullptr, &probe);
    const Declaration* winner = pick.template_decl ? pick.template_decl : pick.concrete;
    if (probe.undecided || probe.ambiguous) return nullptr;
    if (!winner) return probe.arity_matches > 0 && probe.viable == 0
        ? "no viable conversion for braced argument" : nullptr;
    for (std::size_t i = 0; i < cc.args_v.size(); ++i) {
        if (cc.args_v[i]->kind != NodeKind::InitList) continue;
        const Node* type = param_type_at(*winner, i);
        if (!type) continue;
        NodePtr owned;
        if (pick.template_decl) {
            auto sub = substitute(*type, pick.template_mapping,
                                  pick.template_pack_mapping, st.target_info());
            if (!sub.ok || !sub.tree) continue;
            owned = std::move(sub.tree);
            type = owned.get();
        }
        if (const char* error = braced_argument_initialization_error(
                *cc.args_v[i], *type, st, scope, winner->owning_scope,
                st.instance_registry())) return error;
    }
    return nullptr;
}

bool types_equal_with_identity(const Node& a, const Node& b, const target::TargetInfo& ti) {
    return types_equal(a, b) && structural_equality_is_type_identity(a, b, ti);
}

// #2215: a read-only lookup result query. Inference must not merge default
// arguments or use the resolver's pass-local redeclaration cache.
const Declaration* single_ordinary_function(
    const std::vector<const Declaration*>& candidates, const Node& use, const target::TargetInfo& ti) {
    if (candidates.empty()) return nullptr;
    const Scope* owner = nullptr;
    for (const Declaration* d : candidates) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node
            || d->is_template || d->template_decl_node || d->is_specialization
            || d->is_dependent || d->constraint_expr || !d->owning_scope)
            return nullptr;
        // Member functions have additional object-parameter identity and
        // target-selection rules; this query owns ordinary free functions.
        if (d->owning_scope->kind != ScopeKind::Global
            && d->owning_scope->kind != ScopeKind::Namespace) return nullptr;
        if (owner && owner != d->owning_scope) return nullptr;
        owner = d->owning_scope;
    }
    const auto same_signature = [&ti](const Declaration* a, const Declaration* b) {
        if (a->name != b->name || a->is_noexcept != b->is_noexcept) return false;
        const Node* x = a->ast_node;
        const Node* y = b->ast_node;
        if ((x->kind != NodeKind::FuncDecl && x->kind != NodeKind::FuncDef)
            || (y->kind != NodeKind::FuncDecl && y->kind != NodeKind::FuncDef)
            || x->children.size() < 3 || y->children.size() < 3
            || !x->children[0] || !y->children[0]
            || !same_canonical_type(*x->children[0], *y->children[0], ti)) return false;
        const Node* px = x->children[2].get();
        const Node* py = y->children[2].get();
        if (!px || !py || px->kind != NodeKind::ParamList
            || py->kind != NodeKind::ParamList
            || px->children.size() != py->children.size()) return false;
        for (std::size_t i = 0; i < px->children.size(); ++i) {
            const Node* p = px->children[i].get();
            const Node* q = py->children[i].get();
            if (p && q && p->kind == NodeKind::VariadicEllipsis
                && q->kind == NodeKind::VariadicEllipsis) continue;
            if (!p || !q || p->kind != NodeKind::ParamDecl || p->is_pack || q->is_pack
                || q->kind != NodeKind::ParamDecl || p->children.empty()
                || q->children.empty() || !p->children[0] || !q->children[0]
                || !same_canonical_type(*p->children[0], *q->children[0], ti)) return false;
        }
        return true;
    };
    auto visible = candidates;
    drop_declarations_after(visible, use);
    if (visible.empty()) return nullptr;
    const Declaration* pick = visible.front();
    for (const Declaration* d : visible) {
        if (d != pick && !same_signature(pick, d)) return nullptr;
    }
    // A visible declaration makes its definition available even when that
    // definition comes later. The existing position filter's structural
    // signature rescue cannot recognize alias/plain type spellings; apply
    // the same proven identity used above, without exposing later overloads.
    for (const Declaration* d : candidates) {
        const Node* n = d->ast_node;
        if (n->kind == NodeKind::FuncDef && !n->children.empty()
            && n->children.back() && n->children.back()->kind == NodeKind::Block
            && same_signature(pick, d)) pick = d;
    }
    return pick;
}

const char* implicit_conversion_access_error(const Node& argument, const Node& target,
    SymbolTable& st, const Scope* scope, const Scope* target_scope) {
    if (argument.kind == NodeKind::InitList) return nullptr;
    NodePtr source = infer_operand_type(argument, st, scope, st.instance_registry());
    if (!source) return nullptr;
    const Node* to_type = peel_type_alias_chain(&target, st, target_scope, st.instance_registry());
    if (!to_type) return nullptr;
    const Declaration* from = class_decl_for_type(*source, st, scope, st.instance_registry());
    const Declaration* to = class_decl_for_type(*to_type, st, target_scope, st.instance_registry());
    if (!to && !from) return nullptr;
    const Declaration* selected = nullptr;
    const ProbeRefShape ps = probe_ref_shape(*to_type);
    const auto cat = arg_category(argument, source.get(), st, scope);
    if (cat == refbind::Category::Unknown) return nullptr;
    if (!ps.is_ref && cat == refbind::Category::PRValue && from && from == to)
        return nullptr; // guaranteed copy elision, [class.copy.elision]
    // Direct reference binding invokes no copy/move constructor. Access is
    // checked only for the user conversion actually needed by the argument.
    const Node* reference = ast_helpers::peel_cv(to_type);
    if (ps.is_ref && reference && reference->kind == NodeKind::ReferenceType
        && !reference->children.empty() && reference->children[0]) {
        const refbind::Result binding = refbind::ref_binding(*source, top_cv_quals(*source),
            cat, *reference, st, scope, target_scope, false);
        if (binding.verdict == refbind::Verdict::Direct) return nullptr;
    }
    (void)user_conversion_exists(*source, from, *to_type, to, st, scope,
        cat == refbind::Category::LValue, (top_cv_quals(*source) & kCvConst) != 0,
        ps.is_ref && !ps.is_const && !ps.is_rvalue_ref, false, &selected);
    return selected && selected_conversion_provably_inaccessible(*selected, scope)
        ? "selected implicit conversion is inaccessible" : nullptr;
}
