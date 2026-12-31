#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[typedef, VarDecl(Type, Name)]` → TypedefDecl(Type, Name).
// The VarDecl rule already folds `Type Name ;` into a `VarDecl` even
// after the `typedef` keyword (the `typedef` sits as a sibling). We
// piggy-back on that and just rewrite the resulting pair.
class TypedefDeclRule : public Rule {
public:
    std::string_view name() const override { return "typedef-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Typedef; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            // In-function typedef — `typedef int* IntPtr;` inside a
            // Block. Without this the typedef stays as a raw `TokenKw`
            // sibling of a `VarDecl`, so traits / aliases that consult
            // `resolved_decl->ast_node->kind == TypedefDecl` (e.g.
            // `__is_pointer` peeling through aliases) miss it.
            || k == NodeKind::Block
            || k == NodeKind::ParenGroup;   // `for (typedef int I; I x : a)`
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Typedef)) return {};
        // `typedef typename Trait<T>::type Name;` — the disambiguating
        // `typename` sits between the keyword and the VarDecl that the
        // var-decl rule folded, so the plain `[typedef, VarDecl]`
        // window misses it and the whole declaration stays as loose
        // `TokenKw typedef / TokenKw typename / VarDecl` siblings —
        // invisible to lookup, so the alias never names a type. The
        // keyword carries no semantic weight here (the slot after it
        // is already type-shaped), so just skip over it. CB-97.
        long v_off = is_kw(peek(p, i, 1), KeywordId::Typename) ? 2 : 1;
        // `typedef struct { int x; } T;` — [dcl.typedef] the decl-
        // specifier-seq may itself contain a class-specifier. class-decl
        // folds that class on its own and hands the declarator its type
        // name (#566), so the window here is
        // `[typedef, ClassDecl, VarDecl]`, not the plain
        // `[typedef, VarDecl]` the rule was written for.
        std::size_t spec_idx = SIZE_MAX;
        if (const Node* spec = peek(p, i, v_off);
            spec && (spec->kind == NodeKind::ClassDecl
                     // `typedef enum { … } T;` — the enum counterpart,
                     // folded by enum-decl the same way (#584).
                     || spec->kind == NodeKind::EnumDecl)) {
            spec_idx = index_alive_offset(p, i, v_off);
            ++v_off;
        }
        const Node* v = peek(p, i, v_off);
        // #2926 — `typedef void F2();` declares F2 a typedef-name for
        // the FUNCTION TYPE `void()` ([dcl.typedef]/1), but its
        // declarator has the shape of a function declaration, which
        // func-decl folds first; left as `[typedef, FuncDecl]` the name
        // was registered as a function and `__is_function(F2)` was
        // false. Rebuild the declarator as the FunctionType a type-id
        // `void()` parses to — return type, ParamList, a written
        // exception specification, and the cv / ref qualifiers of an
        // abominable function type — under a TypedefDecl. A declarator
        // only a function declaration can have (a definition marker, a
        // requires-clause, a contract, a qualified or operator name)
        // stays as it was.
        if (v && v->kind == NodeKind::FuncDecl && spec_idx == SIZE_MAX) {
            if (v->children.size() < 3 || !v->children[0] || !v->children[1]
                || v->children[1]->kind != NodeKind::NameRef || !v->children[2]
                || v->children[2]->kind != NodeKind::ParamList
                || v->is_defaulted || v->is_deleted || v->is_pure_virtual
                || v->is_final) {
                return {};
            }
            for (std::size_t c = 3; c < v->children.size(); ++c) {
                if (!v->children[c]
                    || v->children[c]->kind != NodeKind::NoexceptSpec) {
                    return {};
                }
            }
            const std::size_t f_idx = index_alive_offset(p, i, v_off);
            Node& fd = *p.children[f_idx];
            auto fnt = fresh(NodeKind::FunctionType, fd, fd);
            fnt->keyword_id = fd.keyword_id;
            fnt->is_volatile_method = fd.is_volatile_method;
            fnt->punct_id = fd.punct_id;
            fnt->is_noexcept = fd.is_noexcept;
            NodePtr name = std::move(fd.children[1]);
            fnt->children.push_back(std::move(fd.children[0]));
            fnt->children.push_back(std::move(fd.children[2]));
            for (std::size_t c = 3; c < fd.children.size(); ++c) {
                attach_exception_condition(*fnt, std::move(fd.children[c]));
            }
            auto rep = fresh(NodeKind::TypedefDecl, *k, fd);
            rep->children.push_back(std::move(fnt));
            rep->children.push_back(std::move(name));
            return {f_idx + 1 - i, std::move(rep)};
        }
        // `typedef int T __attribute__((aligned(16)));`: its attributes stand before the declaration, and `aligned` hangs on the
        // name already (the decl-modifier rule).
        const bool with_attributes = v && v->kind == NodeKind::DeclModifierList
            && std::all_of(v->children.begin(), v->children.end() - 1, [](const NodePtr& c) { return c && c->kind == NodeKind::AttributeList; });
        if (with_attributes) v = v->children.back().get();
        if (!v || v->kind != NodeKind::VarDecl) return {};
        // A typedef has no initializer ([dcl.typedef]/1): `(K)` behind the name is a parameter clause that nobody has read.
        if (v->children.size() != 2) return {};

        auto rep = fresh(NodeKind::TypedefDecl, *k, *v);
        const std::size_t v_idx = index_alive_offset(p, i, v_off);
        Node& declared = with_attributes ? *p.children[v_idx]->children.back() : *p.children[v_idx];
        rep->children.push_back(std::move(declared.children[0]));
        rep->children.push_back(std::move(declared.children[1]));
        if (spec_idx != SIZE_MAX) {
            // Both nodes survive, in source order: the class definition
            // takes the replacement slot and the alias that names it
            // rides back as `trailing`.
            return {v_idx + 1 - i, std::move(p.children[spec_idx]),
                    std::move(rep), {}};
        }
        return {v_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_typedef_decl_rule() { return std::make_unique<TypedefDeclRule>(); }
