// Overload resolution: which type is it — identity of types, the spelling of keys and callees, aliases,
// the class or enumeration behind a type, parameter counts.
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/scope_builder.h"
#include "semantics/overload_internal.h"

// Hoisted out of this file's anonymous namespace by #1495: the
// conditional-operator arm of `infer_type` (deduce_expressions.cpp) asks the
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
// `SubstitutionContext`'s scope, null outside every one.
thread_local const Scope* g_substitution_scope = nullptr;
SubstitutionContext::SubstitutionContext(const Scope* written_in) : saved_(g_substitution_scope) {
    if (written_in) g_substitution_scope = written_in;
}
SubstitutionContext::~SubstitutionContext() { g_substitution_scope = saved_; }
const Scope* current_substitution_scope() { return g_substitution_scope; }
// The scope the declaration of `d` is written in, that of its template head for a template.
const Scope* written_scope(const Declaration& d, SymbolTable& st) {
    const Scope* const head = d.template_decl_node ? st.scope_for(d.template_decl_node) : nullptr;
    return head ? head : d.owning_scope;
}

namespace overload_internal {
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

bool same_named_spelling(const Node& a, const Node& b, const target::TargetInfo& ti);

class StructuralTypeIdentity {
public:
    // T2 (#2300) — the [temp.arg]/9 default completion this walk asks
    // spells keys, so it runs for one target.
    explicit StructuralTypeIdentity(const target::TargetInfo& ti) : ti_(ti) {}
    bool same(const Node& a, const Node& b) {
        return cmp(a, 0, b, 0, 0);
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
        // (The type stamped on a literal too: `decltype(5)` for a `short` 5 and an `unsigned short` 5.)
        const auto mods = static_cast<unsigned long long>(n.type_modifiers)
                          | static_cast<unsigned long long>(n.int_literal_form) << 8;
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
                 + 16 + 1 + (n.float_ext() ? 38u : 0u);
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
            if (n.float_ext()) {
                k.put(n.float_ext_se());
                k.put(n.float_ext_sig());
                k.put(n.float_ext_sig_hi());
            }
        }
        // `decltype((v))` is `const int&` in a `[=]` lambda and `int&` outside.
        if (n.kind == NodeKind::DecltypeExpr && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::ParenExpr)
            k.put(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(n.decltype_definition_scope)));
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

    // Two values of one parameter ([temp.type]/1.3), the arguments before
    // them the same.
    bool same_value(const Node& x, const Node& y, const Node* params,
                    const Node& args, std::size_t i) const {
        if (!params || params->kind != NodeKind::TemplateParamList
            || params->children.empty()) return false;
        const Node* const p = params->children[std::min(i, params->children.size() - 1)].get();
        if (!p || (i >= params->children.size() && !p->is_pack)) return false;
        const std::size_t t = canonical::nttp_param_type_index(p, params);
        return canonical::same_nttp_argument(x, y, *p, ti_,
                                             t < i ? args.children[t].get() : nullptr);
    }

    // Two template argument lists, position by position: a type by
    // structure, a value of the parameter's type by value, anything else
    // only when written alike.
    bool same_args(const Node& la, const Node& lb, const Node* params, int depth) {
        if (la.children.size() != lb.children.size()) return false;
        for (std::size_t i = 0; i < la.children.size(); ++i) {
            const Node* x = la.children[i].get();
            const Node* y = lb.children[i].get();
            if (!x || !y) return false;
            if (x->is_pack || y->is_pack || x->is_dependent
                || y->is_dependent) {
                return false;
            }
            // Nested classes of two instances are written alike.
            if (types_equal_with_identity(*x, *y, ti_)) continue;
            if (same_value(*x, *y, params, la, i)) continue;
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
        const Node* const params = params_of(*da);
        if (same_args(*a.children[1], *b.children[1], params, depth)) return true;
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
        return same_args(*xa.children[1], *xb.children[1], params, depth);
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
        bool deeper = false;          // `V<int>::Q<char>::D`: `Q<char>` is a member, too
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
        // `VI::N` with `using VI = V<int>;`
        if (before && before->kind == NodeKind::NameRef) {
            for (int hop = 0; hop < 16 && before && before->kind == NodeKind::NameRef; ++hop)
                before = canonical::peel_alias_target(*before);
            if (before && tree_has_dependent_name_ref(*before)) before = nullptr;
        }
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
        const Node* const around = q->children.size() > 2 ? q->children[q->children.size() - 3].get() : nullptr;
        m.deeper = q->children.size() > 2
            && !(around && around->resolved_decl && around->resolved_decl->kind == DeclKind::Namespace);
        // `O::D` with `using O = V<int>::Q<char>;`
        if (const Node* const head = before->children.empty() ? nullptr : before->children[0].get();
            head && head->kind == NodeKind::QualifiedName)
            m.deeper |= std::any_of(head->children.begin(), head->children.end() - 1,
                                    [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; });
        m.owner = before;
        m.name = last;
        m.args = args;
        return m;
    }

    static const Node* params_of(const Declaration& d) {
        return d.template_decl_node && !d.template_decl_node->children.empty()
            ? d.template_decl_node->children[0].get() : nullptr;
    }

    // The parameters of the member template `m` names: its pin's, else those
    // of the template of that name in the class template before it, which no
    // specialisation replaces.
    static const Node* params_of_member(const MemberOfInstance& m) {
        if (const Declaration* const d = m.name->resolved_decl; d && params_of(*d))
            return params_of(*d);
        const Declaration* const cls = leaf_decl(*m.owner->children[0]);
        if (!cls || !cls->is_template || cls->has_specialization) return nullptr;
        const Scope* const body = class_scope_of(*cls);
        const auto* const found = body ? body->find_direct(m.name->text) : nullptr;
        if (!found) return nullptr;
        for (const Declaration* const d : *found)
            if (d->is_template && class_or_enum(*d) && d->member_specializations.empty())
                return params_of(*d);
        return nullptr;
    }

public:
    // `Outer<int>::I<3>` and `Outer<int>::I<3u>` spell alike while no pin leads to the parameter of `I`; they are two
    // types where it is `auto`. `Undecided`: the parameter is not known, and the arguments have two types.
    enum class TypedValues { Agree, Differ, Undecided };
    static TypedValues typed_values(const Node& a, const Node& b, const target::TargetInfo& ti) {
        MemberOfInstance ma = member_of_instance(a);
        MemberOfInstance mb = member_of_instance(b);
        const Node* params = ma.owner && ma.args ? params_of_member(ma) : nullptr;
        if (!ma.owner && !mb.owner && a.kind == NodeKind::TemplateId && b.kind == NodeKind::TemplateId) {
            // `Cl<3>` with `template <F N> struct Cl;`, `F` a class template.
            ma.args = ast_helpers::child_at(a, 1);
            mb.args = ast_helpers::child_at(b, 1);
            const Declaration* const d = a.children.empty() || !a.children[0] ? nullptr : leaf_decl(*a.children[0]);
            if (d) params = params_of(*d);
        }
        if (!ma.args || !mb.args || ma.args->children.size() != mb.args->children.size()) return TypedValues::Agree;
        for (std::size_t i = 0; i < ma.args->children.size(); ++i) {
            const Node* const x = ma.args->children[i].get();
            const Node* const y = mb.args->children[i].get();
            if (!x || !y) continue;
            const auto tx = semantics::nttp_literal_type(*x, ti);
            const auto ty = semantics::nttp_literal_type(*y, ti);
            if (!tx || !ty || *tx == *ty) continue;
            const Node* const p = params && !params->children.empty()
                ? params->children[std::min(i, params->children.size() - 1)].get() : nullptr;
            if (!p || p->kind != NodeKind::TemplateNonTypeParam || p->children.empty() || !p->children[0])
                return TypedValues::Undecided;
            if (ast_helpers::is_auto_builtin(*p->children[0])) return TypedValues::Differ;
            const Declaration* const of = p->children[0]->kind == NodeKind::NameRef ? leaf_decl(*p->children[0]) : nullptr;
            if (of && class_or_enum(*of) && of->is_template) return TypedValues::Undecided;
        }
        return TypedValues::Agree;
    }

private:
    // The named leaves: a class / enum by its pinned declaration; a
    // class-template-id by its template and its arguments; a member of
    // an instance by the instance and its name.
    bool same_named(const Node& a, const Node& b, int depth) {
        const MemberOfInstance ma = member_of_instance(a);
        const MemberOfInstance mb = member_of_instance(b);
        if (ma.owner || mb.owner) {
            if (!ma.owner || !mb.owner) {
                // #1604 — one side written as a member of an instance
                // (`O<int>::I`), the other a bare name inside that
                // instance (`I` in `O<int>`'s friend declaration): both
                // pin the INSTANCE's own member declaration, which is one
                // type. The declaration rule below refuses a member of
                // the primary template (shared by every instance) and
                // any member template-id.
                // A member template-id, `O<int>::I<char>` and `I<char>` inside
                // `O<int>`, is one type where the two spell alike in full.
                // So is any other pair of which the pins show no one class: that of a member of
                // the template, and none yet.
                const Declaration* da = leaf_decl(a);
                const Declaration* db = leaf_decl(b);
                if (!ma.args && !mb.args && one_decl(da, db) && class_or_enum(*da)
                    && !da->is_template && !da->template_decl_node
                    && !decl_in_template(*da)) return true;
                return same_named_spelling(a, b, ti_);
            }
            if (ma.deeper || mb.deeper) return same_named_spelling(a, b, ti_);
            if (ma.name->text != mb.name->text) return false;
            if (!ma.args != !mb.args) return false;
            if (!same_class_template_id(*ma.owner, *mb.owner, depth)) {
                return false;
            }
            if (ma.args
                && (ma.args->kind != NodeKind::TemplateArgList
                    || mb.args->kind != NodeKind::TemplateArgList
                    || !same_args(*ma.args, *mb.args, params_of_member(ma), depth))) {
                return false;
            }
            return true;
        }
        // Anything else qualified THROUGH a template-id (`A<int>::B::C`)
        // is one type where the two spell alike in full.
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
        if (through_tid(a) || through_tid(b)) return same_named_spelling(a, b, ti_);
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

    // Do two parameters give one type to their function ([dcl.fct]/5)? The top-level cv is no
    // part of it, an array and a function are pointers: `int(I[3])`, `int(const I)`.
    bool cmp_parameter(const Node& a, const Node& b, int depth) {
        unsigned cva = 0;
        unsigned cvb = 0;
        const Node* const x = core(a, cva);
        const Node* const y = core(b, cvb);
        if (!x || !y) return false;
        const auto pointee = [](const Node& n) -> const Node* {
            if (n.kind == NodeKind::FunctionType) return &n;
            return (n.kind == NodeKind::ArrayType || n.kind == NodeKind::PointerType) && !n.children.empty()
                ? n.children[0].get() : nullptr;
        };
        const Node* const px = pointee(*x);
        const Node* const py = pointee(*y);
        if (!px && !py) return cmp(*x, 0, *y, 0, depth);
        return px && py && cmp(*px, x->kind == NodeKind::ArrayType ? cva : 0,
                               *py, y->kind == NodeKind::ArrayType ? cvb : 0, depth);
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
                        || !cmp_parameter(*px[i]->children[0], *py[i]->children[0], depth + 1)) {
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
}  // namespace overload_internal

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
               || n.kind == NodeKind::TemplateId
               || n.kind == NodeKind::DecltypeExpr;
    };
    // `TV::iterator<false>&` and `I&` with `using I = decltype(v.begin());`: the names decide behind equal wrappers too.
    const Node* x = &a;
    const Node* y = &b;
    while (x->kind == y->kind && x->children.size() == 1 && y->children.size() == 1 && x->children[0] && y->children[0]
           && (x->kind == NodeKind::PointerType || (x->kind == NodeKind::ReferenceType && x->punct_id == y->punct_id)
               || (x->kind == NodeKind::QualifiedType && x->keyword_id == y->keyword_id))) {
        x = x->children[0].get();
        y = y->children[0].get();
    }
    if (named_type_shape(*x) && named_type_shape(*y)) {
        const long undecided = undecided_alias_pick_count();
        using Values = overload_internal::StructuralTypeIdentity::TypedValues;
        const Values values = overload_internal::StructuralTypeIdentity::typed_values(*x, *y, ti);
        if (values == Values::Differ) return false;
        if ((values == Values::Agree || x == &a) && same_named_spelling(*x, *y, ti)
            && ((x->kind != NodeKind::DecltypeExpr && y->kind != NodeKind::DecltypeExpr)
                || undecided_alias_pick_count() == undecided)) return true;
    }
    return same_type_by_structure(a, b, ti);
}

std::string_view conversion_function_member_key(const Scope* cls,
                                                const Node& name,
                                                const target::TargetInfo& ti) {
    const Node* wanted = name.kind == NodeKind::NameRef
                             && name.children.size() == 1 && name.children[0]
                         ? conv_target_of_operator_name(*name.children[0])
                         : nullptr;
    if (!wanted || !cls) return name.text;
    // The declared conversion-type-id of a non-template conversion
    // function (its OperatorName's one child).
    auto declared_target = [](const Declaration* d) -> const Node* {
        if (!d || d->kind != DeclKind::Function || d->is_template
            || !d->ast_node) {
            return nullptr;
        }
        for (const auto& c : d->ast_node->children) {
            if (c && c->kind == NodeKind::OperatorName) {
                return conv_target_of_operator_name(*c);
            }
        }
        return nullptr;
    };
    auto class_body = [](const Scope* s) -> const Scope* {
        if (s && s->kind == ScopeKind::TemplateParams) {
            for (const Scope* c : s->children) {
                if (c && c->kind == ScopeKind::Class) return c;
            }
        }
        return s;
    };
    std::vector<const Scope*> tier{class_body(cls)};
    std::vector<const Scope*> visited;
    for (int depth = 0; !tier.empty() && depth < 16; ++depth) {
        std::vector<const Scope*> next;
        for (const Scope* s : tier) {
            if (!s || std::find(visited.begin(), visited.end(), s)
                          != visited.end()) {
                continue;
            }
            visited.push_back(s);
            // The spelled key, where it is filed, is the answer as is.
            if (const auto* hit = s->find_direct(name.text);
                hit && !hit->empty()) {
                return name.text;
            }
            for (const auto& [key, decls] : s->by_name) {
                if (key.substr(0, 9) != "operator ") continue;
                for (const Declaration* d : decls) {
                    const Node* t = declared_target(d);
                    if (t && same_canonical_type(*t, *wanted, ti)) return key;
                }
            }
            if (s->owning_decl) {
                for (const Declaration* b : s->owning_decl->bases) {
                    if (b && b->introduced_scope) {
                        next.push_back(class_body(b->introduced_scope));
                    }
                }
            }
        }
        tier = std::move(next);
    }
    return name.text;
}

namespace overload_internal {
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
                    // #1561 — and the ARGS are spelled at `Pos::Arg`,
                    // like the NameRef-head sibling above: the #1040
                    // asymmetry turned into a different lookup once a
                    // default argument named a class of the template's
                    // own namespace. `a::X<int>` (default `U = D`, the
                    // filled `D` pinned to `a::D`) spelled
                    // `a::X<int, D>` here — the key of `a::X<int, ::D>`
                    // — and `a::X<int>::bump()` called that instance's
                    // `bump` (one static for two classes). The
                    // instance is filed under `a::X<int, a::D>`.
                    if (!canonical::spell_template_id(
                            head_leaf,
                            c->children.size() >= 2 ? c->children[1].get()
                                                    : nullptr,
                            canonical::spell_head_verbatim,
                            [](const Node& n, std::string& o, const target::TargetInfo& ti) {
                                return spell_tid_canonical(
                                    n, o, ti, /*allow_owner_prefix=*/true,
                                    /*allow_ns_prefix=*/true);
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
        if (head.kind == NodeKind::OperatorName && !head.ud_suffix.empty()) {   // `operator""_x<args>()`
            return {declared_name_of(head, st)};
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
        SmallVec<const Node*, 8> ctor_params;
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
    SmallVec<const Node*, 8> params;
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

// The number of arguments without which `ctor` cannot be called: a parameter pack takes none.
std::size_t ctor_needs_arguments(const Declaration& ctor) {
    const Node* const list = ctor.ast_node && ctor.ast_node->children.size() >= 2 ? ctor.ast_node->children[1].get()
                                                                                  : nullptr;
    if (!list || list->kind != NodeKind::ParamList) return 0;
    return static_cast<std::size_t>(std::count_if(list->children.begin(), list->children.end(), [](const NodePtr& p) {
        return p && p->kind == NodeKind::ParamDecl && !p->is_pack && p->children.size() < 3;
    }));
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
const Node* param_type_at(const Declaration& decl, int i) {
    if (!decl.ast_node) return nullptr;
    return param_type_at_node(*decl.ast_node, i);
}
const Node* param_type_at_node(const Node& d, int i) {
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
            const Declaration* const own = t.kind == NodeKind::QualifiedName && StructuralTypeIdentity::decl_in_template(*pin)
                ? member_in_instance(t, st, from) : nullptr;
            return own && own->kind == DeclKind::Type && own->introduced_scope ? own : pin;
        }
    }
    if (!from) return nullptr;
    std::vector<std::string_view> path;
    if (t.kind == NodeKind::NameRef) {
        path = {t.text};
    } else if (t.kind == NodeKind::QualifiedName) {
        path.reserve(t.children.size());
        for (const auto& c : t.children) {
            // `typename T::type` with `W::L` for `T`: the argument is one component.
            if (c->kind == NodeKind::QualifiedName) return class_decl_for_type(t, st, from, st.instance_registry());
            if (c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
        // `typename T::type` with the alias `X` of a function body for `T`: `from`, the scope of the template, does not
        // see that `X`, or sees another one.
        const Declaration* const head = path.empty() ? nullptr : t.children[0]->resolved_decl;
        if (head && head->kind == DeclKind::Type && !head->is_template && !head->is_dependent && head->name == path[0]
            && head->owning_scope && !scope_inside_template(head->owning_scope)) from = head->owning_scope;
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

// #1928 — #3162's rule (identity beats the name) for a TEMPLATE-ID:
// `found` is what the head's spelling names where the caller looks;
// the head itself was pinned where the type was WRITTEN. The two differ
// when the same word means something else at the use: `const N::st<D>& t`
// (`st` an alias template for `tp<char, D>`) inside a class with `using
// tp = N::tp<V>;` looked `tp` up in that class and went on to the
// alias's target, `N::tp<V>`: the receiver's own arguments were lost and
// the member of ANOTHER specialization ran. The pinned primary wins when
// it is a namespace-scope class template and `found` is declared in
// another scope — a different entity by construction — or is a
// specialization of it. A head that is not pinned, and one whose name
// reaches the template itself, keep `found`.
const Declaration* template_id_identity(const Node& tid,
                                        const Declaration* found) {
    if (!found || tid.kind != NodeKind::TemplateId || tid.children.empty()
        || !tid.children[0]) {
        return found;
    }
    const Declaration* primary = class_template_primary(*tid.children[0]);
    if (!primary || !primary->introduced_scope || !primary->owning_scope
        || (primary->owning_scope->kind != ScopeKind::Namespace
            && primary->owning_scope->kind != ScopeKind::Global)) {
        return found;
    }
    // In a class derived from `X<V>` the word `X` is the injected-class-name
    // of that base, one specialization; before `<` it names the template
    // ([temp.local]/1).
    const bool injected = found->kind == DeclKind::Type && !found->is_template
        && found->ast_node != primary->ast_node;
    if (found->owning_scope == primary->owning_scope && !injected) return found;
    return primary;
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
        // `resolve_class_decl_for_type` (deduce_types.cpp) and the CB-135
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

namespace {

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

}  // namespace

// Synthesise the `BuiltinType(Nullptr)` sentinel `infer_type` gives a
// `nullptr` argument (deduce_expressions.cpp's NullPtrLit case), so the peel chain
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
    if (n.kind == NodeKind::NameRef && scope_pred::is_class_or_enum(n.resolved_decl)) return nullptr;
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
    //
    // #3107 / #3062 — a pin to an alias declared OUTSIDE any template is
    // not that case: the alias is one entity wherever the name is read,
    // and the pin is what the name meant where it was written
    // ([basic.lookup.general]/1, [class.friend]/7). The bucket of the
    // scope asked from can hold a different, SAME-NAMED alias — one
    // declared after the parameter in the callee's namespace (`using str
    // = R; namespace N { int f(const str&); using str = P; }`), or the
    // namespace one beside a hidden friend whose parameter names its
    // class's own `str`.
    const Declaration* d = nullptr;
    const Declaration* pin = n.kind == NodeKind::NameRef ? n.resolved_decl
                                                          : nullptr;
    const bool stable_alias_pin = pin && !pin->is_dependent
        && (pin->kind == DeclKind::Type || pin->kind == DeclKind::TypeAlias)
        && pin->ast_node
        && (pin->ast_node->kind == NodeKind::UsingAliasDecl
            || pin->ast_node->kind == NodeKind::TypedefDecl)
        && pin->owning_scope && !scope_inside_template(pin->owning_scope);
    if (n.kind == NodeKind::NameRef && scope && !stable_alias_pin) {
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

namespace {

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

// Of two structurally equal nodes, is a name bound in one and still unbound
// in the other? The speller writes the unbound one as it stands (`int64_t`
// beside `long int`), which proves nothing.
bool a_pin_is_missing(const Node& a, const Node& b) {
    if (a.kind == NodeKind::NameRef || a.kind == NodeKind::QualifiedName) {
        auto pin = [](const Node& n) {
            const Node* leaf = n.children.empty() ? nullptr : n.children.back().get();
            return n.resolved_decl || !leaf ? n.resolved_decl : leaf->resolved_decl;
        };
        if ((pin(a) == nullptr) != (pin(b) == nullptr)) return true;
        if (a.kind == NodeKind::NameRef) return false;
    }
    const std::size_t n = std::min(a.children.size(), b.children.size());
    for (std::size_t i = 0; i < n; ++i) {
        const Node *x = a.children[i].get(), *y = b.children[i].get();
        if (!x || !y) continue;
        // A qualifier's own components are read through the whole name.
        if (a.kind == NodeKind::QualifiedName && x->kind == NodeKind::NameRef) continue;
        if (a_pin_is_missing(*x, *y)) return true;
    }
    return false;
}

// "These two nodes are structurally equal — is that equality real?"
// Answers false only when the canonical speller PROVES two types;
// anything it cannot establish keeps the historical acceptance.
bool structural_equality_is_type_identity(const Node& a, const Node& b, const target::TargetInfo& ti) {
    if (!pins_disagree(a, b)) return true;
    // An argument list has no spelling of its own: ask per argument.
    if (a.kind == NodeKind::TemplateArgList && b.kind == a.kind
        && a.children.size() == b.children.size()) {
        for (std::size_t i = 0; i < a.children.size(); ++i) {
            if (a.children[i] && b.children[i]
                && !structural_equality_is_type_identity(*a.children[i], *b.children[i], ti)) {
                return false;
            }
        }
        return true;
    }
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
    return sa == sb || a_pin_is_missing(a, b);
}

}  // namespace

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
        // `: std::ostringstream`: what an alias names is the class it stands for.
        if (!bd || !bd->ast_node || bd->ast_node->kind != NodeKind::ClassDecl) {
            if (const Declaration* made = class_instance_for_type(base_t, st, derived->owning_scope,
                                                                  st.instance_registry())) bd = made;
        }
        if (bd && derives_from_spelled_base(bd, target, st, depth + 1, seen)) {
            return true;
        }
    }
    return false;
}

}  // namespace overload_internal

// #2898 — overload.h: the TemplateId-headed member-type lookup for the
// trait readers outside this file.
bool qualified_name_has_template_id(const Node& name) {
    if (name.kind != NodeKind::QualifiedName) return false;
    for (const auto& c : name.children) {
        if (c && c->kind == NodeKind::TemplateId) return true;
    }
    return false;
}

const Declaration* qualified_member_type_decl(const Node& qname,
                                              SymbolTable& st,
                                              const Scope* scope) {
    return resolve_qname_member(qname, st, scope);
}

bool qualified_name_head_unmaterialized(const Node& name, SymbolTable& st,
                                        const Scope* scope) {
    if (name.kind != NodeKind::QualifiedName || name.is_dependent
        || name.children.size() < 2) {
        return false;
    }
    const Node* head = name.children[name.children.size() - 2].get();
    return head && head->kind == NodeKind::TemplateId && !head->is_dependent
        && !class_decl_for_type(*head, st, scope ? scope : &st.root(),
                                st.instance_registry());
}

namespace overload_internal {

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

}  // namespace overload_internal

// Declared in overload.h (#2902).
const Declaration* class_instance_for_type(const Node& type, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry) {
    const Declaration* found = class_decl_for_type(type, st, scope, registry);
    if (found && !found->template_decl_node) {
        const NodePtr whole = StructuralTypeIdentity::decl_in_template(*found) ? member_asked_in_instance(type) : nullptr;
        const Declaration* const own = whole ? class_decl_for_type(*whole, st, scope, registry) : nullptr;
        return own && !own->template_decl_node ? own : found;
    }
    // An alias-template id (`ANC<int>` for `template<class T> using ANC =
    // NC<T>`) or a member alias of an instance (`Tr<int>::B`) written in
    // an INSTANCE names the class its alias denotes; read it as if that
    // had been written (the one reducer, instantiate.h).
    NodePtr reduced = deep_copy(type);
    reduce_inferred_alias_ids(reduced, st);
    // `using I = decltype(v.begin());`: the class that the expression has.
    if (const Node* const named = reduced ? peel_type_alias_chain(reduced.get(), st, scope, registry) : nullptr; named) {
        NodePtr behind = named->kind == NodeKind::DecltypeExpr ? reduce_decltype_template_arg(*named, st, scope)
                                                               : deep_copy(*named);
        reduced = std::move(behind);
    }
    if (!reduced || types_equal(*reduced, type)) return found;
    const Declaration* again = class_decl_for_type(*reduced, st, scope, registry);
    if (again && !again->template_decl_node) return again;
    return found;
}

// Declared in overload.h: also read by the special-member analysis
// (intrinsics.cpp `copyability_state`, #2902).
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
        // #2921 — a NULL slot too: a base the scope builder cannot name,
        // e.g. through a member alias of a specialisation
        // (`struct B9 : Tr<int>::B`), is the class the specifier's type
        // denotes once that instance can be read.
        for (std::size_t i = 0; i < out.size(); ++i) {
            // So is a member class of a template, `R::In` with `using R = Out<int>;`.
            if (out[i] && !out[i]->template_decl_node && !StructuralTypeIdentity::decl_in_template(*out[i])) continue;
            const Node* spec = specs[i];
            if (spec->children.empty() || !spec->children[0]) continue;
            // The class that a base names, once it is made and found without a guess, stays the same.
            static std::unordered_map<std::uint64_t, const Declaration*> made;
            if (const auto it = made.find(spec->serial); it != made.end()) {
                out[i] = it->second;
                continue;
            }
            const long guesses = undecided_alias_pick_count();
            const Declaration* inst = class_instance_for_type(
                *spec->children[0], st, inner ? inner : cd->introduced_scope,
                registry);
            if (inst && inst != cd && !inst->template_decl_node
                && inst->introduced_scope) {
                out[i] = inst;
                // `In` of the template stands for `Out<int>::In` until that is made.
                const bool stands_for = StructuralTypeIdentity::decl_in_template(*inst) && !StructuralTypeIdentity::decl_in_template(*cd);
                if (undecided_alias_pick_count() == guesses && !stands_for) made[spec->serial] = inst;
            }
        }
        return out;
    }

namespace overload_internal {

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
const Declaration* enum_decl_of_type_node(const Node* probe,
                                          bool peel_refs,
                                          SymbolTable& st,
                                          const Scope* scope) {
    for (int hops = 0; hops < 64; ++hops) {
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
        } else if (qualified_name_has_template_id(*probe)) {
            // #2898 — `G<long>::E`: a member of a specialisation is
            // looked up in the materialised instance, whose copy of the
            // enumeration carries the substituted underlying type
            // (`enum E : T` of `H<long>`); ordinary lookup cannot walk a
            // template-id component.
            found = resolve_qname_member(*probe, st, scope);
            if (!found) found = member_in_instance(*probe, st, scope);
            if (!found || !found->ast_node) return nullptr;
        } else if (const Declaration* const own = member_in_instance(*probe, st, scope)) {   // `VI::N::E`
            found = own;
            if (!found->ast_node) return nullptr;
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
        if (found->ast_node->kind == NodeKind::EnumDecl) {
            const Declaration* const own = StructuralTypeIdentity::decl_in_template(*found)
                ? member_in_instance(*probe, st, scope) : nullptr;
            return own && own->ast_node && own->ast_node->kind == NodeKind::EnumDecl ? own : found;
        }
        if (found->kind != DeclKind::Type) return nullptr;
        const Node* tgt = ast_helpers::alias_target_of(*found->ast_node);
        if (!tgt) return nullptr;
        probe = tgt;
        if (found->owning_scope) scope = found->owning_scope;
    }
    return nullptr;
}

}  // namespace overload_internal

// #731 — expose the registry-key RETRY speller (defaults completed
// recursively from the head template's params) to `infer_type`'s
// MemberAccess receiver lookup in deduce_expressions.cpp. A receiver whose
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

bool types_equal_with_identity(const Node& a, const Node& b, const target::TargetInfo& ti) {
    return types_equal(a, b) && structural_equality_is_type_identity(a, b, ti);
}
