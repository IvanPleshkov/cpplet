// What a class owes to its bases, asked of the lowered module, where the types of every function are known, those of an
// instance too: a function marked `override` overrides one ([class.virtual]/5), none overrides a `final` one (/4), the
// return types agree (/8), and no base is a `final` class ([class.pre]/5).  And no object is made of an abstract class
// ([class.abstract]/3).
//
// One-sided: where a base or the type of a parameter is not known, nothing is said.
#include "ir/callable_select.h"
#include "ir/exception_rules.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/lower_internal.h"
#include "parser/ast.h"
#include "semantics/operand_validity.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace ir {
namespace detail {
namespace {

struct ClassRules {
    Module& module;
    SymbolTable& st;
    const Function* fn = nullptr;
    std::unordered_map<const Class*, bool> abstract = {};

    void report(const SourceLocation& at, std::uint32_t tu, std::string text) {
        Module::UntypedSite site;
        site.line = at.line;
        site.column = at.column;
        site.tu_index = tu;
        site.fn = fn;
        site.needs_use_proof = true;
        site.unless_reported = true;
        site.text = std::move(text);
        module.deferred_error_sites.push_back(std::move(site));
    }

    static bool written(const Class& c) {
        return c.ast_back && c.ast_back->kind == NodeKind::ClassDecl && !c.incomplete && !class_is_lambda_closure(&c)
            && c.leaf.substr(0, 12) != "__CoroFrame_";
    }

    // The base specifiers of `c`; none where a pack stands for some.
    static std::vector<const ::Node*> specifiers(const Class& c) {
        std::vector<const ::Node*> out;
        for (const auto& part : c.ast_back->children) {
            if (part && part->kind == NodeKind::BaseSpec) out.push_back(part.get());
            if (part && part->kind == NodeKind::BaseSpecList)
                for (const auto& b : part->children)
                    if (b) out.push_back(b.get());
        }
        return out;
    }
    // The bases of `c`, direct and indirect. False: not all of them are known.
    static bool collect(const Class& c, std::vector<const Class*>& out) {
        if (!written(c) || specifiers(c).size() != c.bases.size()) return false;
        bool known = true;
        for (const Class* b : c.bases) {
            if (!b) {
                known = false;
            } else if (std::find(out.begin(), out.end(), b) == out.end()) {
                out.push_back(b);
                known = collect(*b, out) && known;
            }
        }
        return known;
    }

    static bool typed(const Function& f) {
        return std::all_of(f.params.begin(), f.params.end(), [](const auto& p) { return p && p->type; });
    }
    static bool one_type(TypePtr a, TypePtr b) { return a == b || type_name(a) == type_name(b); }

    void overriding(const Class& c) {
        std::vector<const Class*> bases;
        const bool known = collect(c, bases);
        for (const Function* f : c.methods) {
            if (!f || f->owning_class != &c || f->is_static || f->is_constructor || !f->ast_back
                || f->ast_back == c.ast_back) continue;
            const ::Node& written = *f->ast_back;
            const auto say = [&](const std::string& text) { report(written.start_loc, written.tu_index, text); };
            const std::string name = "'" + std::string(f->name) + "'";
            bool overrides = false, unsure = !known;
            for (const Class* b : bases) {
                for (const Function* v : b->methods) {
                    if (!v || v->owning_class != b || !v->is_virtual || !v->ast_back
                        || (v->is_destructor ? !f->is_destructor : v->name != f->name)) continue;
                    if (!typed(*v) || !typed(*f)) {
                        unsure = true;
                        continue;
                    }
                    if (!same_virtual_signature(v, f)
                        || v->ast_back->is_volatile_method != written.is_volatile_method) continue;
                    overrides = true;
                    if (v->ast_back != b->ast_back && v->ast_back->is_final)
                        return say(name + " overrides a function of '" + std::string(b->name) + "' that is 'final'");
                    const TypePtr was = v->return_type, is = f->return_type;
                    if (!f->is_destructor && was && is && !one_type(was, is) && !is_covariant_return(was, is))
                        return say("the virtual function " + name + " returns '" + type_name(is)
                                   + "', and the function of '" + std::string(b->name) + "' that it overrides '" + type_name(was) + "'");
                }
            }
            if (overrides || unsure) continue;
            if (written.is_override) say(name + " is marked 'override' and overrides no function of a base");
            else if (written.is_final && !f->is_virtual) say(name + " is marked 'final' and is not virtual");
        }
    }

    void final_bases(const Class& c) {
        const std::vector<const ::Node*> specs = specifiers(c);
        for (std::size_t i = 0; i < c.bases.size() && specs.size() == c.bases.size(); ++i)
            if (c.bases[i] && written(*c.bases[i]) && c.bases[i]->ast_back->is_final)
                report(specs[i]->start_loc, specs[i]->tu_index,
                       "the base '" + std::string(c.bases[i]->name) + "' is a 'final' class");
    }

    const Class* abstract_class(TypePtr t) {
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        const Class* const c = t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
        if (!c || c->vtable.empty() || !written(*c)) return nullptr;
        const auto [it, fresh] = abstract.try_emplace(c, false);
        if (fresh) {
            const Scope* const scope = st.scope_for(c->ast_back);
            bool waits = false;
            it->second = scope && scope->owning_decl && semantics::class_is_abstract(*scope->owning_decl, st, waits) && !waits;
        }
        return it->second ? c : nullptr;
    }

    void walk(const IrNode& n) {
        TypePtr made = nullptr;
        if ((n.kind == IrKind::VarDecl || n.kind == IrKind::Materialize) && n.var_ref) made = n.var_ref->type;
        else if (n.kind == IrKind::New && n.type && n.type->kind == TypeKind::Pointer) made = n.type->pointee;
        if (const Class* const c = abstract_class(made))
            report(n.start_loc, n.tu_index, "no object is made of the abstract class '" + std::string(c->name) + "'");
        for (const auto& c : n.children) if (c) walk(*c);
        for (const auto& c : n.cleanup) if (c) walk(*c);
    }
};

}  // namespace

void record_broken_class_rules(Module& m, SymbolTable& st) {
    ClassRules rules{m, st};
    for (const auto& c : m.classes) {
        if (!c || !ClassRules::written(*c)) continue;
        if (!c->bases.empty()) rules.final_bases(*c);
        rules.overriding(*c);
    }
    for (const auto& g : m.globals) {
        if (!g || !g->ast_back) continue;
        if (const Class* const c = rules.abstract_class(g->type))
            rules.report(g->start_loc, g->ast_back->tu_index, "no object is made of the abstract class '" + std::string(c->name) + "'");
    }
    for (const auto& f : m.functions) {
        if (!f || !f->body || (f->ast_back && tree_has_dependent_name_ref(*f->ast_back))) continue;
        rules.fn = f.get();
        rules.walk(*f->body);
    }
}

}  // namespace detail
}  // namespace ir
