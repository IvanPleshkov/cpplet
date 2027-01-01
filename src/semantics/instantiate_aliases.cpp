// Instances of templates: alias templates (`try_reduce_alias_template_id`), those that are members, those of a
// block, and calls of closures in their `decltype`.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/instantiate_internal.h"

// CB-212: forward decl of the exported reducer. Defined further
// below at file scope (after `build_mapping`). Re-declared at
// file scope here so the spell helpers inside the anonymous
// namespace can reach it via `::try_reduce_alias_template_id`.
NodePtr try_reduce_alias_template_id(const Node& tid, SymbolTable& st);

bool template_id_names_alias_template(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.empty()) {
        return false;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    return d && d->ast_node
           && d->ast_node->kind == NodeKind::UsingAliasDecl
           && d->template_decl_node;
}

namespace {

// What the member that `n`, `traits<It>::difference_type`, names is declared as in the instance, or in a base of it.
const Node* member_type_of_instance(const Node& n) {
    const Node& owner = *n.children[n.children.size() - 2];
    const Declaration* const primary = owner.kind == NodeKind::TemplateId && owner.children[0] ? class_template_primary(*owner.children[0]) : nullptr;
    const Declaration* const cls = primary ? class_template_instance_decl(owner, primary) : nullptr;
    if (!cls || !cls->introduced_scope || !n.children.back()) return nullptr;
    std::vector<Declaration*> found;
    const auto own = cls->introduced_scope->by_name.find(n.children.back()->text);
    bool ambiguous = false;
    if (own != cls->introduced_scope->by_name.end()) found = own->second;
    else collect_class_base_members(cls, n.children.back()->text, found, ambiguous);
    return found.size() == 1 && !ambiguous && !found[0]->is_template && found[0]->ast_node
        ? ast_helpers::alias_target_of(*found[0]->ast_node) : nullptr;
}

}  // namespace

AliasReading read_aliases(NodePtr& t, SymbolTable& st, int depth) {
    if (depth > 16 || t->kind == NodeKind::DecltypeExpr) return AliasReading::NoType;
    // Read as far as it goes, or left as it is.
    const auto read_as = [&](NodePtr type) {
        const AliasReading reading = read_aliases(type, st, depth + 1);
        if (reading == AliasReading::Read) t = std::move(type);
        return reading;
    };
    if (t->kind == NodeKind::TemplateId && template_id_names_alias_template(*t)) {
        const Declaration* const alias = instantiate_internal::args_are_concrete(*t) ? alias_template_head_decl(*t) : nullptr;
        NodePtr target = alias ? expand_alias_template_pattern(*t, *alias) : nullptr;
        if (!target) return AliasReading::NoType;
        reduce_inferred_alias_ids(target, st);
        return read_as(std::move(target));
    }
    if (t->kind == NodeKind::QualifiedName && t->children.size() > 1 && !t->resolved_decl && !t->children.back()->resolved_decl
        && instantiate_internal::args_are_concrete(*t)) {
        if (NodePtr type = instantiate_internal::try_reduce_qname_member(*t, st)) return read_as(std::move(type));
        if (request_class_instance(*t->children[t->children.size() - 2], st) || member_of_base_not_made_yet(*t, st)) return AliasReading::Waits;
        const Node* const target = member_type_of_instance(*t);
        return target ? read_as(deep_copy(*target)) : AliasReading::NoType;
    }
    AliasReading all = AliasReading::Read;
    for (NodePtr& c : t->children) if (c) all = std::max(all, read_aliases(c, st, depth));
    return all;
}

namespace instantiate_internal {
namespace {

// The alias template `name` declared in the class body `cls`, or null.
const Declaration* alias_template_in(const Node* cls, std::string_view name, const SymbolTable& st) {
    const Scope* members = cls ? st.scope_for(cls) : nullptr;
    const auto* found = members && members->kind == ScopeKind::Class ? members->find_direct(name) : nullptr;
    if (!found) return nullptr;
    for (const Declaration* d : *found) {
        if (d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl && d->template_decl_node)
            return d;
    }
    return nullptr;
}

}  // namespace

const Scope* class_scope_around(const Scope* s) {
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    return s && s->kind == ScopeKind::Class ? s : nullptr;
}

namespace {

// A class around a member alias template, and the path that names it outside.
struct ClassAround {
    const Scope* members;
    const Node* path;
};

// The type `n`, written in the classes `around` (the innermost first), as it is written
// outside: a member's name becomes `path::name`, the class's own `path`.
void qualify_member_names(NodePtr& n, const std::vector<ClassAround>& around,
                          const SubstitutionMap& params, const SubstitutionPackMap& packs,
                          const std::unordered_set<std::string_view>& hidden = {}) {
    if (!n) return;
    if (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::MemberAccess) {
        if (!n->children.empty()) qualify_member_names(n->children[0], around, params, packs, hidden);
        return;
    }
    if (n->kind != NodeKind::NameRef) {
        // `at<U>` names the template, not this class.
        const bool id = n->kind == NodeKind::TemplateId && !n->children.empty() && n->children[0]
            && n->children[0]->kind == NodeKind::NameRef
            && std::none_of(around.begin(), around.end(), [&](const ClassAround& c) {
                   return c.members->find_direct(n->children[0]->text);
               });
        std::unordered_set<std::string_view> inner;
        if (n->kind == NodeKind::RequiresExpr || n->kind == NodeKind::LambdaExpr) {
            inner = hidden;
            ast_helpers::add_parameter_names(*n, inner);
        }
        const auto& hidden_in = inner.empty() ? hidden : inner;
        for (std::size_t i = id ? 1 : 0; i < n->children.size(); ++i)
            qualify_member_names(n->children[i], around, params, packs, hidden_in);
        return;
    }
    if (params.count(n->text) || packs.count(n->text) || hidden.count(n->text)) return;
    for (const ClassAround& c : around) {
        if (c.members->owning_decl && n->text == c.members->owning_decl->name) {
            n = deep_copy(*c.path);
            return;
        }
        const auto* found = c.members->find_direct(n->text);
        if (!found || found->empty()) continue;
        auto path = std::make_unique<Node>();
        path->kind = NodeKind::QualifiedName;
        path->start_loc = n->start_loc;
        path->end_loc = n->end_loc;
        if (c.path->kind == NodeKind::QualifiedName) {
            for (const auto& part : c.path->children) path->children.push_back(deep_copy(*part));
        } else {
            path->children.push_back(deep_copy(*c.path));
        }
        // A constant has its value by its declaration.
        const Declaration* const value = found->size() == 1 && found->front()
                && (found->front()->kind == DeclKind::Enumerator || found->front()->kind == DeclKind::Variable)
            ? found->front() : nullptr;
        path->resolved_decl = n->resolved_decl = const_cast<Declaration*>(value);
        n->is_dependent = false;
        path->children.push_back(std::move(n));
        n = std::move(path);
        return;
    }
}
// The class template-id before `::name` of a head, through plain aliases
// (`using T = H<int>;`, `T::ptr<long>`), and the classes nested in it that stand between
// (`V<int>::N::ptr<long>`); no template-id for anything else.
struct AliasOwner {
    const Node* id = nullptr;
    std::vector<const Node*> nested;   // the outermost first: a name, or `R<char>`
    std::vector<NodePtr> made;
};

AliasOwner alias_owner(const Node& head, SymbolTable& st) {
    std::vector<const Node*> path;
    const std::function<void(const Node&)> flatten = [&](const Node& n) {
        for (const auto& c : n.children) {
            if (c && c->kind == NodeKind::QualifiedName) flatten(*c);
            else path.push_back(c.get());
        }
    };
    flatten(head);
    AliasOwner owner;
    if (!path.empty()) path.pop_back();
    while (!path.empty()) {
        const Node* c = path.back();
        path.pop_back();
        if (!c) return {};
        const Node* id = c;
        for (int hop = 0; hop < 16 && id && id->kind == NodeKind::NameRef; ++hop)
            id = canonical::peel_alias_target(*id);
        // `using rest = Uniq_t<List<T...>>;`, `rest::ptr<long>`: the class that the alias template names.
        if (id && template_id_names_alias_template(*id) && args_are_concrete(*id)) {
            NodePtr named = try_reduce_alias_template_id_decided(*id, st);
            if (!named || template_id_names_alias_template(*named)) return {};
            id = named.get();
            owner.made.push_back(std::move(named));
        }
        if (id && id->kind == NodeKind::TemplateId) {
            if (id->children.size() < 2 || !id->children[0] || !id->children[1]) return {};
            // `V<int>::R<char>::ptr<long>` with a member class template `R`.
            const Node& name = *id->children[0];
            const bool of_class = name.kind == NodeKind::QualifiedName ? !name.children.empty() : !path.empty();
            const Declaration* const primary = class_template_primary(name);
            if (of_class && (!primary || (primary->owning_scope && class_scope_around(primary->owning_scope)))) {
                const Node* const leaf = name.kind == NodeKind::QualifiedName ? name.children.back().get() : &name;
                if (!leaf || leaf->kind != NodeKind::NameRef) return {};
                auto member = std::make_unique<Node>();
                member->kind = NodeKind::TemplateId;
                member->start_loc = id->start_loc;
                member->end_loc = id->end_loc;
                member->children.push_back(deep_copy(*leaf));
                member->children.push_back(deep_copy(*id->children[1]));
                if (id != c) path.clear();
                if (name.kind == NodeKind::QualifiedName) {
                    flatten(name);
                    path.pop_back();
                }
                owner.nested.insert(owner.nested.begin(), member.get());
                owner.made.push_back(std::move(member));
                continue;
            }
            owner.id = id;
            return owner;
        }
        // `using NI = V<int>::N;`, `NI::ptr<long>`
        if (id && id->kind == NodeKind::QualifiedName) {
            path.clear();
            flatten(*id);
            continue;
        }
        if (id || c->kind != NodeKind::NameRef) return {};
        owner.nested.insert(owner.nested.begin(), c);
    }
    return {};
}

std::string_view name_of_nested(const Node& nested) {
    return nested.kind == NodeKind::TemplateId ? nested.children[0]->text : nested.text;
}

// The member class `nested`, a name or `R<char>`, of the class `cls`, or null.
const Declaration* member_class_named(const Node* cls, const Node& nested, const SymbolTable& st) {
    const Scope* const members = cls ? st.scope_for(cls) : nullptr;
    const auto* const found = members ? members->find_direct(name_of_nested(nested)) : nullptr;
    if (!found || found->size() != 1 || !found->front()) return nullptr;
    const Declaration& d = *found->front();
    if (d.is_template != (nested.kind == NodeKind::TemplateId) || !d.ast_node
        || d.ast_node->kind != NodeKind::ClassDecl) return nullptr;
    // The choice among its specializations is not made here.
    if (d.is_template && (!d.template_decl_node || !st.specializations_of(&d).empty()
                          || !d.member_specializations.empty())) return nullptr;
    return &d;
}

// The class that `nested` names inside the class `cls`, or null.
const Node* class_nested_in(const Node* cls, const std::vector<const Node*>& nested, const SymbolTable& st) {
    for (const Node* name : nested) {
        const Declaration* const member = member_class_named(cls, *name, st);
        cls = member ? member->ast_node.get() : nullptr;
    }
    return cls;
}

// The types of the bases of the class `cls`.
std::vector<const Node*> types_of_bases(const Node& cls) {
    std::vector<const Node*> types;
    const auto add = [&](const NodePtr& spec) {
        if (spec && spec->kind == NodeKind::BaseSpec && !spec->children.empty() && spec->children[0])
            types.push_back(spec->children[0].get());
    };
    for (const auto& c : cls.children) {
        add(c);
        if (c && c->kind == NodeKind::BaseSpecList)
            for (const auto& spec : c->children) add(spec);
    }
    return types;
}

// `C<int>::s<char>` as the member of `base`, a base of `C<int>`.
NodePtr member_id_in_base(const Node& tid, NodePtr base) {
    auto path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = tid.start_loc;
    path->end_loc = tid.end_loc;
    path->children.push_back(std::move(base));
    path->children.push_back(deep_copy(*tid.children[0]->children.back()));
    path->children.back()->resolved_decl = nullptr;
    auto id = std::make_unique<Node>();
    id->kind = NodeKind::TemplateId;
    id->start_loc = tid.start_loc;
    id->end_loc = tid.end_loc;
    id->children.push_back(std::move(path));
    id->children.push_back(deep_copy(*tid.children[1]));
    return id;
}

}  // namespace
}  // namespace instantiate_internal

// The class that the specialization or the template `d` declares.
static const Node* class_of_specialization(const Declaration& d) {
    const Node* const n = d.ast_node;
    return n && n->kind == NodeKind::TemplateDecl ? template_wrapped_decl(*n) : n;
}

namespace instantiate_internal {
namespace {

// `asked`: the class templates on the way to this base.
const Declaration* member_alias_template_from(const Node& tid, const SymbolTable& st,
                                              std::vector<const Declaration*>& asked) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2 || !tid.children[0]
        || !tid.children[1]) return nullptr;
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName) return nullptr;
    const AliasOwner owner = alias_owner(head, const_cast<SymbolTable&>(st));
    const Node* const member = head.children.empty() ? nullptr : head.children.back().get();
    if (!owner.id || !member || member->kind != NodeKind::NameRef) return nullptr;
    const Declaration* primary = class_template_primary(*owner.id->children[0]);
    if (!primary || !primary->template_decl_node
        || std::find(asked.begin(), asked.end(), primary) != asked.end()) return nullptr;
    const Node* const cls = class_nested_in(primary->ast_node, owner.nested, st);
    const Declaration* alias = alias_template_in(cls, member->text, st);
    // Or only a specialization has the name, `template <class O> struct Q<O*> {
    // template <class X> using A = O; };`: which one the arguments take is asked later.
    const Scope* const members = cls ? st.scope_for(cls) : nullptr;
    const bool in_primary = members && members->find_direct(member->text);
    if (!alias && !in_primary && cls) {
        asked.push_back(primary);
        for (const Node* base : types_of_bases(*cls)) {
            const Declaration* const inherited =
                member_alias_template_from(*member_id_in_base(tid, deep_copy(*base)), st, asked);
            if (inherited && alias) return nullptr;
            if (inherited) alias = inherited;
        }
    }
    const Declaration* const pin = head.resolved_decl ? head.resolved_decl : member->resolved_decl;
    if (pin && pin == alias) return alias;
    for (const Declaration* spec : st.specializations_of(primary)) {
        const Declaration* const own =
            spec ? alias_template_in(class_nested_in(class_of_specialization(*spec), owner.nested, st),
                                     member->text, st) : nullptr;
        if (own && pin == own) return own;
        if (!alias && !in_primary) alias = own;
    }
    return pin ? nullptr : alias;
}

}  // namespace
}  // namespace instantiate_internal

namespace {

// `W<1>::type::push<int>`: the path to a member template of what a member type of a class is an alias of.
bool path_over_member_type(const Node& tid) {
    const Node* const head = tid.kind == NodeKind::TemplateId && tid.children.size() > 1 ? tid.children[0].get() : nullptr;
    return head && head->kind == NodeKind::QualifiedName && head->children.size() > 2 && head->children[0]
        && !head->resolved_decl && head->children.back() && !head->children.back()->resolved_decl
        && head->children[0]->kind == NodeKind::TemplateId;
}

// `List<char>::push<int>` for it, with `using type = List<char>;` in `W<1>`. Null for any other id.
NodePtr id_with_named_owner(const Node& tid, SymbolTable& st) {
    if (!path_over_member_type(tid) || !instantiate_internal::args_are_concrete(*tid.children[0]->children[0])) return nullptr;
    NodePtr path = deep_copy(*tid.children[0]);
    if (!instantiate_internal::name_the_owner(*path, st) || path->children.size() == tid.children[0]->children.size()) return nullptr;
    NodePtr id = deep_copy(tid);
    id->children[0] = std::move(path);
    return id;
}

}  // namespace

bool owner_of_member_template_not_made(const Node& tid, SymbolTable& st) {
    // `M_t<L>::push<int>` with an alias template `M_t`: the class that it names waits for a call in it.
    const Node* const head = tid.kind == NodeKind::TemplateId && tid.children.size() > 1 ? tid.children[0].get() : nullptr;
    const Node* const owner = head && head->kind == NodeKind::QualifiedName && head->children.size() == 2 && !head->resolved_decl
        ? head->children[0].get() : nullptr;
    if (owner && template_id_names_alias_template(*owner) && instantiate_internal::args_are_concrete(*owner))
        return !try_reduce_alias_template_id_decided(*owner, st);
    return path_over_member_type(tid)
        && (!instantiate_internal::args_are_concrete(*tid.children[0]->children[0])
            || !instantiate_internal::name_the_owner(*deep_copy(*tid.children[0]), st));
}

const Declaration* member_alias_template_of_class_template(const Node& tid, const SymbolTable& st) {
    std::vector<const Declaration*> asked;
    const NodePtr named = id_with_named_owner(tid, const_cast<SymbolTable&>(st));
    return member_alias_template_from(named ? *named : tid, st, asked);
}

namespace instantiate_internal {
namespace {

// `C<int>::traits::ra<U>`, `traits` an alias in `C`: the class before `ra`.
void reduce_owner_of_head(Node& tid, SymbolTable& st) {
    Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName || head.children.size() < 2) return;
    NodePtr prefix;
    if (head.children.size() == 2) {
        if (head.children[0] && head.children[0]->kind == NodeKind::QualifiedName)
            prefix = deep_copy(*head.children[0]);
    } else if (std::any_of(head.children.begin(), head.children.end(), [](const NodePtr& c) {
                   return c && c->kind == NodeKind::TemplateId; })) {
        prefix = deep_copy(head);
        prefix->children.pop_back();
        prefix->resolved_decl = nullptr;
    }
    NodePtr owner = prefix ? try_reduce_qname_member(*prefix, st) : nullptr;
    if (!owner) return;
    NodePtr member = std::move(head.children.back());
    head.children.clear();
    head.children.push_back(std::move(owner));
    head.children.push_back(std::move(member));
}

void reduce_owners_of_heads(Node& n, SymbolTable& st) {
    for (auto& c : n.children) {
        if (c && c->kind != NodeKind::DecltypeExpr) reduce_owners_of_heads(*c, st);
    }
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2 && n.children[0])
        reduce_owner_of_head(n, st);
}
// Each `decltype` in `slot`, the type-id of an alias template in `cls`, that reads a member
// of the class becomes one of `names`, for the type at the same place in `types`.
void name_types_of_members(NodePtr& slot, const Node& path, const Declaration& cls,
                           const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                           SymbolTable& st, std::deque<std::string>& names, std::vector<NodePtr>& types) {
    if (!slot) return;
    if (slot->kind != NodeKind::DecltypeExpr) {
        for (auto& c : slot->children) name_types_of_members(c, path, cls, mapping, packs, st, names, types);
        return;
    }
    NodePtr type = deep_copy(*slot);
    type_member_expressions(type, path, cls, mapping, packs, st);
    if (!type || type->kind == NodeKind::DecltypeExpr) return;
    names.push_back("decltype " + std::to_string(names.size()));
    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = names.back();
    name->is_dependent = true;
    name->start_loc = slot->start_loc;
    name->end_loc = slot->end_loc;
    slot = std::move(name);
    types.push_back(std::move(type));
}
// Reads what is written in a class as it is written outside: with the paths of the classes
// around it, the innermost first, and the arguments of their templates.
struct OutsideOfClass {
    std::vector<NodePtr> paths;
    std::vector<ClassAround> classes;
    SubstitutionMap& mapping;
    SubstitutionPackMap& packs;
    SymbolTable& st;

    NodePtr read(const Node& written) const { return read(written, mapping); }
    NodePtr read(const Node& written, const SubstitutionMap& arguments) const {
        NodePtr type = deep_copy(written);
        qualify_member_names(type, classes, arguments, packs);
        SubstitutionResult sub = substitute(*type, arguments, packs, st.target_info());
        return sub.ok ? std::move(sub.tree) : nullptr;
    }

    // Gives `id` the default arguments of its template `td`, a member of the innermost class:
    // `template <class U, class W = T>`. False when one cannot be read.
    bool fill_defaults(const Node& td, Node& id) const {
        const auto& params = td.children[0]->children;
        ChildList& args = id.children[1]->children;
        SubstitutionMap seen = mapping;
        for (std::size_t i = 0; i < params.size() && params[i] && !params[i]->is_pack; ++i) {
            if (i == args.size()) {
                const Node* const value = ast_helpers::template_param_default(*params[i]);
                if (!value) break;
                NodePtr arg = read(*value, seen);
                if (!arg) return false;
                args.push_back(std::move(arg));
            }
            seen[ast_helpers::template_param_name(*params[i])] = args[i].get();
        }
        return true;
    }

    // From `owner`, `V<int>`, through the member classes `nested` to `cls`.
    bool enter(const Node& owner, const Node& cls, const std::vector<const Node*>& nested) {
        std::vector<const Scope*> scopes;   // the innermost first
        for (const Scope* s = st.scope_for(&cls); s && scopes.size() <= nested.size();
             s = class_scope_around(s->parent)) scopes.push_back(s);
        if (scopes.size() != nested.size() + 1) return false;
        paths.push_back(deep_copy(owner));
        classes.push_back({scopes.back(), paths.back().get()});
        for (std::size_t i = 0; i < nested.size(); ++i) {
            const Node& outer = *classes.front().path;
            auto path = std::make_unique<Node>();
            path->kind = NodeKind::QualifiedName;
            path->start_loc = outer.start_loc;
            path->end_loc = outer.end_loc;
            if (outer.kind == NodeKind::QualifiedName)
                for (const auto& part : outer.children) path->children.push_back(deep_copy(*part));
            else
                path->children.push_back(deep_copy(outer));
            NodePtr name = deep_copy(*nested[i]);
            if (name->kind == NodeKind::TemplateId) {
                const Declaration* const around = classes.front().members->owning_decl;
                const Declaration* const member = around ? member_class_named(around->ast_node, *name, st) : nullptr;
                if (!member || !fill_defaults(*member->template_decl_node, *name)) return false;
                paths.push_back(deep_copy(*name));   // the arguments bound here
                SubstitutionMap bound;
                SubstitutionPackMap bound_packs;
                if (!build_mapping(*member->template_decl_node, *paths.back(), bound, bound_packs, st)) return false;
                for (const auto& [param, value] : bound) mapping[param] = value;
                for (const auto& [param, values] : bound_packs) packs[param] = values;
                path->children.push_back(std::move(name->children[0]));
                name->children[0] = std::move(path);
                path = std::move(name);
            } else {
                path->children.push_back(std::move(name));
            }
            paths.push_back(std::move(path));
            classes.insert(classes.begin(), {scopes[scopes.size() - 2 - i], paths.back().get()});
        }
        return true;
    }
};

}  // namespace
}  // namespace instantiate_internal

NodePtr expand_member_alias_template(const Node& tid, SymbolTable& st) {
    if (const NodePtr named = id_with_named_owner(tid, st)) return expand_member_alias_template(*named, st);
    const Declaration* alias = member_alias_template_of_class_template(tid, st);
    if (!alias) return nullptr;
    const NodePtr copy = deep_copy(tid);
    DefaultFillScratch scratch{copy.get()};
    const Node& path = *copy->children[0];
    const long guesses = undecided_alias_pick_count();
    const AliasOwner around = alias_owner(path, st);
    // `rest::front<H>` with `using rest = typename F<L<T...>>::type;`, where a condition in `F` has no value yet.
    if (undecided_alias_pick_count() != guesses) return nullptr;
    const NodePtr owner_copy = deep_copy(*around.id);
    DefaultFillScratch owner_scratch{owner_copy.get()};
    const Node& owner = *owner_copy;
    const Declaration& primary = *class_template_primary(*owner.children[0]);
    for (std::size_t i = 0; i < around.nested.size(); ++i)
        if (nested_class_member_specialized(st, i == 0 ? &primary : nullptr, name_of_nested(*around.nested[i]),
                                            /*in_plain_class=*/false)) return nullptr;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    if (!build_mapping(*primary.template_decl_node, owner, mapping, packs, st)) return nullptr;
    SpecMatch pick;
    const Declaration* chosen = &primary;
    if (!st.specializations_of(&primary).empty()) {
        if (has_dependent(*owner.children[1]) && !args_are_concrete(*owner.children[1])) return nullptr;
        std::vector<const Node*> requested;
        for (const auto& a : owner.children[1]->children) requested.push_back(a.get());
        pick = select_specialization(st, primary, requested);
        if (pick.undecided || pick.ambiguous || pick.constraint_undecided) return nullptr;
        if (pick.spec) {
            chosen = pick.spec;
            mapping = pick.spec_mapping;
            packs = pick.spec_pack_mapping;
        }
    }
    const Node* const cls = class_nested_in(class_of_specialization(*chosen), around.nested, st);
    if (!cls) return nullptr;
    OutsideOfClass outside{{}, {}, mapping, packs, st};
    if (!outside.enter(owner, *cls, around.nested)) return nullptr;
    alias = alias_template_in(cls, path.children.back()->text, st);
    if (!alias) {
        // Of a base, `struct C : B<T> {};`.
        thread_local int depth = 0;
        struct Deeper {
            Deeper() { ++depth; }
            ~Deeper() { --depth; }
        } const deeper;
        for (const Node* type : types_of_bases(*cls)) {
            NodePtr base = depth < 64 ? outside.read(*type) : nullptr;
            if (!base) return nullptr;
            const NodePtr id = member_id_in_base(*copy, std::move(base));
            if (member_alias_template_of_class_template(*id, st)) return expand_member_alias_template(*id, st);
        }
        return nullptr;
    }
    // The alias's own parameters hide the class's.
    SubstitutionMap own;
    SubstitutionPackMap own_packs;
    if (!outside.fill_defaults(*alias->template_decl_node, *copy)
        || !build_mapping(*alias->template_decl_node, *copy, own, own_packs, st)) return nullptr;
    for (const auto& [name, value] : own) mapping[name] = value;
    for (const auto& [name, values] : own_packs) packs[name] = values;
    NodePtr body = deep_copy(*alias->ast_node->children[1]);
    // The type of `decltype(m)` is found in the class, and is not looked at again.
    std::vector<NodePtr> member_types;
    std::deque<std::string> names;
    if (const Declaration* const own_class = st.scope_for(cls)->owning_decl)
        name_types_of_members(body, path, *own_class, mapping, packs, st, names, member_types);
    for (std::size_t i = 0; i < names.size(); ++i) mapping[names[i]] = own[names[i]] = member_types[i].get();
    // Before the substitution: a name of an argument is no member.
    qualify_member_names(body, outside.classes, own, own_packs);
    SubstitutionResult sub = substitute(*body, mapping, packs, st.target_info());
    if (!sub.ok || !sub.tree) return nullptr;
    bind_zero_arg_calls_at_definition(*sub.tree, alias->owning_scope, st);
    reduce_owners_of_heads(*sub.tree, st);
    if (args_are_concrete(tid) && !semantics::evaluate_array_bounds_in(*sub.tree, st)) return nullptr;
    sub.tree->start_loc = tid.start_loc;
    sub.tree->end_loc = tid.end_loc;
    return std::move(sub.tree);
}

// #2141 — the type-id of the BLOCK-SCOPE alias (`using X = …;` /
// `typedef … X;` in a function body) `n` names, or null. Read on the
// alias's OWN declaration: a block-scope alias in an instance body is
// the instance's, pinned by the per-instance resolve.
const Node* block_alias_target(const Node& n) {
    if (n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName) {
        return nullptr;
    }
    const Declaration* d = n.resolved_decl;
    if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
        && n.children.back()) {
        d = n.children.back()->resolved_decl;
    }
    if (!d || !d->ast_node || !d->owning_scope
        || (d->owning_scope->kind != ScopeKind::Block
            && d->owning_scope->kind != ScopeKind::Function)) {
        return nullptr;
    }
    const Node& ad = *d->ast_node;
    if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
        return ad.children[1].get();
    }
    if (ad.kind == NodeKind::TypedefDecl && !ad.children.empty()) {
        return ad.children[0].get();
    }
    return nullptr;
}

// An alias-template-id whose pattern computes its type with a
// `decltype` (`__fun_t<T, Ts...> = decltype(declval<__fun_set<…>&>()
// .__fun(declval<T>()))`, std/variant [variant.ctor]/14).
bool alias_template_body_has_decltype(const Node& tid) {
    if (!template_id_names_alias_template(tid)) return false;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    const Node* ad = d ? d->ast_node.get() : nullptr;
    return ad && ad->kind == NodeKind::UsingAliasDecl
           && ad->children.size() >= 2 && ad->children[1]
           && subtree_has_decltype(*ad->children[1]);
}

// The alias target whose TYPE a `decltype` computes: the `decltype`
// itself, or an alias-template-id whose pattern is one (above). Null for
// every other target.
const Node* decltype_computed_target(const Node* tgt) {
    if (!tgt) return nullptr;
    if (tgt->kind == NodeKind::DecltypeExpr) {
        // `decltype(<lambda-expression>)` is the closure type itself
        // ([expr.prim.lambda.closure]/1), named by `lower_lambdas` before
        // any key is spelled — no instantiation computes it.
        if (tgt->children.size() == 1 && tgt->children[0]
            && tgt->children[0]->kind == NodeKind::LambdaExpr) {
            return nullptr;
        }
        return tgt;
    }
    if (tgt->kind == NodeKind::TemplateId
        && alias_template_body_has_decltype(*tgt)) {
        return tgt;
    }
    return nullptr;
}

// Does the key's own reduction answer it now? The same two reducers the
// engine's alias peel asks (`alias_reduce_hook`).
bool decltype_computed_target_answers(const Node& tgt, SymbolTable& st) {
    if (tgt.kind == NodeKind::DecltypeExpr) {
        return static_cast<bool>(reduce_decltype_template_arg(tgt, st));
    }
    NodePtr r = try_reduce_alias_template_id(tgt, st);
    if (!r) return false;
    // aliasdecl — an alias template whose pattern IS a `decltype`
    // (`same_t<T> = decltype(declv<T>())`) reduces to that `decltype`
    // with its arguments substituted. The engine's peel does not stop
    // there: `spell_arg_via_hook` spells the replacement THROUGH the
    // hook again, whose `try_reduce_decltype_arg` leg computes its type.
    // Ask that same second leg here, or a block alias naming the
    // alias-template-id (`using X = same_t<double>; W<X>::at()`) is
    // never answerable and its request is deferred pass after pass —
    // never filed. A reduction that still CONTAINS a `decltype` below
    // its root (`Box<decltype(…)>`) is not an answer.
    if (r->kind == NodeKind::DecltypeExpr) {
        return decltype_computed_target_answers(*r, st);
    }
    return !subtree_has_decltype(*r);
}

LocalAliasState local_decltype_alias_state(const Node& n, SymbolTable& st,
                                           int hops) {
    // The operand of a `decltype` written IN the argument is reduced
    // as a whole by the hook; its leaves are an expression. #1978 — a
    // CONCRETE one is the alias-template-id's disease with the alias
    // already peeled: substitution expands `fun_t<T, Ts...>` (`=
    // decltype(declval<fs<0, Ts...>&>().fun(declval<T>()))`, std/variant
    // [variant.ctor]/14) into the bare `decltype` in the instance body,
    // and the classes its operand needs complete (`fs<0, int, Str>` and
    // its bases) are queued BEHIND the request by the same scan. Asked
    // first, the hook either cannot answer (the key has no identity and
    // the request is refused for good) or answers from the INCOMPLETE
    // overload set — `fs<0, int, Str>` before its base `fs<1, Str>`
    // offers only `int fun(int)`, so a `const char*` source keyed
    // `tget<int, int, Str>`. Deferred, it waits for them, and the
    // answer is asked only once the queue is quiet (never here: an
    // early inference is the wrong answer this arm exists to avoid).
    if (n.kind == NodeKind::DecltypeExpr) {
        return decltype_computed_target(&n) && !has_dependent(n)
                   ? LocalAliasState::Deferred
                   : LocalAliasState::None;
    }
    // An alias-template-id whose pattern computes its type with a
    // `decltype` (`it_t<V>`, `it_t<T> = decltype(beg(dv<T&>()))`),
    // written in the argument itself or reached through the alias
    // arm of `scan_for_requests` (`rr_t<T> = decltype(*Box<it_t<T>>
    // ::get())` requests `Box<it_t<V>>`). It is the block alias's
    // disease one hop away: when the key's reduction cannot answer it
    // YET, the engine's peel rolls back to the alias-template-id's
    // LITERAL spelling and files the decoy `Box<it_t<V>>`, whose body
    // sees no type (a VALID `static_assert(__is_pointer(U))` fails).
    // The request is Deferred like the block alias (wait; answered
    // then, the key is the reduced type; still unanswered, the next
    // pass) — never keyed by the spelling. Its own
    // arguments are read first: a dependent block alias in them makes
    // the whole request dependent.
    if (n.kind == NodeKind::TemplateId
        && alias_template_body_has_decltype(n)) {
        for (const auto& c : n.children) {
            if (c && local_decltype_alias_state(*c, st, hops)
                         == LocalAliasState::Dependent) {
                return LocalAliasState::Dependent;
            }
        }
        // #1978 — always Deferred, answered only once the queue is
        // quiet: asked now, the operand may read a class whose bases
        // the queue has not materialised yet and answer from the
        // incomplete overload set (the bare-`decltype` arm above).
        return LocalAliasState::Deferred;
    }
    LocalAliasState out = LocalAliasState::None;
    if (const Node* tgt = hops < 4 ? block_alias_target(n) : nullptr) {
        // The scan's own two-track test: the cached flag survives
        // `substitute` verbatim, so a concrete instance copy is
        // re-checked live.
        const bool dependent =
            has_dependent(*tgt) && !args_are_concrete(*tgt);
        if (dependent) return LocalAliasState::Dependent;
        if (decltype_computed_target(tgt)) return LocalAliasState::Deferred;
        // `using Y = X;` / `using Y = W<X>;` — the chain's own
        // arguments decide.
        out = local_decltype_alias_state(*tgt, st, hops + 1);
        if (out == LocalAliasState::Dependent) return out;
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        const LocalAliasState s = local_decltype_alias_state(*c, st, hops);
        if (s == LocalAliasState::Dependent) return s;
        if (s == LocalAliasState::Deferred) out = s;
    }
    return out;
}

LocalAliasState mapping_local_decltype_alias_state(
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, SymbolTable& st) {
    LocalAliasState out = LocalAliasState::None;
    auto fold = [&](const Node* v) {
        if (!v || out == LocalAliasState::Dependent) return;
        const LocalAliasState s = local_decltype_alias_state(*v, st);
        if (s != LocalAliasState::None) out = s;
    };
    for (const auto& kv : mapping) fold(kv.second);
    for (const auto& kv : pack_mapping) {
        for (const Node* e : kv.second) fold(e);
    }
    return out;
}

// Can every `Deferred` alias the argument names be answered NOW?
bool local_decltype_alias_answerable_at(const Node& n, SymbolTable& st,
                                        int hops) {
    if (n.kind == NodeKind::DecltypeExpr) {
        // #1978 — the classifier's Deferred arm for a concrete
        // `decltype` written in the argument.
        return !decltype_computed_target(&n) || has_dependent(n)
               || decltype_computed_target_answers(n, st);
    }
    // A decltype-computed alias-template-id in the argument (the
    // classifier's first arm): answered iff its reduction answers.
    if (n.kind == NodeKind::TemplateId
        && alias_template_body_has_decltype(n)) {
        return decltype_computed_target_answers(n, st);
    }
    if (const Node* tgt = hops < 4 ? block_alias_target(n) : nullptr) {
        if (const Node* dt = decltype_computed_target(tgt)) {
            return decltype_computed_target_answers(*dt, st);
        }
        if (!local_decltype_alias_answerable_at(*tgt, st, hops + 1)) {
            return false;
        }
    }
    for (const auto& c : n.children) {
        if (c && !local_decltype_alias_answerable_at(*c, st, hops)) {
            return false;
        }
    }
    return true;
}

bool mapping_names_local_alias_without_type(const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping, SymbolTable& st) {
    const std::function<bool(const Node&)> names_one = [&](const Node& n) {
        if (n.kind == NodeKind::DecltypeExpr) return false;
        if (block_alias_target(n)) return local_decltype_alias_state(n, st) == LocalAliasState::Deferred && !local_decltype_alias_answerable_at(n, st);
        return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_one(*c); }); };
    const auto is = [&](const Node* arg) { return arg && names_one(*arg); };
    return std::any_of(mapping.begin(), mapping.end(), [&](const auto& m) { return is(m.second); })
        || std::any_of(pack_mapping.begin(), pack_mapping.end(), [&](const auto& p) { return std::any_of(p.second.begin(), p.second.end(), is); });
}

bool local_decltype_alias_answerable(const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_mapping,
                                     SymbolTable& st) {
    for (const auto& kv : mapping) {
        if (kv.second && !local_decltype_alias_answerable_at(*kv.second, st)) {
            return false;
        }
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* e : kv.second) {
            if (e && !local_decltype_alias_answerable_at(*e, st)) return false;
        }
    }
    return true;
}

namespace instantiate_internal {

// CB-212: a tree is "fully reduced" when it carries no
// QualifiedName whose preceding sibling is a TemplateId (those
// are unresolved `typename TID::member` qname-member shapes) AND
// no NameRef/QualifiedName-headed TemplateId whose head NameRef
// resolves to a template UsingAliasDecl (those are unreduced
// alias-template TIDs). Partial reductions would leave the
// registry keyed under a non-canonical spelling
// (`decay<int>::type`) distinct from BOTH the alias form
// (`decay_t<int>`) and the underlying class form (`int`),
// fragmenting downstream class lookup.
// #1029 — `reducible_st` is the escape valve for the ONE case where an
// unreduced alias-template TID is NOT a decoy: when the caller is about
// to hand this tree back to the CB-212 hook, whose `spell_arg_via_hook`
// re-runs every TemplateId ARG through the hook recursively. An arg
// `try_reduce_alias_template_id` can reduce therefore never reaches the
// key verbatim, and rejecting the whole tree for it kept the decoy
// instead (`template<class T, class D = DelA<T>> struct Box;` filled to
// `Box<N1, DelA<N1>>` was refused, so `NP = Box<N1>` stayed a second
// key). `try_reduce_alias_template_id` already proves its own output
// fully reduced, so accepting only what it CAN reduce is exact rather
// than a blanket relaxation. Left null (the default) the check is the
// strict pre-#1029 one — the qname-member arm stays strict in BOTH
// modes, because nothing downstream re-reduces `decay<int>::type`.
//
// aliasdecl2 — a `decltype` OPERAND is an expression, never a
// spelling, so it is not judged: the speller's DecltypeExpr arm writes
// no operand token (it spells a named variable's declared type, a
// closure's name, or the type the hook's `try_reduce_decltype_arg` leg
// infers — else it refuses), so an alias-template-id or a
// `Cls<T>::member` inside the operand can never reach a key verbatim.
// Judging it refused `same_t<double>` (`= decltype(declv<decay_t<T>>
// ())`) for the `decay_t<double>` in its operand — although
// `infer_decltype_type` reads that operand as `double` exactly as it
// does the same `decltype` written out — so a request naming it was
// never keyed (std/variant's `__fun_t`, `decay_t<T>` in `__fun_set`).
bool tree_is_fully_reduced(const Node& n, SymbolTable* reducible_st) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    if (n.kind == NodeKind::QualifiedName && !names_member_class(n)) {
        for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
            if (n.children[i]
                && n.children[i]->kind == NodeKind::TemplateId) {
                if (reducible_st && names_type_of_instance(n, *reducible_st)) break;
                return false;
            }
        }
    }
    if (n.kind == NodeKind::TemplateId
        && !n.children.empty()
        && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* d = nullptr;
        if (head.kind == NodeKind::NameRef) {
            d = head.resolved_decl;
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty()
                   && head.children.back()) {
            d = head.resolved_decl;
            if (!d) d = head.children.back()->resolved_decl;
        }
        if (d && d->ast_node
            && d->ast_node->kind == NodeKind::UsingAliasDecl
            && d->template_decl_node) {
            if (!reducible_st) return false;
            if (!try_reduce_alias_template_id(n, *reducible_st)) return false;
            // The reduced form is fully reduced by construction; the
            // unreduced children below are never what gets spelled.
            return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && !tree_is_fully_reduced(*c, reducible_st)) return false;
    }
    return true;
}

bool tree_is_fully_reduced(const Node& n) {
    return tree_is_fully_reduced(n, nullptr);
}

namespace {

NodePtr try_reduce_alias_template_id_impl(const Node& tid,
                                          SymbolTable& st,
                                          int depth,
                                          bool allow_partial = false);

}  // namespace

// C-5 (instance-aliases.md §4) — the depth-8 budget below used to be
// SILENT: the reduction just failed, and every caller then spelled the
// alias template-id VERBATIM, i.e. minted exactly the primary-vocabulary
// decoy key this family exists to remove. The cut latches here; the CB-212
// hook below turns the latch into `canonical::kAliasDepthExceeded`, a
// spelling no registered key can match, so the lookup MISSES loudly.
// One latch, not a return channel, because the budget is spent deep inside
// the recursion while only the hook's caller can act on it.
//
// The budget is KEPT rather than deleted, and the measurement is why:
// instrumented over the whole tests/std/ranges corpus the deepest
// recursion reached is 3 of 8, and two synthetic chains written to force
// it (25 direct `using A_k = A_{k-1}<T>;` hops; 12
// `using A_k = typename W_k<T>::type;` qname hops) recurse to depth 0 —
// earlier reductions collapse them before this function sees a nested
// alias TID. That is headroom, not a proof of unreachability, so the cut
// stays; being loud is what makes a future breach findable.
bool g_alias_tid_depth_cut = false;

namespace {

// c6f4 (#1496 family 4) — [temp.dep.candidate]: the non-ADL half of a
// DEPENDENT unqualified call in a template's pattern is found by
// lookup at the DEFINITION context. For an alias template that call
// sits in its type-id (`template<class T> using iterator_t =
// decltype(ranges::begin(declval<T&>()));`), where the resolver
// deliberately leaves `declval<T&>` unbound — the callee depends on
// `T`. Every expansion is a COPY taken out of that context: into a
// use site's tree (`fold_variable_templates` / `build_mapping` write
// it in place) or into a transient node the registry key or the IR
// type lowerer reduces with no scope at all. From there ordinary
// lookup starts in the WRONG namespace (`main` cannot see `std::
// declval` unqualified), and a scope-less `infer_type` has only the
// pins to go on — so `iterator_t<vector<int>>` denoted no type, and
// with it `range_difference_t<V>` (the `count_` / `n` of every
// `take_view` / `drop_view` instance) and `iterator_traits<…>::
// difference_type`.
//
// Bind such a callee here, in the alias's own scope, exactly when the
// definition context is the WHOLE answer: the call has no arguments,
// so argument-dependent lookup has no associated entities to add
// ([basic.lookup.argdep]/2), and lookup finds exactly ONE function
// (template) — an overload set is left to the picker. The pin is the
// same datum `mark_dependent_names` leaves on a non-dependent call,
// and the one a moved copy's inference already trusts
// (`infer_decltype_type`'s scope-less retry). An already-pinned call is
// untouched; a qualified callee is looked up the same way, qualified,
// from the same scope (#1601 below adds the call with arguments).
//
// Only inside an UNEVALUATED `decltype` operand: the pin names the
// function TEMPLATE, which is all type inference needs (explicit
// arguments + deduction, `infer_type`'s pinned-call arm) but not what
// an evaluated call must bind to — its instance is the picker's to
// choose and materialise.
// Same node shape: kind, spelling and children, recursively.
bool same_shape(const Node& a, const Node& b) {
    if (a.kind != b.kind || a.text != b.text || a.keyword_id != b.keyword_id
        || a.punct_id != b.punct_id || a.children.size() != b.children.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node* x = a.children[i].get();
        const Node* y = b.children[i].get();
        if (!x || !y) {
            if (x != y) return false;
            continue;
        }
        if (!same_shape(*x, *y)) return false;
    }
    return true;
}

// #2983 — `same_shape` for two TYPES: `long` and `int` are one
// BuiltinType keyword apart only in `type_modifiers`, and an array
// bound lives in an IntegerLit's `int_value`.
bool same_type_node(const Node& a, const Node& b) {
    if (a.kind != b.kind || a.text != b.text || a.keyword_id != b.keyword_id
        || a.punct_id != b.punct_id || a.type_modifiers != b.type_modifiers
        || a.int_value != b.int_value
        || a.is_global_qualified != b.is_global_qualified
        || a.children.size() != b.children.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node* x = a.children[i].get();
        const Node* y = b.children[i].get();
        if (!x || !y) {
            if (x != y) return false;
            continue;
        }
        if (!same_type_node(*x, *y)) return false;
    }
    return true;
}

// #1676 — the call operator of the closure behind the COPY `le` of an
// immediately-invoked lambda that an alias expansion took out of its
// definition, looked up by the closure tag from `def_scope` (the
// alias's own scope, where `lower_lambdas` parked the closure; a use
// site in another namespace cannot see it). Every specialization of the
// alias has its own closure type ([temp.alias]); the ONE closure
// `lower_lambdas` built from the pattern stands in for this copy's only
// when the copy is that closure's lambda — nothing in it depended on
// the alias's parameters, so substitution left the copy's parameters
// and body exactly the operator's (an `auto` parameter excepted: the
// closure spells it as its invented template parameter). Otherwise the
// call stays unbound, as before: a closure built from `T{}` with the
// template's `T` out of reach would bind a different `T` silently.
const Declaration* iife_operator_at_definition(const Node& le,
                                               const Scope* def_scope,
                                               const SymbolTable& st) {
    if (le.text.empty() || !def_scope || le.children.empty()
        || !le.children[0] || le.children[0]->kind != NodeKind::CaptureList
        || !le.children[0]->children.empty() || !le.children.back()) {
        return nullptr;
    }
    LookupRequest req;
    req.path = {le.text};
    req.from_scope = const_cast<Scope*>(def_scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
    const Declaration* cls = res.candidates.front();
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node
        || !is_closure_class_decl(*cls->ast_node) || !cls->introduced_scope) {
        return nullptr;
    }
    const auto* hit =
        cls->introduced_scope->find_direct(std::string_view("operator()"));
    if (!hit || hit->size() != 1) return nullptr;
    const Declaration* op = hit->front();
    if (!op || op->kind != DeclKind::Function || !op->ast_node
        || op->ast_node->kind != NodeKind::FuncDef
        || op->ast_node->children.size() < 4) {
        return nullptr;
    }
    const Node& fd = *op->ast_node;
    // The lambda's parameter list, written return type and body.
    const Node* params = nullptr;
    const Node* written_ret = nullptr;
    for (std::size_t i = 1; i + 1 < le.children.size(); ++i) {
        if (le.children[i] && le.children[i]->kind == NodeKind::ParamList) {
            params = le.children[i].get();
            if (i + 2 < le.children.size()) {
                written_ret = le.children[i + 1].get();
            }
            break;
        }
    }
    if (!params || !fd.children[2]
        || fd.children[2]->kind != NodeKind::ParamList
        || params->children.size() != fd.children[2]->children.size()) {
        return nullptr;
    }
    for (std::size_t i = 0; i < params->children.size(); ++i) {
        const Node* p = params->children[i].get();
        const Node* q = fd.children[2]->children[i].get();
        if (!p || !q || p->kind != q->kind) return nullptr;
        if (p->kind != NodeKind::ParamDecl || p->children.size() != q->children.size()) {
            if (!same_shape(*p, *q)) return nullptr;
            continue;
        }
        for (std::size_t k = 0; k < p->children.size(); ++k) {
            const Node* x = p->children[k].get();
            const Node* y = q->children[k].get();
            if (!x || !y) {
                if (x != y) return nullptr;
                continue;
            }
            if (k == 0 && ast_helpers::is_auto_builtin(*x)) continue;
            if (!same_shape(*x, *y)) return nullptr;
        }
    }
    if (written_ret && written_ret->kind != NodeKind::RequiresClause
        && (!fd.children[0] || !same_shape(*written_ret, *fd.children[0]))) {
        return nullptr;
    }
    if (!fd.children.back() || !same_shape(*le.children.back(), *fd.children.back())) {
        return nullptr;
    }
    return op;
}

// #2983 — the names lambda `le` declares itself: its parameters and
// every variable its body declares, each with its declaration. False
// when the body declares anything else (a local class, alias, enum,
// function, structured binding, using-declaration) or holds a nested
// lambda — a name the deduction below cannot see past.
using OwnNames = std::vector<std::pair<std::string_view, const Node*>>;
bool collect_lambda_own_names(const Node& n, bool is_body, OwnNames& out) {
    switch (n.kind) {
    case NodeKind::LambdaExpr:
    case NodeKind::ClassDecl:
    case NodeKind::EnumDecl:
    case NodeKind::UsingAliasDecl:
    case NodeKind::TypedefDecl:
    case NodeKind::UsingDecl:
    case NodeKind::UsingDirective:
    case NodeKind::StructuredBindingDecl:
    case NodeKind::FuncDecl:
        if (is_body) return false;
        break;
    case NodeKind::VarDecl:
    case NodeKind::ParamDecl:
        if (n.children.size() >= 2 && n.children[1]
            && n.children[1]->kind == NodeKind::NameRef) {
            out.emplace_back(n.children[1]->text, &n);
        }
        break;
    default:
        break;
    }
    for (const auto& c : n.children) {
        if (c && !collect_lambda_own_names(*c, true, out)) return false;
    }
    return true;
}

bool names_any_of(const Node& n, const OwnNames& names) {
    if (n.kind == NodeKind::NameRef) {
        for (const auto& [name, decl] : names) {
            if (name == n.text) return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && names_any_of(*c, names)) return true;
    }
    return false;
}

void collect_return_stmts(const Node& n, std::vector<const Node*>& out) {
    if (n.kind == NodeKind::ReturnStmt) out.push_back(&n);
    for (const auto& c : n.children) {
        if (c) collect_return_stmts(*c, out);
    }
}

// #2983 — an alias template's immediately-invoked lambda with a DEDUCED
// return that names the alias's parameters (lower_lambdas.cpp
// `collect_lambdas_naming` marks it `iife_return_per_specialization`):
// every specialization has a closure type of its own ([temp.alias]/2),
// and the one built from the pattern reads its `T` at namespace scope.
// Its copy `le`, taken out of the alias's definition by substitution,
// is typed here instead, in the definition's scope `def_scope`, and the
// caller drops the copy's closure only when this returns true (the
// type was written in): the call operator's return type
// is deduced from its `return`s ([expr.prim.lambda.closure]/7,
// [dcl.spec.auto.general]/3), so the type their operands agree on,
// decayed as for `auto`, is written into the copy as its trailing
// return type, which deduce_members.cpp
// `closureless_iife_written_return` reads. `e` may not name anything the
// lambda declares (its parameters, its body's variables) — the
// definition's scope cannot see those — except when `e` IS such a name,
// declared once with a written type that is not a placeholder: that type
// is `e`'s ([expr.prim.id.unqual]/3) — or with a bare `auto` and an
// initializer naming nothing the lambda declares, whose type it takes.
// Any other shape (no `return`, a
// bare `return;`, `return`s that disagree, a local class, a nested
// lambda, a capture, a `return` reading a local) returns false and is
// left as it was: with its closure, the pattern's answer, as before.
bool stamp_closureless_iife_return(Node& le, const Scope* def_scope,
                                   SymbolTable& st) {
    if (le.keyword_id == KeywordId::Static
        || le.children.size() < 3 || !le.children[0]
        || le.children[0]->kind != NodeKind::CaptureList
        || !le.children[0]->children.empty() || !le.children[1]
        || le.children[1]->kind != NodeKind::ParamList
        || !le.children.back()
        || le.children.back()->kind != NodeKind::Block) {
        return false;
    }
    for (std::size_t i = 2; i + 1 < le.children.size(); ++i) {
        const Node* k = le.children[i].get();
        if (!k || (k->kind != NodeKind::RequiresClause
                   && k->kind != NodeKind::NoexceptSpec)) {
            return false;  // a written return type, or an unknown shape
        }
    }
    const Node& params = *le.children[1];
    for (const auto& p : params.children) {
        if (!p || p->kind != NodeKind::ParamDecl || p->children.empty()
            || !p->children[0] || p->keyword_id == KeywordId::This
            || type_contains_auto_anchor(*p->children[0])) {
            return false;
        }
    }
    const Node& body = *le.children.back();
    OwnNames own;
    if (!collect_lambda_own_names(params, false, own)
        || !collect_lambda_own_names(body, true, own)) {
        return false;
    }
    std::vector<const Node*> returns;
    collect_return_stmts(body, returns);
    NodePtr deduced;
    for (const Node* r : returns) {
        if (r->children.empty() || !r->children[0]) return false;
        const Node& e = *r->children[0];
        // Only the TYPE is asked, as of a `decltype` operand: an unpinned
        // call (`h(long{})`) answers through the unevaluated ranker.
        auto type_of = [&](const Node& x) -> NodePtr {
            if (names_any_of(x, own)) return nullptr;
            UnevaluatedOperandScope unevaluated(def_scope);
            return infer_type(x, st, def_scope, nullptr);
        };
        NodePtr t;
        if (e.kind == NodeKind::NameRef && names_any_of(e, own)) {
            const Node* decl = nullptr;
            int seen = 0;
            for (const auto& [name, d] : own) {
                if (name == e.text) {
                    decl = d;
                    ++seen;
                }
            }
            const Node* written =
                seen == 1 && decl && !decl->children.empty()
                    ? decl->children[0].get() : nullptr;
            const Node* bare = written;
            if (bare && bare->kind == NodeKind::QualifiedType
                && bare->children.size() == 1) {
                bare = bare->children[0].get();
            }
            if (written && !type_contains_auto_anchor(*written)) {
                t = deep_copy(*written);
            } else if (bare && ast_helpers::is_auto_builtin(*bare)
                       && decl->kind == NodeKind::VarDecl
                       && decl->children.size() == 3 && decl->children[2]) {
                // `auto v = init;` / `auto v{init};`: `v` has the type
                // of `init`, decayed ([dcl.type.auto.deduct]/2) — and so
                // does the `return v;`, decayed again.
                const Node* init = decl->children[2].get();
                if (init->kind == NodeKind::InitList) {
                    init = init->children.size() == 1
                        ? init->children[0].get() : nullptr;
                }
                if (init) t = type_of(*init);
            }
        } else {
            t = type_of(e);
        }
        if (!t || type_contains_auto_anchor(*t)) return false;
        t = decay_auto_inference(std::move(t));
        if (!t || t->kind == NodeKind::DecltypeExpr) return false;
        // [dcl.spec.auto.general]/12: every `return` deduces the same
        // type; a disagreement (or an `if constexpr` this copy cannot
        // decide between) leaves the call untyped.
        if (deduced && !same_type_node(*deduced, *t)) return false;
        if (!deduced) deduced = std::move(t);
    }
    if (!deduced) return false;
    NodePtr t = std::move(deduced);
    le.children.insert(le.children.begin() + 2, std::move(t));
    return true;
}

void bind_zero_arg_calls_walk(Node& n, const Scope* def_scope,
                              SymbolTable& st, bool unevaluated) {
    // #1601 — a `sizeof` operand is unevaluated too ([expr.sizeof]/1).
    const bool inner = unevaluated || n.kind == NodeKind::DecltypeExpr
                       || n.kind == NodeKind::SizeofExpr;
    for (auto& c : n.children) {
        if (c) bind_zero_arg_calls_walk(*c, def_scope, st, inner);
    }
    if (!unevaluated) return;
    if (n.kind != NodeKind::CallExpr || n.resolved_decl) return;
    if (n.children.size() < 2 || !n.children[0] || !n.children[1]) return;
    if (n.children[1]->kind != NodeKind::ArgList) return;
    // #1601 — a call WITH arguments: ordinary lookup still happens at
    // the definition ([temp.dep.candidate]) and ADL is added at the use
    // site, so the NAME is bound here (never the call — its target
    // depends on the arguments and is the picker's) when the definition
    // finds ONE entity; overload_calls.cpp `resolve_callee` then keeps that
    // binding's candidate set when the use site cannot see it. The
    // entity may be a function or an OBJECT whose class has an
    // `operator()` (a niebloid, `inline constexpr F f{}`; ADL does not
    // apply to it, [basic.lookup.argdep]/3).
    const bool has_args = !n.children[1]->children.empty();
    // #1676 — an immediately-invoked LAMBDA, `decltype([] { return
    // h(0); }())`: no name, so the definition's answer is the closure
    // the lambda was given (`lower_lambdas` parks it in the alias's
    // namespace, where the copy's tag is looked up), whatever the
    // arguments — a closure has one call operator.
    if (const Node* le = ast_helpers::peel_parens(n.children[0].get());
        le && le->kind == NodeKind::LambdaExpr) {
        // #2983 — a marked copy is typed from its own `return`s and
        // drops the pattern's closure only when that succeeds.
        if (le->iife_return_per_specialization && !le->text.empty()
            && stamp_closureless_iife_return(const_cast<Node&>(*le),
                                             def_scope, st)) {
            const_cast<Node&>(*le).text = {};
            return;
        }
        if (const Declaration* op = iife_operator_at_definition(*le, def_scope,
                                                                 st)) {
            n.resolved_decl = const_cast<Declaration*>(op);
        }
        return;
    }
    Node& callee = *n.children[0];
    Node* name = &callee;
    if (callee.kind == NodeKind::TemplateId) {
        if (callee.children.empty() || !callee.children[0]) return;
        name = callee.children[0].get();
    }
    LookupRequest req;
    req.from_scope = const_cast<Scope*>(def_scope);
    req.kind = LookupKind::Ordinary;
    if (name->kind == NodeKind::NameRef) {
        if (is_global_qualified_name(*name)) return;
        req.path = {name->text};
    } else if (name->kind == NodeKind::QualifiedName) {
        // c1 (#1620 residue) — a QUALIFIED callee (`ns::dv<T&>()`,
        // `std::declval<V&>()`, `ranges::begin(…)`) is bound at the
        // definition exactly like an unqualified one, and with less
        // doubt: a qualified name is never a dependent name
        // ([temp.dep.general]/2 names only an unqualified-id), so its
        // lookup ([basic.lookup.qual]) happens in the definition context
        // and ADL never adds to it ([basic.lookup.argdep]/1). Skipping
        // it left `decltype(*ns::dv<T&>())` in an alias unbound once the
        // alias was expanded outside its namespace: the copy reached a
        // scope-less `infer_type` with no pin, so a template member
        // returning the alias lowered with NO return type while the
        // unqualified spelling was typed. Only a path of plain names
        // (`Cls<T>::f` has a dependent qualifier — the picker's).
        for (const auto& c : name->children) {
            if (!c || c->kind != NodeKind::NameRef || c->is_dependent) {
                return;
            }
            req.path.push_back(c->text);
        }
        if (req.path.size() < 2) return;
        apply_global_qualifier(st, *name, req);
    } else {
        return;
    }
    // #1601 r2 — the lookup is the DEFINITION's: a declaration written
    // after the alias is not declared there yet ([basic.scope.pdecl]).
    // The copy carries the definition's `tu_order` (NodePayload), so
    // the call node itself is the point; a later overload in the
    // ARGUMENT's namespace is ADL's, added at the use site.
    LookupResult res = lookup_visible_at(st, req, n.tu_order);
    if (res.is_ambiguous) return;
    // Name lookup finds the template, never its specializations
    // ([temp.spec]/5): the instances this TU already materialised
    // (`declval<Vec&>`, filed in the same scope under the same name
    // with `is_specialization` set) are not further candidates.
    std::vector<const Declaration*> found;
    if (has_args && res.candidates.size() == 1
        && (!name->resolved_decl || name->resolved_decl == res.candidates[0])
        && res.candidates[0] && res.candidates[0]->kind == DeclKind::Variable
        && res.candidates[0]->owning_scope
        && (res.candidates[0]->owning_scope->kind == ScopeKind::Namespace
            || res.candidates[0]->owning_scope->kind == ScopeKind::Global)) {
        name->resolved_decl = res.candidates[0];
        // The resolver replaces the pin by the object's `operator()`; a later
        // round finds the object again here, not another `f` of the use site.
        if (name->kind == NodeKind::NameRef && !name->ordinary_lookup_scope)
            name->ordinary_lookup_scope = def_scope;
        return;
    }
    for (const Declaration* cd : res.candidates) {
        if (!cd || cd->is_specialization) continue;
        if (cd->kind != DeclKind::Function) return;  // not a call to a
                                                     // function (set)
        if (std::find(found.begin(), found.end(), cd) == found.end()) {
            found.push_back(cd);
        }
    }
    // c6f4b r2 (R4a-a) — [basic.def]/1: several DECLARATIONS of ONE
    // function are one candidate, not an overload set. std declares
    // `declval` twice (std/utility, std/type_traits); counting
    // Declarations left every std alias's `declval<V&>()` unbound. The
    // collapse is overload resolution's own (`filter_functions` →
    // `drop_forward_redeclarations`), so this walker and the picker
    // agree on what "one function" means; a genuine overload set still
    // survives it and stays the picker's.
    std::vector<const Declaration*> entity = found;
    collapse_function_redeclarations(entity, &n);
    // Of the several functions `ps::f` the arguments choose one, at the use; `ps` is what it is here.
    if (entity.size() > 1 && name->kind == NodeKind::QualifiedName && !is_global_qualified_name(*name->children[0])
        && !name->is_global_qualified && !name->children[0]->ordinary_lookup_scope)
        name->children[0]->ordinary_lookup_scope = def_scope;
    if (entity.size() != 1 || !entity[0]->ast_node) return;
    const Declaration* only = entity[0];
    // c6f4b r2 (R4a-b) — the callee NAME may already carry a pin (the
    // resolver binds a non-dependent name in the pattern) while the
    // CALL does not; `infer_type`'s pinned-call arm reads the CALL's.
    // Pin the call too — to the name's own declaration when it is one
    // of the declarations of this one entity, never to anything else
    // (a name pinned to a specialization or to an unrelated entity is
    // left alone).
    if (has_args) {
        if (!name->resolved_decl) {
            name->resolved_decl = const_cast<Declaration*>(only);
        }
        return;
    }
    if (name->resolved_decl) {
        const Declaration* pinned = name->resolved_decl;
        if (std::find(found.begin(), found.end(), pinned) == found.end()) {
            return;
        }
        n.resolved_decl = const_cast<Declaration*>(pinned);
        return;
    }
    name->resolved_decl = const_cast<Declaration*>(only);
    n.resolved_decl = const_cast<Declaration*>(only);
}

}  // namespace
}  // namespace instantiate_internal

void bind_zero_arg_calls_at_definition(Node& n, const Scope* def_scope,
                                       SymbolTable& st) {
    bind_zero_arg_calls_walk(n, def_scope, st, /*unevaluated=*/false);
}

namespace instantiate_internal {

bool names_member_of_decltype(const Node& n) {
    if (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::DecltypeExpr) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_member_of_decltype(*c); });
}

namespace {

void reduce_nested_aliases(Node& n, SymbolTable& st, int depth) {
    for (auto& c : n.children) {
        if (!c || c->kind == NodeKind::DecltypeExpr) continue;
        reduce_nested_aliases(*c, st, depth);
        NodePtr r = c->kind == NodeKind::QualifiedName ? try_reduce_qname_member(*c, st)
            : c->kind == NodeKind::TemplateId
                ? try_reduce_alias_template_id_impl(*c, st, depth + 1, false) : nullptr;
        // `ir<R>::dt` with `ir` a `decltype`: `decltype(…)::dt` has no reader.
        if (r && !names_member_of_decltype(*r) && !(n.kind == NodeKind::QualifiedName && r->kind == NodeKind::DecltypeExpr)) c = std::move(r);
    }
}

// The ids of alias templates that have no type yet, within one question (deduce.h, `DecltypeAnswersKept`):
// each concept on the way to `range_difference_t<V>` asks for `remove_reference_t<iterator_t<V>>` again.
struct AliasRefusals {
    struct Open {
        bool waits = false, guesses = false;   // as in the answers of `infer_decltype_type`
    };
    const SymbolTable* st = nullptr;
    unsigned long question = 0;
    std::size_t instances = 0;
    std::unordered_map<std::string, Open> known;
};
thread_local AliasRefusals t_alias_refusals;

// Where the operands in `n` were written.
void append_operand_scopes(const Node& n, std::string& key) {
    if (n.kind == NodeKind::DecltypeExpr)
        key += std::to_string(reinterpret_cast<std::uintptr_t>(n.decltype_definition_scope)) + '@' + std::to_string(n.tu_order) + ',';
    for (const auto& c : n.children)
        if (c) append_operand_scopes(*c, key);
}

// Keeps that `tid` has no type, unless `answered` is set, if nothing cut the search for it short.
class AliasRefusal {
public:
    AliasRefusal(const Node& tid, const SymbolTable& st, int depth, bool allow_partial)
        : st_(st), key_(std::to_string(tid.tu_index) + (depth == 0 ? ":0" : ":n") + (allow_partial ? 'p' : '-')
                        + (decltype_answer_being_reduced() ? 'r' : '-')
                        + std::to_string(reinterpret_cast<std::uintptr_t>(current_substitution_scope())) + ':') {
        append_node_shape(tid, key_);
        append_operand_scopes(tid, key_);
        AliasRefusals& kept = t_alias_refusals;
        if (kept.st == &st && kept.question == DecltypeAnswersKept::question() && kept.instances == instances()) return;
        kept.known.clear();
        kept.st = &st;
        kept.question = DecltypeAnswersKept::question();
        kept.instances = instances();
    }
    ~AliasRefusal() {
        AliasRefusals& kept = t_alias_refusals;
        if (!answered && cuts_ == cut_evaluation_count() && events_ == canonical::spell_event_count()
            && kept.question == DecltypeAnswersKept::question() && kept.instances == instances())
            kept.known.emplace(std::move(key_), AliasRefusals::Open{waits_ != class_requests_waited_for(),
                                                                    guesses_ != undecided_alias_pick_count()});
    }
    AliasRefusal(const AliasRefusal&) = delete;
    AliasRefusal& operator=(const AliasRefusal&) = delete;

    bool known() {
        const auto hit = t_alias_refusals.known.find(key_);
        if (hit == t_alias_refusals.known.end()) return false;
        if (hit->second.waits) note_class_request_waited_for();
        if (hit->second.guesses) note_undecided_alias_pick();
        return answered = true;
    }
    bool answered = false;

private:
    std::size_t instances() const { return st_.instance_registry() ? st_.instance_registry()->entries().size() : 0; }
    const SymbolTable& st_;
    std::string key_;
    const long cuts_ = cut_evaluation_count(), waits_ = class_requests_waited_for(), guesses_ = undecided_alias_pick_count();
    const std::uint64_t events_ = canonical::spell_event_count();
};

// `rest::front<int>` and `Un<L>::rest::front<int>` with `using rest = typename Un<List<>>::type;` become
// `List<>::front<int>`.
void name_class_in_front_of(Node& id, SymbolTable& st) {
    const Node* const head = id.kind == NodeKind::TemplateId && id.children.size() == 2 ? id.children[0].get() : nullptr;
    if (!head || head->kind != NodeKind::QualifiedName || head->resolved_decl || head->children.size() < 2
        || !head->children.back() || head->children.back()->kind != NodeKind::NameRef) return;
    NodePtr path = deep_copy(*head);
    for (int hop = 0; hop < 16 && path->children[0] && path->children[0]->kind == NodeKind::NameRef; ++hop) {
        const Node* const target = value_category::alias_hop_through_pin(path->children[0].get());
        if (!target || !args_are_concrete(*target)) return;
        path->children[0] = deep_copy(*target);
        ast_helpers::flatten_qualified_names(*path);
    }
    if (!path->children[0] || path->children[0]->kind != NodeKind::TemplateId || !name_the_owner(*path, st)
        || path->children.size() != 2 || !tree_is_fully_reduced(*path->children[0], &st)) return;
    path->children.back()->resolved_decl = nullptr;
    id.children[0] = std::move(path);
}

// Does the type `n` name a class template of an instance, `List<>::front<int>` or `const ring<int>::iter<false>&`: an id
// of its own, not a member to be read?
bool holds_template_of_instance(const Node& n, SymbolTable& st) {
    if (n.kind == NodeKind::DecltypeExpr) return false;
    const Node* const path = n.kind == NodeKind::TemplateId && !n.children.empty() ? n.children[0].get() : nullptr;
    return (path && path->kind == NodeKind::QualifiedName && names_type_of_instance(*path, st))
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && holds_template_of_instance(*c, st); });
}

NodePtr try_reduce_alias_template_id_impl(const Node& tid,
                                          SymbolTable& st,
                                          int depth,
                                          bool allow_partial) {
    if (depth > 8) {
        g_alias_tid_depth_cut = true;
        canonical::note_alias_depth_cut(
            "try_reduce_alias_template_id (depth 8)",
            tid.children.empty() || !tid.children[0]
                ? std::string_view{}
                : tid.children[0]->text);
        return nullptr;
    }
    if (tid.kind != NodeKind::TemplateId) return nullptr;
    if (tid.children.size() < 2) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = nullptr;
    if (head.kind == NodeKind::NameRef) {
        d = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()) {
        d = head.resolved_decl;
        if (!d) d = head.children.back()->resolved_decl;
    }
    // A member alias template of a class with no instance yet.
    SubstitutionResult sub;
    if (const Declaration* const member = member_alias_template_of_class_template(tid, st)) {
        sub.tree = args_are_concrete(tid) ? expand_member_alias_template(tid, st) : nullptr;
        if (!sub.tree) return nullptr;
        sub.ok = true;
        d = member;
    }
    const bool expanded = sub.tree != nullptr;
    if (!d || !d->ast_node) return nullptr;
    if (d->ast_node->kind != NodeKind::UsingAliasDecl) return nullptr;
    if (!d->template_decl_node) return nullptr;
    const Node& tdecl = *d->template_decl_node;
    if (tdecl.kind != NodeKind::TemplateDecl
        || tdecl.children.size() < 2) return nullptr;
    const Node& ad = *d->ast_node;
    if (ad.children.size() < 2 || !ad.children[1]) return nullptr;
    // One id is asked about thousands of times (`iterator_t<const array&>`):
    // a type found stays the type until another instance is known.
    const InstanceRegistry* const registry = st.instance_registry();
    std::string key;
    if (!allow_partial && registry && args_are_concrete(tid) && !subtree_has_decltype(tid)) {
        if (st.reduced_alias_ids_instances != registry->entries().size()) {
            st.reduced_alias_ids.clear();
            st.reduced_alias_ids_instances = registry->entries().size();
        }
        key = (depth == 0 ? "0:" : "n:") + std::to_string(tid.tu_index) + ':';
        semantics::append_structural_key(tid, key);
        if (const auto known = st.reduced_alias_ids.find(key); known != st.reduced_alias_ids.end())
            return deep_copy(*known->second);
    }
    const DecltypeAnswersKept one_question;
    AliasRefusal refusal(tid, st, depth, allow_partial);
    if (refusal.known()) return nullptr;
    const long undecided_before = g_undecided_alias_picks;
    // CB-212: own a private deep_copy of the input so the
    // mapping pointers we hand to `substitute` outlive any
    // transient caller node. `build_mapping` registers the
    // resulting TemplateId's address into the file-scope
    // `default_filled_tids()` set; track those insertions and
    // erase them on return so the global set never carries
    // dangling pointers into freed memory (the
    // `is_default_filled` lookup is otherwise non-
    // deterministically wrong when a later allocation happens
    // to reuse one of those freed addresses).
    NodePtr tid_owned = deep_copy(tid);
    if (!tid_owned) return nullptr;
    DefaultFillScratch scratch{tid_owned.get()};
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    if (!expanded) {
        if (!build_mapping(tdecl, *tid_owned, mapping, pack_map, st)) return nullptr;
        sub = substitute(*ad.children[1], mapping, pack_map, st.target_info());
    }
    if (!sub.ok || !sub.tree) return nullptr;
    if (!expanded && d->owning_scope) {
        bind_zero_arg_calls_at_definition(*sub.tree, d->owning_scope, st);
    }
    fold_intrinsic_template_args(*sub.tree, st);
    // Reduce qname-member shapes: the typical alias-template
    // body is `typename Cls<T>::type` and the substituted result
    // is `typename Cls<concrete>::type`, which
    // `try_reduce_qname_member` resolves to the actual type via
    // the matching spec / primary body.
    if (sub.tree->kind == NodeKind::QualifiedName) {
        if (NodePtr q = try_reduce_qname_member(*sub.tree, st)) {
            sub.tree = std::move(q);
        }
    }
    // CB-212: chain-reduce when the qname-reduce result is itself
    // an alias-template TID (`remove_cvref_t<T>` → `typename
    // remove_cvref<T>::type` → `using type = remove_cv_t<remove_
    // reference_t<T>>` — another alias TID). Bounded by `depth`
    // so a pathological self-reference can't loop. Now safe to
    // recurse: the `try_reduce_qname_member` UAF fix
    // (`mapping_storage` move into call scope) makes the
    // underlying reduction deterministic.
    if (sub.tree
        && sub.tree->kind == NodeKind::TemplateId) {
        if (NodePtr inner = try_reduce_alias_template_id_impl(
                *sub.tree, st, depth + 1, allow_partial)) {
            sub.tree = std::move(inner);
        }
        // #3366 — `make_index_sequence<2>` is `integer_sequence<size_t, 0, 1>`.
        if (sub.tree->kind == NodeKind::TemplateId && !sub.tree->children.empty()
            && sub.tree->children[0]
            && sub.tree->children[0]->text == "__make_integer_seq" && st.tu_root())
            expand_integer_seq(sub.tree, st, st.tu_root());
    }
    // The same for the ids and members inside the arguments: `at<ra<U>>`
    // with `ra` another alias template (#1751).
    if (sub.tree && !allow_partial && args_are_concrete(tid)) reduce_nested_aliases(*sub.tree, st, depth);
    if (sub.tree && !allow_partial) name_class_in_front_of(*sub.tree, st);
    // Commit only on a FULLY reduced shape: a `decay<int>::type`
    // residue would key the registry under a third spelling
    // distinct from `decay_t<int>` and from the underlying class
    // form.
    // #1618 — `allow_partial` (the declared-type sweep only) keeps the
    // expansion as the lowerer's inline expander would lower it; it
    // never reaches a key.
    if (!sub.tree) return nullptr;
    // #2171 (N1) — a class template-id the reduction produced is keyed
    // by the VALUES its non-type arguments evaluate to (the pick's).
    if (depth == 0) semantics::evaluate_nttp_args_for_key_in(*sub.tree, st);
    const bool of_instance = !allow_partial && holds_template_of_instance(*sub.tree, st);
    SymbolTable* const reducible = expanded || of_instance ? &st : nullptr;
    if (!allow_partial && !tree_is_fully_reduced(*sub.tree, reducible)) {
        // `D<plus(D<1>::l, 3)>`: a call that the folder evaluates wants no evaluation, and is no value either.
        if (depth != 0) return nullptr;
        semantics::fold_template_arg_constants(*sub.tree, st);
        if (!tree_is_fully_reduced(*sub.tree, reducible)) return nullptr;
    }
    if (!key.empty() && g_undecided_alias_picks == undecided_before && !g_alias_tid_depth_cut
        && st.reduced_alias_ids_instances == registry->entries().size()
        && !names_member_of_decltype(*sub.tree))   // its operand may get a type yet
        st.reduced_alias_ids.emplace(std::move(key), deep_copy(*sub.tree));
    refusal.answered = true;
    return std::move(sub.tree);
}

}  // namespace

// A plain NameRef template-arg naming a class-scope alias whose
// chain ENDS in a `Cls<args>::member` qualified name, reduced to that
// member's TYPE.
//
// C-5a (#1193) — this is NO LONGER a spelling mechanism. The ONE
// engine now peels exactly this shape for every key
// (`canonical::peel_alias_target`'s QualifiedName leg ->
// `reduce_member_alias_for_key`), and the reducer's third caller, the
// CB-212 `alias_reduce_hook`, was retired on a measured capture. What
// is left are the two sites that REWRITE A TREE, which a speller may
// not do: the arg nodes a var-template fold matches against, and the
// substitution mapping an instance's body is built from. See the
// design doc's C-5a row for the captures that pinned each.
NodePtr try_reduce_alias_nameref(const Node& a, SymbolTable& st) {
    if (a.kind != NodeKind::NameRef) return nullptr;
    const Node* cur = &a;
    for (int hop = 0; hop < 4; ++hop) {
        if (!cur->resolved_decl || !cur->resolved_decl->ast_node) {
            return nullptr;
        }
        const Node& ad = *cur->resolved_decl->ast_node;
        const Node* tgt = nullptr;
        if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
            tgt = ad.children[1].get();
        } else if (ad.kind == NodeKind::TypedefDecl
                   && ad.children.size() >= 2) {
            tgt = ad.children[0].get();
        }
        if (!tgt) return nullptr;
        if (tgt->kind == NodeKind::QualifiedName) {
            // A still-dependent target means we are looking at the
            // primary template's own body — reducing there would
            // bake an unbound parameter into the tree.
            if (!args_are_concrete(*tgt)) return nullptr;
            NodePtr rep = try_reduce_qname_member(*tgt, st);
            if (rep && tree_is_fully_reduced(*rep)) return rep;
            return nullptr;
        }
        if (tgt->kind != NodeKind::NameRef) return nullptr;
        cur = tgt;
    }
    return nullptr;
}

}  // namespace instantiate_internal

NodePtr try_reduce_alias_template_id(const Node& tid, SymbolTable& st) {
    NodePtr r = try_reduce_alias_template_id_impl(tid, st, 0);
    if (r) semantics::fold_array_bounds(*r, st.target_info());
    return r;
}

long undecided_alias_pick_count() { return g_undecided_alias_picks; }
void note_undecided_alias_pick() { ++g_undecided_alias_picks; }
UndecidedAliasPicksApart::UndecidedAliasPicksApart() : before_(g_undecided_alias_picks) {}
UndecidedAliasPicksApart::~UndecidedAliasPicksApart() { g_undecided_alias_picks = before_; }

NodePtr try_reduce_alias_template_id_decided(const Node& tid,
                                             SymbolTable& st) {
    const long before = g_undecided_alias_picks;
    NodePtr r = try_reduce_alias_template_id_impl(tid, st, 0);
    if (g_undecided_alias_picks != before) return nullptr;
    if (r) semantics::fold_array_bounds(*r, st.target_info());
    return r;
}

// Each name in the operand of a `decltype` is bound, or is the one of a member.
static bool names_are_bound(const Node& n, bool member = false) {
    if (n.is_dependent || (n.kind == NodeKind::NameRef && !n.resolved_decl && !member)) return false;
    const bool access = n.kind == NodeKind::MemberAccess;
    for (std::size_t i = 0; i < n.children.size(); ++i)
        if (n.children[i] && !names_are_bound(*n.children[i], access && i > 0)) return false;
    return true;
}

const Node* type_behind_alias_template(const Node& t, SymbolTable& st, bool of_decltype) {
    // An id in a declaration may be `decltype(dv<X&>())` already.
    const bool written_decltype = t.kind == NodeKind::DecltypeExpr && names_are_bound(t);
    if (!written_decltype
        && (t.kind != NodeKind::TemplateId || !template_id_names_alias_template(t) || tree_has_dependent_name_ref(t)
            || !args_are_concrete(t))) return nullptr;
    // Each candidate asks this of the same parameter types; what waits for an instance is asked again with the next one.
    const InstanceRegistry* const registry = st.instance_registry();
    const std::size_t known_so_far = registry ? registry->entries().size() : 0;
    if (st.types_of_alias_ids_instances != known_so_far) {
        st.types_of_alias_ids.clear();
        st.types_of_alias_ids_instances = known_so_far;
    }
    std::string id = std::to_string(t.tu_index) + (of_decltype ? ':' : '-');
    semantics::append_structural_key(t, id);
    if (const auto known = st.types_of_alias_ids.find(id); known != st.types_of_alias_ids.end()) return known->second;
    const UndecidedAliasPicksApart apart;
    NodePtr type = written_decltype ? deep_copy(t) : try_reduce_alias_template_id_decided(t, st);
    if (of_decltype && type && type->kind == NodeKind::DecltypeExpr && !tree_has_dependent_name_ref(*type))
        type = infer_decltype_type(*type, st, nullptr, registry);   // `decltype(begin(dv<T&>()))`
    const Node* kept = nullptr;
    if (type && type->kind != NodeKind::DecltypeExpr && !tree_has_dependent_name_ref(*type)) {
        std::string key;
        semantics::append_structural_key(*type, key);
        kept = st.types_behind_alias_templates.try_emplace(std::move(key), std::move(type)).first->second.get();
    }
    if (st.types_of_alias_ids_instances == known_so_far) st.types_of_alias_ids.emplace(std::move(id), kept);
    return kept;
}

namespace instantiate_internal {
namespace {

// #1618 — see instantiate.h. Every question asked here is one the
// lowerer asks of the same node later (lower_type's decltype arm and
// its alias-template expansion); asking it BEFORE lowering is what
// lets a deferred `operator()` request be filed by the fixpoint.
void sweep_declared_type_object_calls_walk(const Node& n, SymbolTable& st,
                                           const InstanceRegistry& reg,
                                           int depth,
                                           std::vector<NodePtr>& waiting,
                                           bool type_constraint = false) {
    // An uninstantiated primary is dependent by definition: no
    // request may come out of it (its instances are walked instead).
    if (n.kind == NodeKind::TemplateDecl
        || n.kind == NodeKind::ConceptDecl) {
        return;
    }
    if (n.kind == NodeKind::DecltypeExpr) {
        if (!has_dependent(n)) {
            (void)infer_decltype_type(n, st, nullptr, &reg);
        }
        return;
    }
    // #3037 — a concept-id the lowerer evaluates (a run-time condition
    // `if (!C<D<long>>)`, a block-scope `static_assert`): its requirement
    // `{ f(t) } -> …` over a function template with a deduced return type
    // instantiates that function ([dcl.spec.auto.general]/12), and the
    // unevaluated ranker records the request (overload_selection.cpp
    // `unevaluated_pick_of`) only when it is asked. Asked here, the
    // fixpoint files it, as for the `if constexpr` fold's concept-ids.
    // Only a head the resolver pinned to a concept: no lookup per id,
    // and never a type-constraint (`C<long> auto v`, `{ e } -> C<long>`,
    // a requires-clause), whose written arguments omit the constrained
    // type.
    if (n.kind == NodeKind::ConstrainedAutoType
        || n.kind == NodeKind::RequiresExpr
        || n.kind == NodeKind::RequiresClause) {
        // `requires(R& r) { requires C<decltype(r.begin())>; }`: the operand of a nested requirement
        // is no type-constraint. The whole expression is asked: it declares `r`.
        if (n.kind == NodeKind::RequiresExpr && !type_constraint && !n.children.empty() && n.children.back()
            && std::any_of(n.children.back()->children.begin(), n.children.back()->children.end(), [](const NodePtr& c) {
                   return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Requires; })
            && !has_dependent(n) && !tree_has_dependent_name_ref(n)
            && evaluate_constraint(n, {}, {}, st, &st.root()).undecided) waiting.push_back(deep_copy(n));
        type_constraint = true;
    }
    if (!type_constraint && n.kind == NodeKind::TemplateId
        && !n.children.empty() && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* hd = head.resolved_decl;
        if (!hd && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            hd = head.children.back()->resolved_decl;
        }
        if (hd && hd->kind == DeclKind::Concept && !has_dependent(n)
            && !tree_has_dependent_name_ref(n)) {
            bool satisfied = false;
            // `decltype(f().begin())` in it may be known in the next round only.
            if (has_untyped_decltype(n, st, &st.root())) {
                waiting.push_back(deep_copy(n));
                return;
            }
            const long nameless = nameless_requests();
            const bool decided = evaluate_concept_id_to_bool(n, st, &st.root(), satisfied);
            if (!decided || nameless_requests() != nameless) waiting.push_back(deep_copy(n));
            return;
        }
    }
    if (n.kind == NodeKind::TemplateId && depth < 8) {
        // The expansion the lowerer's inline expander lowers
        // (lower_type.cpp): an alias whose body is not FULLY reduced
        // (`ref_t<it_t<V>>`, a decltype over another alias id) has no
        // registry-key form, but it is still a type the lowerer types.
        NodePtr r = try_reduce_alias_template_id_impl(n, st, 0,
                                                      /*allow_partial=*/true);
        if (r) {
            sweep_declared_type_object_calls_walk(*r, st, reg, depth + 1,
                                                  waiting, type_constraint);
        }
    }
    for (const auto& c : n.children) {
        if (c) sweep_declared_type_object_calls_walk(*c, st, reg, depth,
                                                     waiting, type_constraint);
    }
}

}  // namespace
}  // namespace instantiate_internal

void sweep_declared_type_object_calls(SymbolTable& st, const Node& root,
                                      const InstanceRegistry& registry,
                                      DeclaredTypeSweepState& state) {
    // The sweep reads the program and files requests; a requirement `{ e } noexcept` of each concept
    // asks for the exception specifications of all its functions.
    const semantics::FoldMapWindow fold_maps(st, "sweep_declared_type_object_calls");
    const std::vector<NodePtr> again = std::move(state.waiting);
    state.waiting.clear();
    for (const NodePtr& id : again)
        sweep_declared_type_object_calls_walk(*id, st, registry, 0, state.waiting);
    if (!state.root_done) {
        sweep_declared_type_object_calls_walk(root, st, registry, 0, state.waiting);
        state.root_done = true;
    }
    const auto& entries = registry.entries();
    for (std::size_t i = state.instances_done; i < entries.size(); ++i) {
        const auto& inst = entries[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        sweep_declared_type_object_calls_walk(*inst->tree, st, registry, 0, state.waiting);
    }
    state.instances_done = entries.size();
}

NodePtr try_reduce_alias_nameref_arg(const Node& a, SymbolTable& st) {
    return try_reduce_alias_nameref(a, st);
}

// C-5a (#1193) — the environment's answer to the ONE engine's
// `Head::member` question (`canonical::MemberAliasReduceFn`,
// canonical_name.h). This is `try_reduce_alias_nameref`'s body with
// its NameRef-chain walk removed: the engine's `peel_alias_target`
// already walks the alias chain and hands the QualifiedName TARGET
// over, so the only thing left that lived in instantiate.cpp is the
// reduction itself — which stays here because it substitutes the
// primary's body, and a speller may not.
//
// Same two guards the retired reducer carried, for the same reasons:
// a still-dependent shape is the PRIMARY's own body and reducing
// there would bake an unbound parameter into a key; a partially
// reduced result (`decay<int>::type`) would key the registry under a
// THIRD spelling, so it is refused and the alias spelling stands.
//
// Ownership is the CALLER's: the engine borrows a `const Node*` that
// has to outlive the spelling, so somebody must keep the tree, and
// that somebody is the pipeline — `Compiler::run_pipeline` parks it in
// the same object that owns the callback and frees the lot when the
// run ends. A `static` here would have been a process-lifetime cache
// (~240 small type nodes per TU) in a compiler whose ladder already
// sits at 39 GB.
NodePtr reduce_member_alias_for_key(const Node& qname, SymbolTable& st) {
    canonical::ReductionInProgress reducing;   // time6
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (!args_are_concrete(qname)) return nullptr;
    NodePtr rep = try_reduce_qname_member(qname, st);
    // #1313 — the RELAXED check (`reducible_st`), and the reason the
    // #1029 escape valve now applies here too: with the alias-template
    // reduction installed as ENVIRONMENT (canonical_name.h
    // `ArgAliasReduceFn`), the engine re-reduces an alias-template TID
    // in EVERY contract — including the peeled target this node
    // becomes, which #1241 part 1 routes through `spell_arg_via_hook`.
    // The strict check refused `iterator_traits<const char*, void>::
    // value_type -> remove_cv_t<const char>` for carrying an alias
    // template, so the member spelling stood and a whole family of
    // decoys was filed beside the reduced keys
    // (`basic_string<iterator_traits<const char*, void>::value_type,
    // …>` next to `basic_string<char, …>`). The `decay<int>::type`
    // arm above stays strict — nothing re-reduces a class-member
    // qualified name.
    //
    // #1204 — the same valve seen from the member-alias-chain side. The strict mode's reason ("nothing downstream re-reduces
    // it") stopped being true with #1241 part 1: BOTH peel arms of the
    // canonical engine now hand the peeled target to
    // `spell_arg_via_hook`, so an alias-TEMPLATE result (`using at =
    // Wrap<typename A<T>::z>` reducing to `Wrap<int*>`) is reduced to
    // `int**` before it can reach a key. Refusing it kept the whole
    // reduction instead, and the instance was filed under the alias
    // vocabulary `Box<AT<int>::at>` beside the real `Box<int**>` —
    // two keys for one type. Everything else stays refused: the valve
    // accepts only what `try_reduce_alias_template_id` itself can
    // reduce, `decay<int>::type` included in the refusal.
    if (!rep || !tree_is_fully_reduced(*rep, &st)) return nullptr;
    return rep;
}

NodePtr member_alias_type_as_written(const Node& qname, SymbolTable& st) {
    canonical::ReductionInProgress reducing;
    if (qname.kind != NodeKind::QualifiedName || !args_are_concrete(qname)) return nullptr;
    return try_reduce_qname_member(qname, st);
}

void reduce_alias_types_deep(NodePtr& n, SymbolTable& st) {
    if (!n) return;
    for (auto& c : n->children) reduce_alias_types_deep(c, st);
    NodePtr rep;
    if (n->kind == NodeKind::TemplateId) {
        rep = try_reduce_alias_template_id(*n, st);
    } else if (n->kind == NodeKind::QualifiedName) {
        rep = try_reduce_qname_member(*n, st);
    } else if ((n->kind == NodeKind::QualifiedType || n->kind == NodeKind::ReferenceType)
               && !n->children.empty() && n->children[0]) {
        // `const AL<T>` and `AL<T>&&` where the alias named a reference.
        const Node* const named = ast_helpers::peel_cv(n->children[0].get());
        if (named && named->kind == NodeKind::ReferenceType) rep = collapsed_reference_argument(*n, st);
    }
    if (rep) {
        // Who names an alias need not have access to the class that it stands for.
        open_the_members_named_in(*rep);
        rep->start_loc = n->start_loc;
        rep->end_loc = n->end_loc;
        n = std::move(rep);
    }
}

void reduce_member_alias_args(Node& root, SymbolTable& st) {
    reduce_member_alias_args_walk(root, st, /*in_static_assert=*/false);
}

namespace instantiate_internal {
namespace {

// True when a REDUCED type node cannot be spelled at the USE site.
// (moved from resolve_auto.cpp with its one caller, #1052.) The
// member-alias reducer below is shared with the registry-key
// speller, which reads a key from INSIDE the instance: there a nested
// class filed under its bare name (`Cont<int>::iterator` -> `It`) is a
// perfectly good key. A deduced TYPE SLOT is read where the variable
// is declared, and the qualification WAS the only spelling that
// reached that name (#987 / #997 say the same from the lookup side) —
// so a bare leaf that carries no pin, or one declared directly in a
// CLASS scope, is refused and the alias spelling stands. Anything
// else (a TemplateId, a builtin, a pointer to a namespace-scope
// class — `allocator<T>::value_type -> T`, the shape this issue is
// about) is adopted.
bool reduced_leaf_is_unspellable(const Node& n, SymbolTable& st) {
    const Node* t = &n;
    for (int peel = 0; t && peel < 8; ++peel) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType
            || t->kind == NodeKind::PointerType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        break;
    }
    if (!t) return true;
    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName) {
        return false;
    }
    // `List<int>::iterator`, a class of the instance, is spelled in full too.
    if (t->kind == NodeKind::QualifiedName && names_type_of_instance(*t, st)) return false;
    const Declaration* d = t->resolved_decl;
    if (t->kind == NodeKind::QualifiedName && !d && !t->children.empty()
        && t->children.back()) {
        d = t->children.back()->resolved_decl;
    }
    // `N::D::It` that names its class `D` is spelled in full.
    if (t->kind == NodeKind::QualifiedName && t->children.size() > 1) {
        const Node* const around = t->children[t->children.size() - 2].get();
        if (around && around->kind == NodeKind::NameRef && around->resolved_decl
            && names_plain_class(*around->resolved_decl)) return false;
        std::size_t at = 0;
        const Declaration* const outermost = declaration_past_namespaces(*t, st, at);
        if (outermost && at + 1 < t->children.size() && names_plain_class(*outermost)) return false;
    }
    if (!d) return true;
    return d->owning_scope
        && d->owning_scope->kind == ScopeKind::Class;
}

// The reduced type can end in a member alias of the class that wrote the
// argument: `It<Cell, reference>::reference` with `using reference = Ref;` is
// that class's `reference`. No use site spells it, but its declaration says
// what it is; false when that is no type of its own (`reduced_leaf_is_unspellable`).
bool read_alias_leaf(NodePtr& type, SymbolTable& st, int depth);

void reduce_inferred_alias_ids_walk(NodePtr& slot, SymbolTable& st, int depth) {
    if (!slot || depth > 8) return;
    for (auto& c : slot->children) {
        reduce_inferred_alias_ids_walk(c, st, depth + 1);
    }
    if (slot->kind == NodeKind::TemplateId) {
        // D1052 r2 — a DEPENDENT alias-template id is left alone, the
        // guard every other TemplateId caller in this file already
        // asks (`reduce_template_args_of`) and the one the member-alias
        // arm below gets from `reduce_member_alias_for_key`. The
        // reduction goes through `try_reduce_qname_member`, which picks
        // the class template's partial specialization BY THE ARGUMENT:
        // with an unbound `R` it can only ever pick the primary, so
        // `remove_cvref_t<R>` "reduced" to `R` — true for no `R` that
        // is a reference. #1052 made `resolve_func_def` reduce the
        // PRIMARY's deduced return slot too, and `views::all`'s
        // `auto operator()(R&& r)` stamped `ref_view<R>` in place of
        // `ref_view<remove_cvref_t<R>>`; instantiated at `R = V&` that
        // filed `ref_view<V&>`, whose `R* r_` read a `V&` cell as the
        // object (tests/std/ranges/pipe_size_then_iterate). The
        // instance's own slot is re-deduced after substitution, where
        // the argument is concrete and this arm reduces it exactly.
        if (!args_are_concrete(*slot)) return;
        if (NodePtr reduced = try_reduce_alias_template_id(*slot, st)) {
            slot = std::move(reduced);
            // c6f7 — an alias template whose type-id is a `decltype`
            // (`iter_reference_t<I> = decltype(*declval<I&>())`)
            // reduces to that DecltypeExpr, which is not a type shape
            // the deduction rules can read: `auto c = r;` over an
            // `r` declared `iter_reference_t<long*>` saw no top-level
            // reference to decay and spliced the spelling verbatim,
            // so `c` lowered as a `long&` BOUND to `r`'s referent
            // instead of a copy ([dcl.spec.auto.deduct]). Answer the
            // type it denotes through the key hook's own decltype
            // reducer (the one `infer_decltype_type` authority, with
            // its dependent / unspellable refusals).
            if (slot->kind == NodeKind::DecltypeExpr) {
                if (NodePtr denoted = try_reduce_decltype_arg(*slot, st)) {
                    slot = std::move(denoted);
                }
            }
        }
        return;
    }
    // c6f7 — the same for a DecltypeExpr that ARRIVES already reduced
    // (`infer_type` of a name declared `ref_t<long*>` hands back the
    // alias's `decltype(...)` type-id).
    if (slot->kind == NodeKind::DecltypeExpr) {
        if (NodePtr denoted = try_reduce_decltype_arg(*slot, st)) {
            slot = std::move(denoted);
        }
        return;
    }
    // #1428 — the MEMBER-alias half of the same hazard, and the one
    // `desugar_range_for` walks into on every container: a type
    // inferred from an instantiated return slot can be spelled
    // through an UNRELATED class's member alias. `vector<T>::begin()`
    // returns `iterator` = `pointer` =
    // `allocator_traits<allocator<T>>::pointer` = `allocator<T>::
    // value_type*`, so `const auto& m = *__it_K;` stamped
    // `const allocator<unique_ptr<A, default_delete<A>>>::value_type&`
    // on the loop variable. That spelling lowers fine (lower_type.cpp
    // reduces it) but the SEMANTIC side never re-asks: `infer_type`
    // has no route from a member-alias QualifiedName to the class it
    // names, so `*m` came back UNTYPED, `rank_args_vec` skipped its
    // conversion check for that argument (CB-30), and a call with
    // several same-arity candidates fell to the by-name rescue's
    // source order — `pick(const B&, int)` won over
    // `pick(const A&, int)` for an `A`. Same contract as the
    // alias-template arm above: `reduce_member_alias_for_key` refuses
    // a dependent shape (that would be the primary's own body) and a
    // partially reduced one, so anything it cannot resolve is left
    // byte-identical and this never guesses.
    //
    // ONE extra guard on top of that (`reduced_leaf_is_unspellable`
    // above): the reducer is shared with the registry-key speller,
    // which may drop a qualification this slot still needs.
    if (slot->kind == NodeKind::QualifiedName) {
        if (NodePtr reduced = reduce_member_alias_for_key(*slot, st)) {
            if (reduced_leaf_is_unspellable(*reduced, st)
                && !read_alias_leaf(reduced, st, depth)) return;
            slot = std::move(reduced);
        }
    }
}

// `V<int>::Ref` for the member `Ref` of the class `V<int>`; null for a class
// that is no member, or is one of a template's pattern.
NodePtr path_to_member_class(const Node& name) {
    const Declaration* cls = name.kind == NodeKind::NameRef ? name.resolved_decl : nullptr;
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node || cls->is_template
        || cls->ast_node->kind != NodeKind::ClassDecl || declared_in_template(*cls)) return nullptr;
    auto path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = name.start_loc;
    path->end_loc = name.end_loc;
    for (; cls; cls = cls->owning_scope && cls->owning_scope->kind == ScopeKind::Class
                ? cls->owning_scope->owning_decl : nullptr) {
        path->children.insert(path->children.begin(), named_class(*cls, name));
    }
    return path->children.size() > 1 ? std::move(path) : nullptr;
}

bool read_alias_leaf(NodePtr& type, SymbolTable& st, int depth) {
    NodePtr* leaf = &type;
    while (((*leaf)->kind == NodeKind::ReferenceType || (*leaf)->kind == NodeKind::QualifiedType
            || (*leaf)->kind == NodeKind::PointerType)
           && !(*leaf)->children.empty() && (*leaf)->children[0]) {
        leaf = &(*leaf)->children[0];
    }
    if (NodePtr path = path_to_member_class(**leaf)) {
        *leaf = std::move(path);
        return true;
    }
    const Declaration* const alias = alias_pin(**leaf);
    if (!alias || !means_one_type(**leaf)) return false;
    NodePtr named = deep_copy(*ast_helpers::alias_target_of(*alias->ast_node));
    if (!args_are_concrete(*named)) return false;
    reduce_inferred_alias_ids_walk(named, st, depth + 1);
    if (reduced_leaf_is_unspellable(*named, st)
        && (depth > 8 || !read_alias_leaf(named, st, depth + 1))) return false;
    *leaf = std::move(named);
    if (NodePtr collapsed = collapsed_reference_argument(*type, st)) type = std::move(collapsed);
    return true;
}

}  // namespace
}  // namespace instantiate_internal

void reduce_inferred_alias_ids(NodePtr& slot, SymbolTable& st) {
    reduce_inferred_alias_ids_walk(slot, st, 0);
}

const Node& reduced_alias_with_arguments(const Node& t, SymbolTable& st, NodePtr& hold) {
    if (!names_alias_with_arguments(t)) return t;
    hold = deep_copy(t);
    reduce_inferred_alias_ids(hold, st);
    return hold ? *hold : t;
}

namespace instantiate_internal {
namespace {

// w62 — the leaf of an inferred OPERAND type under its cv / reference /
// pointer wrappers, and the alias-template id that leaf denotes: the
// leaf itself, or the target of the non-template alias it names
// (`using IndexType = conditional_t<…>; IndexType current_;`). Null
// when the leaf is neither.
const Node* operand_alias_template_leaf(const Node& t, const Node** leaf_out) {
    const Node* leaf = &t;
    while ((leaf->kind == NodeKind::ReferenceType
            || leaf->kind == NodeKind::QualifiedType
            || leaf->kind == NodeKind::PointerType)
           && !leaf->children.empty() && leaf->children[0]) {
        leaf = leaf->children[0].get();
    }
    if (leaf_out) *leaf_out = leaf;
    const Node* tid = leaf;
    // #970 — aliases compose: Parent2 = Parent = conditional_t<...>
    // denotes the same type as Parent. Follow only bare alias-name
    // hops here, so no cv / reference wrapper can be discarded when
    // the leaf is replaced by the reduced template-id below.
    for (int hop = 0; hop < kArgReductionBackstop
                      && tid->kind == NodeKind::NameRef; ++hop) {
        const Node* next = value_category::alias_hop_through_pin(tid);
        if (!next || next == tid) break;
        tid = next;
    }
    // `using pointer = typename remove_reference_t<D>::pointer;` is a member of what the id names.
    if (tid->kind == NodeKind::QualifiedName) {
        const bool of_alias = std::any_of(tid->children.begin(), tid->children.end(), [](const NodePtr& c) {
            return c && c->kind == NodeKind::TemplateId && template_id_names_alias_template(*c);
        });
        return of_alias ? tid : nullptr;
    }
    if (tid->kind != NodeKind::TemplateId
        || !template_id_names_alias_template(*tid)) {
        return nullptr;
    }
    return tid;
}

// w118 (#2136) — a `Head<Args>::member` QualifiedName anywhere in `t`:
// the member-alias shape `reduce_inferred_alias_ids` reduces (#1428)
// through `reduce_member_alias_for_key`, which needs no instance.
bool spells_template_id_member(const Node& t) {
    if (t.kind == NodeKind::QualifiedName) {
        for (const auto& c : t.children) {
            if (c && c->kind == NodeKind::TemplateId) return true;
        }
    }
    for (const auto& c : t.children) {
        if (c && spells_template_id_member(*c)) return true;
    }
    return false;
}

bool spells_alias_template_id(const Node& t) {
    if (t.kind == NodeKind::TemplateId && template_id_names_alias_template(t)) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && spells_alias_template_id(*c)) return true;
    }
    return false;
}

}  // namespace
}  // namespace instantiate_internal

bool operand_type_spells_alias_template(const Node& t) {
    return operand_alias_template_leaf(t, nullptr) != nullptr
           || spells_alias_template_id(t);
}

bool unevaluated_type_spells_reducible_alias(const Node& t) {
    return operand_type_spells_alias_template(t)
           || spells_template_id_member(t);
}

bool operand_leaf_spells_template_id_member(const Node& t) {
    const Node* leaf = &t;
    for (int peel = 0; leaf && peel < 8; ++peel) {
        if (leaf->kind != NodeKind::ReferenceType
            && leaf->kind != NodeKind::QualifiedType
            && leaf->kind != NodeKind::PointerType) {
            break;
        }
        leaf = leaf->children.empty() ? nullptr : leaf->children[0].get();
    }
    if (!leaf || leaf->kind != NodeKind::QualifiedName) return false;
    for (const auto& c : leaf->children) {
        if (c && c->kind == NodeKind::TemplateId) return true;
    }
    return false;
}

void reduce_inferred_operand_type(NodePtr& slot, SymbolTable& st) {
    if (!slot) return;
    const Declaration* named = nullptr;
    // `add_rvalue_reference_t<B&>` is `B&`, and `using B = iterator_t<R>;` names an alias template again.
    for (int step = 0; step < kArgReductionBackstop; ++step) {
        // The leaf first: a member alias naming an alias-template id is
        // replaced by that id's reduction (the alias NAME is kept when its
        // target is a class or does not reduce — the reducer answers null).
        NodePtr* leaf = &slot;
        while ((*leaf)->kind == NodeKind::ReferenceType
               || (*leaf)->kind == NodeKind::QualifiedType
               || (*leaf)->kind == NodeKind::PointerType) {
            if ((*leaf)->children.empty() || !(*leaf)->children[0]) break;
            leaf = &(*leaf)->children[0];
        }
        const Declaration* const name = (*leaf)->kind == NodeKind::NameRef ? (*leaf)->resolved_decl : nullptr;
        if (step && (!name || name == named || !operand_alias_template_leaf(**leaf, nullptr))) return;
        named = name;
        if ((*leaf)->kind == NodeKind::NameRef) {
            if (const Node* tid = operand_alias_template_leaf(**leaf, nullptr)) {
                if (args_are_concrete(*tid)) {
                    NodePtr r;
                    if (tid->kind == NodeKind::TemplateId) {
                        r = try_reduce_alias_template_id(*tid, st);
                    } else {
                        r = deep_copy(*tid);
                        reduce_inferred_alias_ids(r, st);
                        // `D::pointer` of a class in `D` keeps its name, with `D` for the id.
                        if (r && r->kind == NodeKind::QualifiedName) {
                            if (operand_alias_template_leaf(*r, nullptr)) r = nullptr;
                            else ast_helpers::flatten_qualified_names(*r);
                        }
                    }
                    if (r) {
                        r->start_loc = (*leaf)->start_loc;
                        r->end_loc = (*leaf)->end_loc;
                        *leaf = std::move(r);
                    }
                }
            }
        }
        reduce_inferred_alias_ids(slot, st);
    }
}

namespace instantiate_internal {
namespace {

// True if any node in `t` still spells a placeholder type (`auto`,
// `decltype(auto)`). Such a slot is not an answer yet — the reducer
// below refuses to bake one into a registry key, the same rule
// `fold_intrinsics` applies to its `decltype` arguments.
bool spells_placeholder(const Node& t) {
    if (t.kind == NodeKind::BuiltinType && t.keyword_id == KeywordId::Auto) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && spells_placeholder(*c)) return true;
    }
    return false;
}

// `decltype(expr)` sitting directly in a template-argument position —
// `minmax_result<range_value_t<R>>` after substitution, or the plain
// `Res<decltype(1 + 1)>` a user can write by hand. `canonical::spell`
// only knows the `decltype(name)` form (it peels the name's declared
// type); every other operand shape made it return false, and the two
// sides of the contract then disagreed: the instantiator's `spell`
// wrapper filled the position with its `<expr>` placeholder and
// registered `Res<<expr>>`, while `lower_type`'s
// `canonicalize_template_id` failed outright and gave the variable a
// null type. The result was a class instance nobody could name —
// `(Local out ?)` and a `member-access on non-class type` Placeholder
// at every use (#495, the blocker under `ranges::minmax(R&&)`).
//
// Reducing here rather than in `canonical::spell` is deliberate: the
// speller is purely syntactic, and answering "what type is this
// expression" needs the SymbolTable. The hook is the designed
// st-aware extension point and is applied by BOTH sides at every
// argument position, so the registration key and the lookup key move
// together — the one rule this file must never break.
//
// Deliberately conservative. A dependent operand keeps its verbatim
// spelling: its type is not knowable until the enclosing template is
// instantiated, and rewriting it would desynchronise the primary's
// key from its instances. Anything `infer_type` can't answer, or
// answers with a placeholder or an unspellable shape, falls back to
// the previous behaviour.
static NodePtr decltype_arg_now(const Node& a, SymbolTable& st, const Scope* scope) {
    // #1203 — ONE authority for "what type does this `decltype`
    // denote" (deduce_decltype.cpp, `infer_decltype_type`), shared with the IR
    // type lowerer. The private copy this replaced typed only a BARE
    // name and a parenthesised one: every compound operand (`s.m`,
    // `*p`, `a + b`, `p[0]`, `f()`) fell through to the caller's BARE
    // `<expr>` placeholder, so every unspellable `decltype` argument in
    // the TU collapsed onto ONE instance. It also wrapped the reference
    // for the parenthesised form only — `decltype(*p)` keyed as `int`
    // where the declaration denotes `int&` — and left the synthesised
    // `ReferenceType` with no `punct_id` at all.
    NodePtr ty = infer_decltype_type(a, st, scope,
                                     st.instance_registry());
    if (!ty || spells_placeholder(*ty)) return nullptr;
    // `B b(3);` whose class is not deduced yet (#2797).
    if (type_is_pending_ctad_name(*ty)) return nullptr;
    // #1493 — a TYPE-dependent operand ([temp.dep.expr]/3: an
    // id-expression whose declared type names a template parameter,
    // `decltype(value)` for `const U& value`) carries no
    // `is_dependent` flag of its own — the flag marks names that
    // bind to a parameter, not names whose TYPE does — so
    // `has_dependent(a)` above passes it, and in the PRIMARY's body
    // the answer is `const U&`. Keying that files a decoy
    // (`rr<const U&>`) that the primary's `rr<decltype(value)>::type`
    // then resolves against, and its member reads the unbound `U`
    // in every instance. Same refusal as the operand check: the
    // instance re-reduces `decltype(value)` with its own parameter.
    if (has_dependent(*ty)) return nullptr;
    // Only accept a replacement the speller can actually render;
    // otherwise the key would degrade to `<expr>` anyway and we would
    // have paid for the inference for nothing.
    std::string probe;
    if (!canonical::spell(*ty, probe, st.target_info()) || probe.empty()) return nullptr;
    return ty;
}

}  // namespace

NodePtr try_reduce_decltype_arg(const Node& a, SymbolTable& st,
                                const Scope* scope) {
    if (a.kind != NodeKind::DecltypeExpr) return nullptr;
    if (a.children.empty() || !a.children[0]) return nullptr;
    if (has_dependent(a)) return nullptr;
    // A key is spelled from the types of all its arguments, and a member of a view names `iterator_t<V>`, a
    // `decltype`, many times: 4 types were asked for 23000 times. As for the names of members (`try_reduce_qname_member`),
    // a type found stays the type until another instance is known.
    const InstanceRegistry* const registry = st.instance_registry();
    std::string key;
    if (registry) {
        if (st.reduced_member_names_instances != registry->entries().size()) {
            st.reduced_member_names.clear();
            st.reduced_member_names_instances = registry->entries().size();
        }
        key = "decltype" + std::to_string(a.tu_index) + ':' + std::to_string(reinterpret_cast<std::uintptr_t>(scope)) + ':'
            + std::to_string(reinterpret_cast<std::uintptr_t>(current_substitution_scope()));
        append_decltype_contexts(a, key);
        semantics::append_structural_key(a, key);
        if (const auto known = st.reduced_member_names.find(key); known != st.reduced_member_names.end()) {
            if (semantics::fold_maps_checked()) check_kept_type(*known->second.type, [&] { return decltype_arg_now(a, st, scope); });
            return deep_copy(*known->second.type);
        }
    }
    // `decltype(U<char>().h()) U<char>::h()` asks the function for its type, and that is this `decltype`.
    struct Reduced {
        const std::string& key;
        const Reduced* outer;
    };
    static thread_local const Reduced* being_reduced = nullptr;
    for (const Reduced* r = being_reduced; r && !key.empty(); r = r->outer)
        if (r->key == key) {
            note_cut_evaluation();
            return nullptr;
        }
    const Reduced now{key, being_reduced};
    struct Around {
        const Reduced*& top;
        const Reduced* outer;
        ~Around() { top = outer; }
    } around{being_reduced, being_reduced};
    being_reduced = &now;
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for();
    const long guesses = undecided_alias_pick_count();
    NodePtr type = decltype_arg_now(a, st, scope);
    // `decltype(r)::size` with `If<List<>::has<int>(), A, B>::type r;` while the call has no value: `A` is a guess.
    if (guesses != undecided_alias_pick_count()) return nullptr;
    if (type && !key.empty() && cuts == cut_evaluation_count() && waits == class_requests_waited_for() && st.reduced_member_names_instances == registry->entries().size()
        && tree_is_fully_reduced(*type, &st) && !holds_pending_ctad_name(*type))
        st.reduced_member_names[std::move(key)] = {deep_copy(*type)};
    return type;
}

// Each `decltype` in `n` becomes the type it denotes, where that is known.
bool name_nested_decltypes(Node& n, SymbolTable& st) {
    bool named = false;
    for (NodePtr& c : n.children) {
        if (!c || c->kind == NodeKind::LambdaExpr) continue;
        if (NodePtr type = try_reduce_decltype_arg(*c, st)) {
            c = std::move(type);
            named = true;
        } else if (name_nested_decltypes(*c, st)) {
            named = true;
        }
    }
    return named;
}

}  // namespace instantiate_internal

NodePtr reduce_decltype_template_arg(const Node& a, SymbolTable& st,
                                     const Scope* scope) {
    return try_reduce_decltype_arg(a, st, scope);
}

namespace instantiate_internal {

// #1027 — a PLAIN (non-template) type alias whose target is a
// class-template TemplateId (`using NP = std::unique_ptr<N>;`).
//
// `spell_impl`'s NameRef peel walks the alias chain and then spells the
// target VERBATIM. That target's own TemplateArgList is only completed
// with the primary's DEFAULT arguments as a side effect of
// `build_mapping` mutating the node in place, the first time the
// instantiator materialises it — so what a use site spells depends on
// DOCUMENT ORDER. A lambda's closure class is hoisted to the front of
// the Root, ahead of the alias's own declaration, so
// `[]() -> std::vector<NP>` is spelled before anything filled
// `unique_ptr<N>`'s `default_delete<N>`, minting a DECOY key
// `vector<std::unique_ptr<N>, allocator<std::unique_ptr<N>>>` beside
// the engine-spelled one. Under `--program` that decoy is a second
// ir::Class for one specialization and other TUs resolve against it
// (#1018 mechanism 2).
//
// Re-canonicalise here instead of peeling one hop: run the same
// default-arg fill a direct use of the TemplateId gets, on a PRIVATE
// copy (a spelling path must never mutate the alias declaration's
// AST), and hand the completed tree back only when it actually GREW —
// so every already-complete spelling keeps its existing key byte for
// byte.
NodePtr try_reduce_plain_alias_tid(const Node& a, SymbolTable& st) {
    const Node* leaf = nullptr;
    if (a.kind == NodeKind::NameRef) {
        leaf = &a;
    } else if (a.kind == NodeKind::QualifiedName
               && !a.children.empty()
               && a.children.back()
               && a.children.back()->kind == NodeKind::NameRef) {
        // #1029 — hand `peel_alias_target` the QualifiedName NODE, not
        // its leaf: a namespace-qualified alias (`app::NP`) carries its
        // `resolved_decl` on the QualifiedName and leaves the leaf
        // NameRef unstamped, so the leaf alone never looked like an
        // alias and the decoy key survived.
        leaf = &a;
    }
    if (!leaf) return nullptr;
    // `peel_alias_target` already bounds the chain and
    // refuses a target carrying an unbound template parameter.
    const Node* tgt = canonical::peel_alias_target(*leaf);
    if (!tgt || tgt->kind != NodeKind::TemplateId
        || tgt->children.size() < 2 || !tgt->children[0]
        || !tgt->children[1]) {
        return nullptr;
    }
    const Node& head = *tgt->children[0];
    const Declaration* d = nullptr;
    if (head.kind == NodeKind::NameRef) {
        d = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()) {
        d = head.resolved_decl;
        if (!d) d = head.children.back()->resolved_decl;
    }
    if (!d || !d->template_decl_node) return nullptr;
    // Alias TEMPLATES belong to the other leg
    // (`try_reduce_alias_template_id`); this one only completes a
    // CLASS template's default arguments.
    if (d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl) {
        return nullptr;
    }
    const Node& tdecl = *d->template_decl_node;
    if (tdecl.kind != NodeKind::TemplateDecl || tdecl.children.empty()) {
        return nullptr;
    }
    const std::size_t before = tgt->children[1]->children.size();
    NodePtr tid_owned = deep_copy(*tgt);
    if (!tid_owned || tid_owned->children.size() < 2
        || !tid_owned->children[1]) {
        return nullptr;
    }
    DefaultFillScratch scratch{tid_owned.get()};
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    if (!build_mapping(tdecl, *tid_owned, mapping, pack_map, st)) {
        return nullptr;
    }
    if (tid_owned->children[1]->children.size() <= before) {
        return nullptr;  // nothing was missing — keep the existing key
    }
    if (!tree_is_fully_reduced(*tid_owned, &st)) return nullptr;
    std::string probe;
    if (!canonical::spell(*tid_owned, probe, st.target_info()) || probe.empty()) return nullptr;
    return tid_owned;
}

}  // namespace instantiate_internal

// `Opt<V>` in the body of a function template, with `using V = int;` in that body: the type is
// written in the instance, whose copies have no pin to a name in another template.
static bool names_block_alias_of_template(const Node& n) {
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    const Scope* const in = d && d->ast_node && !d->is_template ? d->owning_scope : nullptr;
    if (!in || (in->kind != ScopeKind::Function && in->kind != ScopeKind::Block) || !scope_inside_template(in)) return false;
    const Node* const target = ast_helpers::alias_target_of(*d->ast_node);
    return target && !tree_has_dependent_name_ref(*target) && !subtree_has_decltype(*target);
}

bool has_block_alias_of_template(const Node& n) {
    return names_block_alias_of_template(n)
        || std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && has_block_alias_of_template(*c); });
}

void write_block_aliases_out(NodePtr& n) {
    for (int hop = 0; hop < 16 && names_block_alias_of_template(*n); ++hop)
        n = deep_copy(*ast_helpers::alias_target_of(*n->resolved_decl->ast_node));
    for (NodePtr& c : n->children)
        if (c) write_block_aliases_out(c);
}

namespace instantiate_internal {
namespace {

// The aliases of the namespaces with one name, and what the program names in their bodies.
struct AliasesOfNamespace {
    std::vector<const Node*> aliases;
    std::unordered_set<std::string_view> names;
    bool named = false;   // anywhere: `pmr::x`, `using namespace std::pmr;`, `namespace p = std::pmr;`
};

struct NamesOfAliases {
    std::unordered_map<std::string_view, AliasesOfNamespace> spaces;
    std::unordered_set<const Node*> unnamed;

    void collect(const Node& n, AliasesOfNamespace* in) {
        for (const NodePtr& c : n.children) {
            if (c->kind == NodeKind::NamespaceBody) {
                collect(*c, in);
            } else if (c->kind == NodeKind::NamespaceDecl) {
                const bool own = c->keyword_id != KeywordId::Inline && c->children[0]->kind == NodeKind::NameRef;
                collect(*c, own ? &spaces[c->children[0]->text] : nullptr);
            } else if (in && c->kind == NodeKind::UsingAliasDecl && c->children.size() == 2
                       && c->children[1]->kind == NodeKind::TemplateId) {
                in->aliases.push_back(c.get());
                unnamed.insert(c.get());
            }
        }
    }
    // The names in `n`, which is in the bodies of `around`.
    void read(const Node& n, std::vector<AliasesOfNamespace*>& around) {
        if (n.kind == NodeKind::UsingAliasDecl && unnamed.count(&n)) return;
        if (!n.text.empty()) {
            if (const auto it = spaces.find(n.text); it != spaces.end()) it->second.named = true;
            for (AliasesOfNamespace* const space : around) space->names.insert(n.text);
        }
        const bool space = n.kind == NodeKind::NamespaceDecl && n.children[0]->kind == NodeKind::NameRef;
        const auto it = space ? spaces.find(n.children[0]->text) : spaces.end();
        if (it != spaces.end()) around.push_back(&it->second);
        for (std::size_t i = space ? 1 : 0; i < n.children.size(); ++i)
            if (n.children[i]) read(*n.children[i], around);
        if (it != spaces.end()) around.pop_back();
    }
};

}  // namespace

std::unordered_set<const Node*> aliases_nobody_names(const Node& root) {
    NamesOfAliases all;
    all.collect(root, nullptr);
    if (all.unnamed.empty()) return {};
    std::vector<AliasesOfNamespace*> around;
    all.read(root, around);
    // What an alias stands for is named where the alias is.
    for (auto& [name, space] : all.spaces) around.push_back(&space);
    for (bool more = true; more;) {
        more = false;
        for (auto& [name, space] : all.spaces) {
            for (const Node* const alias : space.aliases) {
                if (!space.named && !space.names.count(alias->children[0]->text)) continue;
                if (!all.unnamed.erase(alias)) continue;
                all.read(*alias->children[1], around);
                more = true;
            }
        }
    }
    return std::move(all.unnamed);
}

}  // namespace instantiate_internal
