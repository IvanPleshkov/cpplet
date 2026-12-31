#include "semantics/validate_undeclared_names.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>

namespace {

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    // Every name the translation unit declares anywhere, in any scope.
    // The second gate: a name is reported only when ordinary lookup
    // misses it AND nothing in the TU declares it under that spelling.
    // That makes the pass immune to the shapes whose declaring scope is
    // not on the lookup chain the AST suggests — template parameters of
    // a head the parser failed to attach to its declaration, closure
    // captures rewritten by `lower_lambdas`, members reached through an
    // instantiated base — at the cost of missing a typo that happens to
    // collide with an unrelated declaration elsewhere.
    // ONE position no longer consults it: the type slot of an object
    // declaration goes through `report_type` (#1065), which demands
    // reachability by lookup. The unattached-head shape is kept out of
    // that slot structurally instead — see `decl_children`.
    std::unordered_set<std::string_view> all_names;
    // #1787 — the second walk: the bodies of classes WITH bases, which
    // the undeclared-name walk never enters (`decl`, ClassDecl arm),
    // checked for the ambiguous-member rule ONLY. Every other report
    // is off in this mode.
    bool ambiguity_only = false;
    bool definition_context_only = false;

    static DiagnosticLocation loc_of(const Node& n) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(n.start_loc.line);
        loc.column = static_cast<std::uint32_t>(n.start_loc.column);
        return loc;
    }

    // Does the translation unit declare `name` anywhere visible from
    // `from`? Ambiguity counts as "declared" — that is a different
    // diagnostic, not this one's business.
    bool declared(std::string_view name, Scope* from) const {
        if (name.empty()) return true;
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = from;
        req.kind = LookupKind::Ordinary;
        // #1708 — the body of a hoisted closure of a lambda written in a
        // TEMPLATE is lexically inside that template
        // ([expr.prim.lambda.closure]/2): `template<class U> int run() {
        // auto m = [this]() { U u = U(2); … }; }` names `U`. Lookup's
        // edge rule 1 skips every template scope past the closure's
        // `lambda_enclosing` edge, because a BINDING made there from the
        // never-re-substituted primary closure would be wrong; this pass
        // asks only whether the name is declared, so it drops rule 1 and
        // keeps the capture filter and [basic.scope.pdecl] (rules 2 and
        // 3): an alias declared AFTER the lambda stays undeclared.
        req.lambda_template_stop = false;
        LookupResult res = lookup(st, req);
        if (res.found_any() || res.is_ambiguous) return true;
        // #3381 — a base that the instances name later (`struct A : pick<true>::type`) can declare it.
        const auto& waiting = st.classes_with_unnamed_base;
        for (const Scope* s = waiting.empty() ? nullptr : from; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
            if (s->kind == ScopeKind::Class && std::count(waiting.begin(), waiting.end(), s->owning_decl)) return true;
        // A member of `base<int>`, a base that is not made yet: lookup reads the functions of its template alone.
        for (const Scope* s = from; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
            bool unknown = false;
            if (s->kind == ScopeKind::Class && s->owning_decl
                && (uninstantiated_base_member(st, s->owning_decl, name, &unknown, /*unqualified=*/true) || unknown)) return true;
        }
        // The closure of a lambda in a member initializer or a default argument has no such edge.
        for (const Scope* s = from; s; s = s->parent) {
            if (s->kind != ScopeKind::Class || s->lambda_enclosing || !s->owning_decl
                || s->owning_decl->name.substr(0, 8) != "__lambda") continue;
            Scope* const site = st.lambda_site(s->owning_decl->name);
            return !site || declared(name, site);   // of a template parameter's default no place is known
        }
        return false;
    }

    // #1787 — [class.member.lookup]/6: an unqualified name that the
    // class declares nothing of and that reaches it from two base
    // SUBOBJECTS as two different members is ill-formed ("member 'x'
    // found in multiple base classes"). walk_chain already computes
    // that verdict (`collect_from_bases` flags a second path adding a
    // DIFFERENT Declaration — a static member, an enumerator or a type
    // reached twice is the same Declaration and never flags, and a
    // virtual base is one subobject); before, nothing read it and the
    // lowering left a Placeholder the interpreter trapped on. One-sided
    // like every validate_* pass — fires only when the verdict is
    // provably the standard's:
    //   - not in a template (a dependent base may still supply or hide
    //     the name per instance), and every candidate a member of a
    //     plain, non-template class;
    //   - every candidate a data member or a member function, from at
    //     least two distinct classes;
    //   - (H6) the dominance shape of [class.member.lookup]/6 — a
    //     virtual base's member hidden by a derived one along every
    //     path, #1790 — is modelled by the walk now: a dominated set
    //     never reaches the verdict, so a candidate class that is a
    //     base of another's needs no guard (`D : L, A` with `L : A`
    //     hiding `A::x` IS ambiguous: two A subobjects).

    static const Declaration* member_owner(const Declaration* d) {
        if (!d || !d->owning_scope) return nullptr;
        if (!scope_pred::is_class(d->owning_scope)) return nullptr;
        if (scope_inside_template(d->owning_scope)) return nullptr;
        const Declaration* o = d->owning_scope->owning_decl;
        if (!o || o->is_template || o->is_specialization) return nullptr;
        return o;
    }

    static bool chain_has_derived_class(const Scope* s) {
        for (; s; s = s->parent) {
            if (scope_pred::is_class(s) && s->owning_decl
                && !s->owning_decl->bases.empty()) {
                return true;
            }
        }
        return false;
    }

    void report_ambiguous_member(const Node& n, Scope* s) {
        if (n.text.empty() || !s) return;
        if (scope_inside_template(s)) return;
        if (!chain_has_derived_class(s)) return;
        LookupRequest req;
        req.path.push_back(n.text);
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (!res.is_ambiguous || res.candidates.size() < 2) return;
        std::vector<const Declaration*> owners;
        for (const Declaration* d : res.candidates) {
            if (!d || (d->kind != DeclKind::Variable
                       && d->kind != DeclKind::Function)) {
                return;
            }
            const Declaration* o = member_owner(d);
            if (!o) return;
            bool seen = false;
            for (const Declaration* q : owners) {
                if (q == o) { seen = true; break; }
            }
            if (!seen) owners.push_back(o);
        }
        if (owners.size() < 2) return;
        // H6 r2 — the verdict must be PROVEN: a class on the chain
        // whose base walk met an unknown base (a null `bases` slot —
        // `W<int>::V`, a decltype base) is undecided, and stays silent.
        for (const Scope* c = s; c; c = c->parent) {
            if (!scope_pred::is_class(c) || !c->owning_decl
                || c->owning_decl->bases.empty()) {
                continue;
            }
            std::vector<Declaration*> probe;
            bool amb = false, undecided = false;
            collect_class_base_members(c->owning_decl, n.text, probe, amb,
                                       &undecided);
            if (undecided) return;
        }
        diag.error(loc_of(n), "member '" + std::string(n.text)
                                  + "' found in multiple base classes"
                                    " of different types");
    }

    void report(const Node& n, Scope* s) {
        if (n.text.empty()) return;
        if (definition_context_only) {
            if (n.is_global_qualified) return;
            LookupRequest req;
            req.path = {n.text};
            req.from_scope = s;
            req.tu = n.tu_index;
            req.definition_context = true;
            if (lookup(st, req).dependent_base_only)
                diag.error(loc_of(n), "unqualified name '" + std::string(n.text)
                    + "' is not visible in the template definition (member of a dependent base)");
            return;
        }
        if (ambiguity_only) {
            report_ambiguous_member(n, s);
            return;
        }
        if (all_names.count(n.text) != 0) return;
        if (declared(n.text, s)) return;
        diag.error(loc_of(n), "use of undeclared identifier '"
                                  + std::string(n.text) + "'");
    }

    // The callee slot of `f(args)` written as a bare identifier. Same
    // two gates as `report`, plus one more: every compiler intrinsic is
    // spelled `__name` and is backed by no declaration anywhere
    // (`try_fold_intrinsic_call` bails on any name without the `__`
    // prefix, intrinsics.cpp), so reserved-identifier callees are the
    // one shape this pass must not claim is undeclared.
    void callee(const Node& n, Scope* s) {
        // Dependent calls may find a namespace function through ADL
        // at instantiation. The evaluated-call validator owns those.
        if (definition_context_only) return;
        if (n.text.size() >= 2 && n.text[0] == '_' && n.text[1] == '_') return;
        report(n, s);
    }

    Scope* scope_in(Node& n, Scope* outer) const {
        Scope* s = st.scope_for(&n);
        return s ? s : outer;
    }

    Node* child(Node& n, std::size_t i) const {
        return i < n.children.size() ? n.children[i].get() : nullptr;
    }

    // ---- expressions -----------------------------------------------

    static bool is_expr_kind(NodeKind k) {
        switch (k) {
            case NodeKind::NameRef:
            case NodeKind::ParenExpr:
            case NodeKind::UnaryOp:
            case NodeKind::PostfixUnaryOp:
            case NodeKind::SizeofExpr:
            case NodeKind::NoexceptExpr:
            case NodeKind::ThrowExpr:
            case NodeKind::CoAwaitExpr:
            case NodeKind::CoYieldExpr:
            case NodeKind::DeleteExpr:
            case NodeKind::BinaryOp:
            case NodeKind::SubscriptExpr:
            case NodeKind::TernaryExpr:
            case NodeKind::CommaExpr:
            case NodeKind::ArgList:
            case NodeKind::InitList:
            case NodeKind::CallExpr:
            case NodeKind::MemberAccess:
            case NodeKind::CastExpr:
            case NodeKind::DesignatedInit:
                return true;
            default:
                return false;
        }
    }

    void expr(Node* n, Scope* s) {
        if (!n) return;
        Scope* inner = scope_in(*n, s);
        switch (n->kind) {
            case NodeKind::NameRef:
                report(*n, inner);
                return;
            // Single-operand shapes.
            case NodeKind::ParenExpr:
            case NodeKind::UnaryOp:
            case NodeKind::PostfixUnaryOp:
            case NodeKind::SizeofExpr:
            case NodeKind::NoexceptExpr:
            case NodeKind::ThrowExpr:
            case NodeKind::CoAwaitExpr:
            case NodeKind::CoYieldExpr:
            case NodeKind::DeleteExpr:
                expr(child(*n, 0), inner);
                return;
            // Every child is an operand.
            case NodeKind::BinaryOp:
            case NodeKind::SubscriptExpr:
            case NodeKind::TernaryExpr:
            case NodeKind::CommaExpr:
            case NodeKind::ArgList:
            case NodeKind::InitList:
                for (auto& c : n->children) expr(c.get(), inner);
                return;
            // Children = (callee, ArgList). A bare-NameRef callee is
            // checked through `callee` rather than `expr`: it has its own
            // exemption for compiler intrinsics, which no declaration
            // backs (#258).
            case NodeKind::CallExpr:
                if (Node* c0 = child(*n, 0)) {
                    if (c0->kind == NodeKind::NameRef) callee(*c0, inner);
                    else expr(c0, inner);
                }
                for (std::size_t i = 1; i < n->children.size(); ++i) {
                    expr(child(*n, i), inner);
                }
                return;
            // Children = (object Expr, NameRef member) — the member name
            // is looked up in the object's class, not here.
            case NodeKind::MemberAccess:
                expr(child(*n, 0), inner);
                return;
            // Children = (Type, Expr).
            case NodeKind::CastExpr:
                expr(child(*n, 1), inner);
                return;
            // Children = (NameRef field, Expr init).
            case NodeKind::DesignatedInit:
                expr(child(*n, 1), inner);
                return;
            // Literals, lambdas, `new`, template-ids, qualified names,
            // fold expressions, reflection, … — not modelled, not walked.
            default:
                return;
        }
    }

    // ---- statements ------------------------------------------------

    static bool is_stmt_kind(NodeKind k) {
        switch (k) {
            case NodeKind::Block:
            case NodeKind::ExprStmt:
            case NodeKind::ReturnStmt:
            case NodeKind::CoReturnStmt:
            case NodeKind::IfStmt:
            case NodeKind::WhileStmt:
            case NodeKind::DoStmt:
            case NodeKind::ForStmt:
            case NodeKind::RangeForStmt:
            case NodeKind::SwitchStmt:
            case NodeKind::CaseLabel:
            case NodeKind::LabelStmt:
            case NodeKind::TryStmt:
            case NodeKind::CatchClause:
            case NodeKind::VarDecl:
            case NodeKind::StructuredBindingDecl:
            case NodeKind::StaticAssertDecl:
            case NodeKind::ContractAssertStmt:
            case NodeKind::UsingAliasDecl:
            case NodeKind::TypedefDecl:
                return true;
            default:
                return false;
        }
    }

    // A slot that may hold either a statement or an expression (loop and
    // branch headers, block members).
    void any(Node* n, Scope* s) {
        if (!n) return;
        if (is_stmt_kind(n->kind)) stmt(*n, s);
        else if (is_expr_kind(n->kind)) expr(n, s);
    }

    void stmt(Node& n, Scope* s) {
        Scope* inner = scope_in(n, s);
        switch (n.kind) {
            case NodeKind::Block:
            case NodeKind::ExprStmt:
            case NodeKind::ReturnStmt:
            case NodeKind::CoReturnStmt:
            case NodeKind::IfStmt:
            case NodeKind::WhileStmt:
            case NodeKind::DoStmt:
            case NodeKind::ForStmt:
            case NodeKind::SwitchStmt:
            case NodeKind::CaseLabel:
            case NodeKind::TryStmt:
            case NodeKind::StaticAssertDecl:
            case NodeKind::ContractAssertStmt:
                for (auto& c : n.children) any(c.get(), inner);
                return;
            // Children = (Type, NameRef, range-Expr, body).
            case NodeKind::RangeForStmt:
                any(child(n, 2), inner);
                any(child(n, 3), inner);
                return;
            // Children = (NameRef label, Stmt).
            case NodeKind::LabelStmt:
                any(child(n, 1), inner);
                return;
            // Children = [ParamDecl,] Block — the handler's parameter
            // declares a name, it does not use one.
            case NodeKind::CatchClause:
                for (auto& c : n.children) {
                    if (c && c->kind == NodeKind::Block) any(c.get(), inner);
                }
                return;
            case NodeKind::VarDecl:
                var_decl(n, inner, /*check_type=*/true);
                return;
            // Children = (Type, BracketGroup(names), Init).
            case NodeKind::StructuredBindingDecl:
                any(child(n, 2), inner);
                return;
            case NodeKind::UsingAliasDecl:
            case NodeKind::TypedefDecl:
                alias_target(n, inner);
                return;
            default:
                return;
        }
    }

    // ---- declarations ----------------------------------------------

    // A bare-identifier TYPE slot (#1065). Unlike `report`, this does
    // NOT consult `all_names`: a type name must be REACHABLE by ordinary
    // lookup from the use site, not merely spelled somewhere in the TU.
    // `namespace ns { using T = int; } int main() { T x; }` declares `T`
    // in the TU and reaches it from nowhere, and the `all_names` gate
    // turned that into a silent untyped local (`(Local x ?)`) instead of
    // a diagnostic. The gate stays on every other position. Of the
    // three shapes it protects, two cannot reach this slot at all —
    // `decl` never descends into a based class or a lambda body, and a
    // data member's type is not checked — but the third, a template
    // parameter of a head the parser failed to attach, DOES reach it
    // (std/regex's `regex_iterator`, five std tests). It is handled
    // structurally instead, in `decl_children` below: without that,
    // dropping the gate here turns those valid programs into errors.
    void report_type(const Node& t, Scope* s) {
        if (ambiguity_only || t.text.empty()) return;
        // Reserved spellings are the compiler's own; nothing declares
        // them (same exemption as an intrinsic callee).
        if (t.text.size() >= 2 && t.text[0] == '_' && t.text[1] == '_') return;
        if (declared(t.text, s)) return;
        diag.error(loc_of(t), "use of undeclared identifier '"
                                  + std::string(t.text) + "'");
    }

    // #1104 — a QUALIFIED type slot (`std::string_view sv("|sv");` with
    // <string_view> never included: std/string only forward-declares
    // `basic_string_view`, and nothing declares `string_view`). Before
    // this the local was untyped (`(Local sv ?)`), the raw initializer
    // sat in the class slot, and `out += sv` trapped inside `append`
    // reading `_data` off a `const char*`. Three one-sided gates: every
    // component is a bare name, the PREFIX resolves (a namespace or
    // class the TU knows), and the leaf is spelled by NO declaration
    // anywhere in the TU (`all_names`) — so a name reachable through a
    // using-directive, a re-opened namespace, or a template member the
    // walk cannot see stays silent, as on every other position.
    void report_qualified_type(const Node& q, Scope* s) {
        if (ambiguity_only || q.children.size() < 2) return;
        LookupRequest req;
        for (const auto& c : q.children) {
            if (!c || c->kind != NodeKind::NameRef || c->text.empty()) return;
            req.path.push_back(c->text);
        }
        const Node& leaf = *q.children.back();
        if (leaf.text.size() >= 2 && leaf.text[0] == '_' && leaf.text[1] == '_') return;
        if (all_names.count(leaf.text) != 0) return;
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult full = lookup(st, req);
        if (full.found_any() || full.is_ambiguous) return;
        LookupRequest pre = req;
        pre.path.pop_back();
        LookupResult head = lookup(st, pre);
        if (!head.found_any() && !head.is_ambiguous) return;
        std::string prefix;
        for (std::size_t i = 0; i + 1 < q.children.size(); ++i) {
            if (i) prefix += "::";
            prefix.append(q.children[i]->text.data(), q.children[i]->text.size());
        }
        diag.error(loc_of(leaf), "no type named '" + std::string(leaf.text)
                                     + "' in '" + prefix + "'");
    }

    // #2900 — a TEMPLATE-ID type slot whose template name is declared
    // nowhere (`nosuch<int> f;`, `q::d::nosuch<int, 0> f;` — clang: "no
    // template named 'nosuch'"). The plain spellings of the same slot
    // were already diagnosed by `report_type` / `report_qualified_type`;
    // the template-id spelling escaped both, and the variable was
    // silently accepted. The head gets the SAME gates as those two: a
    // bare head must be reachable by ordinary lookup from the use site;
    // a qualified head is reported only when its prefix resolves and no
    // declaration anywhere in the TU spells the leaf (`all_names`).
    void report_template_id_head(const Node* t, Scope* s) {
        if (ambiguity_only || !t) return;
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()
            && t->children[0]) {
            t = t->children[0].get();
        }
        if (t->kind != NodeKind::TemplateId || t->children.empty()) return;
        const Node* head = t->children[0].get();
        if (!head) return;
        if (head->kind == NodeKind::NameRef) {
            if (head->text.empty()) return;
            if (head->text.size() >= 2 && head->text[0] == '_'
                && head->text[1] == '_') {
                return;
            }
            if (declared(head->text, s)) return;
            diag.error(loc_of(*head), "no template named '"
                                          + std::string(head->text) + "'");
            return;
        }
        if (head->kind != NodeKind::QualifiedName || head->children.size() < 2) {
            return;
        }
        LookupRequest req;
        for (const auto& c : head->children) {
            if (!c || c->kind != NodeKind::NameRef || c->text.empty()) return;
            req.path.push_back(c->text);
        }
        const Node& leaf = *head->children.back();
        if (leaf.text.size() >= 2 && leaf.text[0] == '_' && leaf.text[1] == '_') return;
        if (all_names.count(leaf.text) != 0) return;
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult full = lookup(st, req);
        if (full.found_any() || full.is_ambiguous) return;
        LookupRequest pre = req;
        pre.path.pop_back();
        LookupResult pfx = lookup(st, pre);
        if (!pfx.found_any() && !pfx.is_ambiguous) return;
        std::string prefix;
        for (std::size_t i = 0; i + 1 < head->children.size(); ++i) {
            if (i) prefix += "::";
            prefix.append(head->children[i]->text.data(),
                          head->children[i]->text.size());
        }
        diag.error(loc_of(leaf), "no template named '" + std::string(leaf.text)
                                     + "' in '" + prefix + "'");
    }

    // Children = (Type, NameRef[, Init]). The type slot is checked only
    // for an object declaration written with a bare identifier type;
    // every wrapped form (pointer, reference, array, template-id,
    // qualified) resolves elsewhere. `check_type` is false for data
    // members: a member's type may be a TEMPLATE PARAMETER of the
    // enclosing template reaching the slot through a lambda's closure
    // class (std/thread:67 `template<class F> thread(F f, ...)` — the
    // closure's field is typed `F`, which this pass, walking the
    // closure as a plain class, cannot see declared), so the slot
    // stays one-sided until closures carry their template context.
    // (c4 2026-09-25: the std/chrono `string` / `runtime_error` /
    // `string_view` holes this comment used to name are FIXED — chrono
    // includes what it uses — and the `namespace std` exemption the
    // signature / base arms once had is gone; a 151-header scan with
    // BOTH exemptions removed fails only std/thread:67.)
    void var_decl(Node& n, Scope* s, bool check_type) {
        if (check_type) {
            if (Node* t = child(n, 0)) {
                Scope* const around = s;
                // The type of `decltype(S::p) S::p;` is the one written in `S` (scope_builder.cpp).
                if (const Scope* const written = st.scope_for(ast_helpers::peel_cv(t))) s = const_cast<Scope*>(written);
                if (t->kind == NodeKind::NameRef) report_type(*t, s);
                // #1104 — `std::string_view sv(...)`, also under `const`.
                const Node* q = t;
                if (q->kind == NodeKind::QualifiedType && !q->children.empty()
                    && q->children[0]) {
                    q = q->children[0].get();
                }
                if (q->kind == NodeKind::QualifiedName) report_qualified_type(*q, s);
                report_template_id_head(t, s);  // #2900
                s = around;
            }
        }
        any(child(n, 2), s);
    }

    // Does this class introduce base classes? Members inherited from a
    // base — especially a dependent or instantiated one — are not
    // reliably visible to `lookup` at this point, so based classes are
    // skipped wholesale.
    static bool has_bases(const Node& cls) {
        for (const auto& c : cls.children) {
            if (c && (c->kind == NodeKind::BaseSpec
                      || c->kind == NodeKind::BaseSpecList)) {
                return true;
            }
        }
        return false;
    }

    // Does `decl` treat this kind as a declaration proper (as opposed
    // to token debris the switch below drops on the floor)?
    static bool is_decl_kind(NodeKind k) {
        switch (k) {
            case NodeKind::TemplateDecl:
            case NodeKind::NamespaceDecl:
            case NodeKind::NamespaceBody:
            case NodeKind::DeclModifierList:
            case NodeKind::ClassBody:
            case NodeKind::ClassDecl:
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
            case NodeKind::CtorDef:
            case NodeKind::CtorDecl:
            case NodeKind::DtorDef:
            case NodeKind::VarDecl:
            case NodeKind::FieldDecl:
            case NodeKind::StaticAssertDecl:
            case NodeKind::UsingAliasDecl:
            case NodeKind::TypedefDecl:
                return true;
            default:
                return false;
        }
    }

    // Walk a declaration container's children, skipping the ONE
    // declaration that follows an UNFOLDED template head (#1065).
    //
    // The parser does not fold every template head. A head whose
    // parameter carries a `typename`-qualified default argument —
    // `template<class BidirIt, class CharT = typename
    // iterator_traits<BidirIt>::value_type, …>` (std/regex:1369,
    // `regex_iterator`) — is rejected by `template-decl`'s
    // type-parameter branch, so the head stays as loose `template` `<`
    // … `>` tokens next to a ClassDecl/FuncDef that was never joined to
    // it. Its parameters then declare nothing, exist in no scope, and
    // every use of one inside the body looks like an undeclared name.
    // That is precisely the shape `all_names` was protecting (see its
    // comment above) and precisely the shape the type slot can no
    // longer lean on it for. Recognise it structurally instead: a
    // `template` keyword or a stray `TemplateParamList` sitting as a
    // SIBLING of a declaration (in a folded `TemplateDecl` the list is
    // a CHILD, never a sibling) marks the declaration that follows as
    // one whose template scope was lost, and this pass has nothing
    // trustworthy to say about it.
    void decl_children(Node& n, Scope* inner, bool in_class) {
        bool pending_head = false;
        for (auto& c : n.children) {
            if (!c) continue;
            if (c->kind == NodeKind::TemplateParamList
                || (c->kind == NodeKind::TokenKw
                    && c->keyword_id == KeywordId::Template)) {
                pending_head = true;
                continue;
            }
            if (!is_decl_kind(c->kind)) continue;
            if (pending_head) {
                pending_head = false;
                continue;
            }
            decl(*c, inner, in_class);
        }
    }

    // A bare-identifier or qualified TYPE slot of a declaration's
    // signature — the same two checks `var_decl` applies to an object's
    // declared type (`report_type` / `report_qualified_type`).
    void type_slot(const Node* t, Scope* s) {
        if (!t) return;
        report_template_id_head(t, s);  // #2900
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()
            && t->children[0]) {
            t = t->children[0].get();
        }
        if (t->kind == NodeKind::NameRef) report_type(*t, s);
        else if (t->kind == NodeKind::QualifiedName) report_qualified_type(*t, s);
    }

    // The type of `using R = n::nope;`, `typedef n::nope* R;`.
    void alias_target(Node& n, Scope* s) {
        const Node* t = child(n, n.kind == NodeKind::UsingAliasDecl ? 1 : 0);
        while (t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType
                     || t->kind == NodeKind::ArrayType) && !t->children.empty()) t = t->children[0].get();
        type_slot(t, s);
    }

    // The return type and the parameter types of a function DEFINITION
    // (`Handle mk() { … }` with `Handle` declared nowhere — clang:
    // "unknown type name 'Handle'"). Before this the return type lowered
    // to nothing and the untyped return object reached the by-value
    // funnel (tree_interp/return_untyped_ret_type_class_diagnosed).
    //
    // Looked up from `s`, the scope ENCLOSING the definition: the class
    // scope for an in-class member (which sees every member of the class
    // wherever it is declared — the complete-class answer, deliberately
    // wider than [basic.scope.pdecl] for a signature, so the pass stays
    // silent on a member type declared later in the body), the namespace
    // for a free function. `decl` reaches no template (a TemplateDecl is
    // never walked, and a definition after an unfolded head is skipped
    // by `decl_children`), so no slot here can name a template parameter.
    // An out-of-line member definition (`R C::f(P)`) is left alone: its
    // parameter types are looked up in the CLASS, which is not `s`.
    // A using-directive on the chain is answered by lookup's one
    // [namespace.udir] rule (transitive, nearest enclosing namespace —
    // #1716), so c4rv-u's `namespace c { using namespace a; } using
    // namespace c; int f1(X);` finds `a::X`.
    void signature_types(Node& fn, Scope* s) {
        const Node* name = child(fn, 1);
        if (!name || name->kind != NodeKind::NameRef) return;
        type_slot(child(fn, 0), s);
        const Node* plist = child(fn, 2);
        if (!plist || plist->kind != NodeKind::ParamList) return;
        for (const auto& p : plist->children) {
            if (!p || p->kind != NodeKind::ParamDecl || p->children.empty()) continue;
            type_slot(p->children[0].get(), s);
        }
    }

    // `int f(int x, int y = missing);`: no call has to use the default argument.
    void default_arguments(Node& fn, Scope* s) {
        for (auto& list : fn.children)
            if (list && list->kind == NodeKind::ParamList)
                for (auto& p : list->children)
                    if (p && p->kind == NodeKind::ParamDecl && p->children.size() > 2) expr(p->children[2].get(), s);
    }

    // The base-specifiers of a class definition (`struct D : Nope {}`
    // with `Nope` declared nowhere), looked up from the scope that
    // encloses the class — a base is never a member of the class being
    // defined. Only a bare or qualified name is checked; a template-id
    // base, a `decltype` base or a pack expansion is left alone.
    void base_types(Node& cls, Scope* s) {
        auto spec = [&](const Node& b) {
            for (const auto& c : b.children) {
                if (c && (c->kind == NodeKind::NameRef
                          || c->kind == NodeKind::QualifiedName)) {
                    type_slot(c.get(), s);
                }
            }
        };
        for (const auto& c : cls.children) {
            if (!c) continue;
            if (c->kind == NodeKind::BaseSpec) spec(*c);
            if (c->kind == NodeKind::BaseSpecList) {
                for (const auto& b : c->children) {
                    if (b && b->kind == NodeKind::BaseSpec) spec(*b);
                }
            }
        }
    }

    // `template <> int C<int>::f() {...}`: the names in the body are those of the instance `C<int>`,
    // whose bases are known.
    static bool specializes_a_function(const Node& tmpl) {
        const Node* n = &tmpl;
        if (n->children.size() != 2 || !n->children[0] || !n->children[0]->children.empty()) return false;
        while (n && (n->kind == NodeKind::TemplateDecl || n->kind == NodeKind::DeclModifierList))
            n = n->children.empty() ? nullptr : n->children.back().get();
        return n && (n->kind == NodeKind::FuncDef || n->kind == NodeKind::CtorDef);
    }

    void decl(Node& n, Scope* s, bool in_class) {
        Scope* inner = scope_in(n, s);
        switch (n.kind) {
            case NodeKind::TemplateDecl:
                if (definition_context_only && !specializes_a_function(n))
                    for (auto& c : n.children)
                        if (c && is_decl_kind(c->kind)) decl(*c, inner, in_class);
                return;
            // Declaration containers.
            case NodeKind::NamespaceDecl:
            case NodeKind::NamespaceBody:
            case NodeKind::DeclModifierList:
                decl_children(n, inner, in_class);
                return;
            case NodeKind::ClassBody:
                decl_children(n, inner, /*in_class=*/true);
                return;
            case NodeKind::ClassDecl:
                // `struct Outer::In : Sib {…}`: from the class that has the member.
                base_types(n, child(n, 0) && child(n, 0)->kind == NodeKind::QualifiedName && inner
                              && inner->kind == ScopeKind::Class && inner->parent ? inner->parent : s);
                if (has_bases(n)) {
                    // #1787 — the ambiguous-member walk of the body.
                    const bool was = ambiguity_only;
                    ambiguity_only = true;
                    for (auto& c : n.children) {
                        if (c && c->kind == NodeKind::ClassBody) {
                            decl(*c, inner, /*in_class=*/true);
                        }
                    }
                    ambiguity_only = was;
                    return;
                }
                for (auto& c : n.children) {
                    if (c && c->kind == NodeKind::ClassBody) {
                        decl(*c, inner, /*in_class=*/true);
                    }
                }
                return;
            // Children = (ReturnType, Name, ParamList[, Block|TryStmt]).
            case NodeKind::FuncDef:
                signature_types(n, s);
                default_arguments(n, inner);
                any(child(n, 3), inner);
                return;
            case NodeKind::FuncDecl:
            case NodeKind::CtorDecl:
                default_arguments(n, inner);
                return;
            // Children = (NameRef, ParamList, [MemInitList], Block).
            case NodeKind::CtorDef:
            case NodeKind::DtorDef:
                default_arguments(n, inner);
                for (auto& c : n.children) {
                    if (c && (c->kind == NodeKind::Block
                              || c->kind == NodeKind::TryStmt)) {
                        any(c.get(), inner);
                    }
                }
                return;
            case NodeKind::VarDecl:
            case NodeKind::FieldDecl:
                var_decl(n, inner, /*check_type=*/!in_class);
                return;
            case NodeKind::StaticAssertDecl:
                for (auto& c : n.children) any(c.get(), inner);
                return;
            case NodeKind::UsingAliasDecl:
            case NodeKind::TypedefDecl:
                alias_target(n, inner);
                return;
            // Templates, concepts, enums, using-declarations,
            // out-of-line definitions, orphaned parse debris — skipped.
            default:
                return;
        }
    }
};

// The walk above enters no template. A name written in a template, a concept or a
// requires-expression is looked up where it stands, whatever the arguments are
// ([temp.res.general]/1), except the name in a call with arguments, which a later lookup by
// the arguments may find. Reported when nothing in the translation unit declares it.
struct TemplateNames {
    const Checker& names;
    const Node& root;
    // Names in no table: the parameters of a requires-expression, of the type of a function and
    // of a template template parameter, the variable of a `template for`.
    std::unordered_set<std::string_view> unlisted;
    bool unlisted_read = false;

    void walk(const Node& n, bool in_template) {
        switch (n.kind) {
            case NodeKind::TemplateDecl: case NodeKind::ConceptDecl: case NodeKind::RequiresExpr:
                in_template = true;
                break;
            case NodeKind::AttributeList: case NodeKind::GotoStmt: case NodeKind::AsmStmt:
                return;
            default: break;
        }
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            const Node* const c = n.children[i].get();
            if (!c) continue;
            walk(*c, in_template);
            if (!in_template) continue;
            if (c->kind == NodeKind::NameRef) {
                if (is_use(n, i)) report(*c, "use of undeclared identifier '");
            } else if (c->kind == NodeKind::TemplateId && !c->children.empty() && c->children[0]
                       && c->children[0]->kind == NodeKind::NameRef && !is_member(n, i) && !is_called(n, i)) {
                report(*c->children[0], "no template named '");
            }
        }
    }

private:
    // `m` in `x.m`, `C::m`.
    static bool is_member(const Node& parent, std::size_t i) {
        return i > 0 && (parent.kind == NodeKind::MemberAccess || parent.kind == NodeKind::QualifiedName);
    }
    static bool is_called(const Node& parent, std::size_t i) {
        return i == 0 && parent.kind == NodeKind::CallExpr && parent.children.size() > 1 && parent.children[1]
            && parent.children[1]->kind != NodeKind::InitList && !parent.children[1]->children.empty();
    }
    static bool is_use(const Node& parent, std::size_t i) {
        switch (parent.kind) {
            case NodeKind::BinaryOp:   // `f<T>(x)` of an unknown `f` is read as two comparisons
                return i != 0 || parent.punct_id != PunctuatorId::Less;
            case NodeKind::ParenExpr: case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp:
            case NodeKind::SubscriptExpr: case NodeKind::TernaryExpr: case NodeKind::CommaExpr: case NodeKind::ArgList:
            case NodeKind::InitList: case NodeKind::SizeofExpr: case NodeKind::NoexceptExpr: case NodeKind::ThrowExpr:
            case NodeKind::DeleteExpr: case NodeKind::CastExpr: case NodeKind::ExprStmt: case NodeKind::ReturnStmt:
            case NodeKind::TemplateArgList: case NodeKind::PointerType: case NodeKind::ReferenceType:
            case NodeKind::QualifiedType: case NodeKind::RequiresClause:
                return true;
            case NodeKind::VarDecl: case NodeKind::FieldDecl: case NodeKind::ParamDecl: return i != 1;
            case NodeKind::MemberAccess: case NodeKind::QualifiedName:
            case NodeKind::FuncDecl: case NodeKind::FuncDef: case NodeKind::NamedCast: case NodeKind::NewExpr:
                return i == 0;
            case NodeKind::TemplateNonTypeParam: return i != 1;
            case NodeKind::UsingAliasDecl: return i == 1;
            case NodeKind::CallExpr: return !is_called(parent, i);
            default: return false;
        }
    }
    void read_unlisted(const Node& n) {
        std::size_t name = n.children.size();
        switch (n.kind) {
            case NodeKind::TemplateTypeParam: name = 0; break;
            case NodeKind::ParamDecl: case NodeKind::TemplateNonTypeParam: case NodeKind::TemplateForStmt: name = 1; break;
            default: break;
        }
        if (name < n.children.size() && n.children[name]) unlisted.insert(n.children[name]->text);
        for (const NodePtr& c : n.children)
            if (c) read_unlisted(*c);
        if (n.kind == NodeKind::TemplateArgList)
            for (const NodePtr& c : n.children)
                if (c) read_parameters_in(*c);
    }
    // `R(T* p, U& q)` in a template argument: a function type, whose parameters are still read as
    // products (`try_functype_template_arg`, resolver.cpp).
    void read_parameters_in(const Node& n) {
        const bool ptr = n.kind == NodeKind::BinaryOp && n.children.size() == 2 && n.children[0] && n.children[1]
            && (n.punct_id == PunctuatorId::Star || n.punct_id == PunctuatorId::Amp || n.punct_id == PunctuatorId::LogicalAnd);
        if (ptr && names_a_type_somewhere(*n.children[0])) {
            const Node* name = n.children[1].get();
            while (name->kind == NodeKind::UnaryOp && !name->children.empty() && name->children[0]) name = name->children[0].get();
            if (name->kind == NodeKind::NameRef) unlisted.insert(name->text);
        }
        if (ptr || n.kind == NodeKind::CallExpr || n.kind == NodeKind::ArgList || n.kind == NodeKind::ParenExpr
            || n.kind == NodeKind::CommaExpr)
            for (const NodePtr& c : n.children)
                if (c) read_parameters_in(*c);
    }
    bool names_a_type_somewhere(const Node& n) const {
        const Node* name = &n;
        while ((name->kind == NodeKind::TemplateId || name->kind == NodeKind::QualifiedName) && !name->children.empty())
            name = (name->kind == NodeKind::TemplateId ? name->children.front() : name->children.back()).get();
        return name->kind == NodeKind::NameRef
            && std::any_of(names.st.all_decls().begin(), names.st.all_decls().end(), [&](const auto& d) {
                   return d && d->name == name->text && (d->kind == DeclKind::Type || d->kind == DeclKind::TemplateParam);
               });
    }
    void report(const Node& name, const char* what) {
        if (name.text.empty() || (name.text.size() >= 2 && name.text[0] == '_' && name.text[1] == '_')
            || names.all_names.count(name.text) != 0) return;
        if (!unlisted_read) read_unlisted(root);
        unlisted_read = true;
        if (!unlisted.insert(name.text).second) return;   // each once
        if (names.diag.has_error_at(names.loc_of(name))) return;   // in a lambda: the walk above
        names.diag.error(names.loc_of(name), what + std::string(name.text) + "'");
    }
};

// `::Shape` names a member of the global namespace, in a template too, and no nested class with this name.
void check_global_names(const Node& n, SymbolTable& st, Diagnostics& diag) {
    const Node* const name = !n.is_global_qualified ? nullptr
        : n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children[0].get() : &n;
    const Node* const head = name && name->kind == NodeKind::TemplateId && !name->children.empty() ? name->children[0].get() : name;
    if (head && head->kind == NodeKind::NameRef && !head->text.empty() && !(head->text.size() > 1 && head->text[0] == '_' && head->text[1] == '_')) {
        LookupRequest req;
        req.path = {head->text};
        req.from_scope = &st.root();
        req.global_qualified = true;
        req.tu = n.tu_index;
        const LookupResult found = lookup(st, req);
        const DiagnosticLocation at = Checker::loc_of(*head);
        if (!found.found_any() && !found.is_ambiguous && !diag.has_error_at(at))
            diag.error(at, "no member named '" + std::string(head->text) + "' in the global namespace");
    }
    for (const NodePtr& c : n.children)
        if (c) check_global_names(*c, st, diag);
}

}  // namespace

void validate_undeclared_names(SymbolTable& st, Diagnostics& diag,
                               Node& root) {
    Checker ck{st, diag, {}};
    for (const auto& d : st.all_decls()) {
        if (d && !d->name.empty()) ck.all_names.insert(d->name);
    }
    Scope* s = ck.scope_in(root, &st.root());
    ck.decl_children(root, s, /*in_class=*/false);
    TemplateNames{ck, root, {}}.walk(root, /*in_template=*/false);
    check_global_names(root, st, diag);
}

namespace {

// The name in the expression `n` that reads one of `params`, null for none. Only operands are looked at: a type declares
// names of its own, `std::function<int(int x)>`, `static_cast<void (*)(int x)>(f)`, and a member is found in its class. In
// a template argument a call may be a function type that is not known for one yet, `R(T* x)`.
const Node* read_parameter(const Node& n, const std::unordered_set<std::string_view>& params, bool template_argument = false) {
    const auto in_children = [&](std::size_t from, bool argument) -> const Node* {
        for (std::size_t i = from; i < n.children.size(); ++i)
            if (const Node* const read = n.children[i] ? read_parameter(*n.children[i], params, argument) : nullptr) return read;
        return nullptr;
    };
    switch (n.kind) {
    case NodeKind::NameRef: return params.count(n.text) && !n.is_global_qualified ? &n : nullptr;
    case NodeKind::ParenExpr: case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp: case NodeKind::BinaryOp:
    case NodeKind::TernaryExpr: return in_children(0, template_argument);
    default: break;
    }
    if (template_argument) return nullptr;
    switch (n.kind) {
    case NodeKind::CommaExpr: case NodeKind::SubscriptExpr: case NodeKind::InitList: case NodeKind::ArgList: case NodeKind::PackExpansion:
    case NodeKind::FoldExpr: case NodeKind::ThrowExpr: case NodeKind::DeleteExpr: case NodeKind::NewExpr: case NodeKind::CaptureList:
        return in_children(0, false);
    case NodeKind::CallExpr:   // `__builtin_offsetof(P, x)`: `x` is a member
        return !n.children.empty() && n.children[0] && n.children[0]->text == "__builtin_offsetof" ? nullptr : in_children(0, false);
    case NodeKind::ArrayType:   // of `new int[x]`
    case NodeKind::DesignatedInit: case NodeKind::CastExpr: case NodeKind::NamedCast: return in_children(1, false);
    case NodeKind::TemplateId: {
        const Node* const list = ast_helpers::child_at(n, 1);
        for (std::size_t i = 0; list && i < list->children.size(); ++i)
            if (const Node* const read = list->children[i] ? read_parameter(*list->children[i], params, true) : nullptr) return read;
        return nullptr;
    }
    case NodeKind::MemberAccess: return !n.children.empty() && n.children[0] ? read_parameter(*n.children[0], params) : nullptr;
    case NodeKind::LambdaExpr:   // its body has names of its own, and reads others when they are captured only
        return !n.children.empty() && n.children[0] && n.children[0]->kind == NodeKind::CaptureList ? read_parameter(*n.children[0], params) : nullptr;
    case NodeKind::Capture: return in_children(n.children.size() > 1 ? 1 : 0, false);
    default: return nullptr;
    }
}

}  // namespace

void validate_default_arguments(const Node& n, Diagnostics& diag) {
    const auto defaulted = [](const NodePtr& p) { return p && p->kind == NodeKind::ParamDecl && p->children.size() > 2 && p->children[2]; };
    if (n.kind == NodeKind::ParamList && std::any_of(n.children.begin(), n.children.end(), defaulted)) {
        std::unordered_set<std::string_view> params;   // up to the current one, whose name is in scope in its default argument
        for (const auto& p : n.children) {
            if (!p || p->kind != NodeKind::ParamDecl) continue;
            if (p->children.size() > 1 && p->children[1] && p->children[1]->kind == NodeKind::NameRef && !p->children[1]->text.empty())
                params.insert(p->children[1]->text);
            if (defaulted(p) && !params.empty())
                if (const Node* const read = read_parameter(*p->children[2], params))
                    diag.error(Checker::loc_of(*read), "a default argument reads the parameter '" + std::string(read->text) + "'");
        }
    }
    for (const auto& c : n.children)
        if (c && !c->children.empty()) validate_default_arguments(*c, diag);
}

void validate_dependent_base_names(SymbolTable& st, Diagnostics& diag, Node& root) {
    // Requires resolved base edges and the template-dependency marks.
    Checker definitions{st, diag, {}, true, true};
    Scope* s = definitions.scope_in(root, &st.root());
    definitions.decl_children(root, s, /*in_class=*/false);
}
