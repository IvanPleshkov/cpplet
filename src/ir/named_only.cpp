#include "ir/named_only.h"

#include "ir/ir.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "target/target.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ir {

namespace {

using ::Node;
using ::NodeKind;
using ::NodePtr;
using ast_helpers::child_at;
using ast_helpers::peel_cv;

// The name in `f`, `N::f`, `f<int>`; empty for an operator.
std::string_view leaf_of(const Node* n) {
    while (n && !n->children.empty()
           && (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId))
        n = n->kind == NodeKind::QualifiedName ? n->children.back().get() : n->children[0].get();
    return n && n->kind == NodeKind::NameRef ? n->text : std::string_view{};
}

// What names the entity that `n` declares.
const Node* name_slot(const Node& n) {
    switch (n.kind) {
    case NodeKind::VarDecl: case NodeKind::FieldDecl: case NodeKind::BitFieldDecl:
    case NodeKind::TypedefDecl: case NodeKind::ParamDecl: case NodeKind::FuncDecl:
    case NodeKind::FuncDef: case NodeKind::TemplateNonTypeParam: case NodeKind::TemplateTemplateParam:
    case NodeKind::RangeForStmt: case NodeKind::OutOfLineDtorDef:
        return child_at(n, 1);
    case NodeKind::UsingAliasDecl: case NodeKind::ClassDecl: case NodeKind::EnumDecl:
    case NodeKind::Enumerator: case NodeKind::ConceptDecl: case NodeKind::TemplateTypeParam:
    case NodeKind::Capture: case NodeKind::CtorDecl: case NodeKind::CtorDef:
        return child_at(n, 0);
    default:
        return nullptr;
    }
}

bool is_function(const Node& n) {
    return n.kind == NodeKind::FuncDecl || n.kind == NodeKind::FuncDef
        || n.kind == NodeKind::CtorDecl || n.kind == NodeKind::CtorDef;
}

bool is_destructor(const Node& n) {
    return n.kind == NodeKind::DtorDef || n.kind == NodeKind::OutOfLineDtorDef;
}

const Node* parameters_of(const Node& f) {
    for (const NodePtr& c : f.children)
        if (c && c->kind == NodeKind::ParamList) return c.get();
    return nullptr;
}

bool is_auto(const Node* t) {
    while (t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType
                 || t->kind == NodeKind::QualifiedType || t->kind == NodeKind::PackExpansion)) t = child_at(*t, 0);
    return t && (t->kind == NodeKind::ConstrainedAutoType
                 || (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Auto));
}

// Is `part` only the name of the variable that `n` declares, of a type that is written?
bool names_variable(const Node& n, const Node& part) {
    return (n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl || n.kind == NodeKind::FieldDecl
            || n.kind == NodeKind::BitFieldDecl) && &part == name_slot(n)
        && part.kind == NodeKind::NameRef && part.children.empty() && !is_auto(child_at(n, 0));
}

bool has_modifier(const Node& list, KeywordId k) {
    return std::any_of(list.children.begin(), list.children.end(), [k](const NodePtr& c) {
        return c && c->kind == NodeKind::TokenKw && c->keyword_id == k; });
}

bool identifier_char(char c) {
    return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// The traits that are answered for a class that is only declared.
bool asks_no_members(std::string_view trait) {
    static const std::unordered_set<std::string_view> traits = {
        "__is_same", "__is_class", "__is_union", "__is_enum", "__is_pointer", "__is_void", "__is_const", "__is_volatile",
        "__is_reference", "__is_lvalue_reference", "__is_rvalue_reference", "__is_array", "__is_function",
        "__is_member_pointer", "__is_integral", "__is_floating_point", "__is_arithmetic", "__is_scalar",
    };
    return traits.count(trait) != 0;
}

// `N::H<Bx<char>>::In` -> `In`, `H<int>` -> `H`
std::string_view last_name(std::string_view key) {
    std::size_t from = 0;
    int depth = 0;
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (key[i] == '<' || key[i] == '(') ++depth;
        else if (key[i] == '>' || key[i] == ')') --depth;
        else if (depth == 0 && key.compare(i, 2, "::") == 0) from = i + 2;
    }
    key = key.substr(from);
    return key.substr(0, key.find('<'));
}

// `N::H<Bx<char>>::In` -> { "H<Bx<char>>" }: the components that are template-ids.
std::vector<std::string_view> template_ids_of(std::string_view key) {
    std::vector<std::string_view> out;
    std::size_t from = 0;
    int depth = 0;
    for (std::size_t i = 0; i <= key.size(); ++i) {
        const bool cut = i == key.size() || (depth == 0 && key.compare(i, 2, "::") == 0);
        if (cut) {
            const std::string_view part = key.substr(from, i - from);
            if (part.find('<') != std::string_view::npos) out.push_back(part);
            from = i + 2;
            ++i;
        } else if (key[i] == '<' || key[i] == '(') {
            ++depth;
        } else if (key[i] == '>' || key[i] == ')') {
            --depth;
        }
    }
    return out;
}

// A declaration with the template heads around it.
struct Pattern {
    const Node* decl;      // of a template: the innermost head
    std::vector<const Node*> heads;
};

// Names that may denote the class, or something of a type made of it. They are compared as
// text: a name too many makes no proof, never a wrong one.
struct Names {
    std::unordered_set<std::string_view> all;
    std::unordered_set<std::string_view> direct;   // the class itself
    std::unordered_set<int> operators;             // of functions that return it
    bool conversions = false;
    std::unordered_map<std::string_view, std::vector<const Node*>> types;   // of variables; null: not known
    std::unordered_set<std::string_view> hides;    // of the function: nothing else is meant by these
    std::unordered_map<std::string_view, std::vector<const Node*>> values;   // of the parameters of one instance
};

}  // namespace

struct NamedOnly::Program {
    const InstanceRegistry& registry;
    const Module& module;
    const target::TargetInfo& target;
    std::vector<NodePtr> written;
    std::unordered_map<std::string_view, std::vector<Pattern>> templates;
    std::unordered_map<std::string_view, std::vector<Pattern>> functions;
    decltype(Names::types) types;
    std::unordered_set<std::string_view> class_templates;
    std::unordered_set<std::string_view> concepts;
    std::unordered_set<std::string_view> inherits_constructors;
    std::vector<const Node*> lambdas;
    std::unordered_map<std::string_view, int> opened;    // the parameters of the templates around
    std::unordered_set<const Node*> parameters;          // the names of template parameters
    std::unordered_map<std::string_view, std::vector<const Node*>> ids;   // `v<int>`, by `v`
    std::unordered_set<std::string> members_with_a_body;   // `H::f` for each instance of `H`
    std::unordered_map<const Node*, const Instance*> classes;
    std::unordered_map<const Node*, bool> answers;   // false while it is computed

    Program(const InstanceRegistry& r, const Module& m, const target::TargetInfo& t, std::vector<NodePtr> w)
        : registry(r), module(m), target(t), written(std::move(w)) {
        std::vector<const Node*> heads;
        for (const NodePtr& root : written)
            if (root) index(*root, heads, {});
        for (const auto& i : registry.entries())
            if (i && i->tree && i->tree->kind == NodeKind::ClassDecl) classes.emplace(i->tree.get(), i.get());
        for (const auto& f : module.functions)
            if (f->body && f->owning_class)
                members_with_a_body.insert(std::string(last_name(f->owning_class->name)) + "::" + std::string(last_name(f->name)));
    }

    void index(const Node& n, std::vector<const Node*>& heads, std::string_view cls) {
        if (n.kind == NodeKind::TemplateDecl) {
            heads.push_back(&n);
            open_parameters(n, 1);
        }
        if (n.kind == NodeKind::NameRef)
            if (const auto open = opened.find(n.text); open != opened.end() && open->second > 0) parameters.insert(&n);
        if (n.kind == NodeKind::LambdaExpr) lambdas.push_back(&n);
        if (n.kind == NodeKind::TemplateId) ids[leaf_of(&n)].push_back(&n);
        const Node* const name = name_slot(n);
        const std::string_view leaf = leaf_of(name);
        if (n.kind == NodeKind::ClassDecl) cls = leaf;
        if (n.kind == NodeKind::UsingDecl && n.int_value == 1) inherits_constructors.insert(cls);
        if (is_function(n)) {
            functions[leaf].push_back({&n, heads});
            const Node* const params = parameters_of(n);
            if (heads.empty() && params
                && std::any_of(params->children.begin(), params->children.end(),
                               [](const NodePtr& p) { return p && is_auto(child_at(*p, 0)); }))
                templates[leaf].push_back({&n, heads});
        }
        variables(n, types);
        // The declaration of a template, under each of its names: `H` and `f` for `H<T>::f`.
        if (!heads.empty() && name && (n.kind == NodeKind::ClassDecl || n.kind == NodeKind::UsingAliasDecl
                                       || n.kind == NodeKind::ConceptDecl || n.kind == NodeKind::VarDecl || is_function(n))
            && declared_by(*heads.back()) == &n) {
            if (n.kind == NodeKind::ClassDecl) class_templates.insert(leaf);
            if (n.kind == NodeKind::ConceptDecl) concepts.insert(leaf);
            if (name->kind == NodeKind::QualifiedName) {
                for (const NodePtr& c : name->children)
                    if (c) templates[leaf_of(c.get())].push_back({heads.back(), heads});
            } else {
                templates[leaf].push_back({heads.back(), heads});
            }
        }
        for (const NodePtr& c : n.children)
            if (c) index(*c, heads, cls);
        if (n.kind == NodeKind::TemplateDecl) {
            heads.pop_back();
            open_parameters(n, -1);
        }
    }

    void open_parameters(const Node& head, int by) {
        if (const Node* const list = child_at(head, 0))
            for (const NodePtr& c : list->children)
                if (c) opened[leaf_of(name_slot(*c))] += by;
    }

    // The variables that the node `n` itself declares.
    static void variables(const Node& n, decltype(Names::types)& types) {
        if (n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl || n.kind == NodeKind::FieldDecl
            || n.kind == NodeKind::BitFieldDecl || n.kind == NodeKind::TemplateNonTypeParam) {
            types[leaf_of(name_slot(n))].push_back(child_at(n, 0));
        } else if (n.kind == NodeKind::StructuredBindingDecl && child_at(n, 1)) {
            for (const NodePtr& b : n.children[1]->children)
                if (b) types[b->text].push_back(nullptr);
        } else if (n.kind == NodeKind::RangeForStmt || n.kind == NodeKind::Enumerator
                   || (n.kind == NodeKind::Capture && n.children.size() > 1)) {
            types[leaf_of(name_slot(n))].push_back(nullptr);
        }
    }

    static const Node* declared_by(const Node& head) {
        const Node* d = &head;
        while (d && (d->kind == NodeKind::TemplateDecl || d->kind == NodeKind::DeclModifierList))
            d = d->children.empty() ? nullptr : d->children.back().get();
        return d;
    }

    bool holds(const Node& tree);
};

namespace {

// Does anything need the class of one instance?
class Need {
public:
    Need(NamedOnly::Program& program, const Instance& target) : p_(program), target_(target) {
        const std::vector<std::string_view> ids = template_ids_of(target.name);
        if (!ids.empty() && target.name.size() >= ids.back().size()
            && target.name.compare(target.name.size() - ids.back().size(), std::string::npos, ids.back()) == 0) {
            key_ = ids.back();
            head_ = key_.substr(0, key_.find('<'));
        }
        inside(*target.tree);
    }

    bool anything() {
        if (head_.empty()) return true;
        const auto own = p_.templates.find(head_);
        if (own == p_.templates.end()) return true;
        for (const Pattern& of : own->second) members(*of.decl);
        names_ = &written_;
        spread_all(written_, false);
        everywhere_ = written_;
        names_ = &everywhere_;
        spread_all(everywhere_, true);
        for (const NodePtr& r : p_.written)
            if (r && needs(*r, false)) return true;
        for (const auto& i : p_.registry.entries())
            if (i && i.get() != &target_ && i->tree && has_cast_to_it(*i->tree)) return true;
        for (const auto& i : p_.registry.entries())
            if (i && i.get() != &target_ && (contains_key(i->name) || is_made_of_it(*i)) && instance_needs(*i)) {
                if (i->tree && i->tree->kind == NodeKind::ClassDecl && p_.holds(*i->tree)) {
                    asked_.clear();   // `H<Bx<char>>` is only named, too
                    asked_deduced_.clear();
                } else {
                    return true;
                }
            }
        return code_needs();
    }

private:
    NamedOnly::Program& p_;
    const Instance& target_;
    std::string_view key_, head_;                 // `Bx<char>`, `Bx`
    std::unordered_set<const Node*> inside_;      // the nodes of the class
    std::unordered_set<std::string_view> members_;
    bool has_bases_ = false;
    Names written_;                               // in the program as it is written
    Names everywhere_;                            // and in the instances
    const Names* names_ = nullptr;                // one of them
    const Names* local_ = nullptr;                // inside of a function or a template
    const Node* required_ = nullptr;              // the parameters of the requires-expression around
    bool in_template_ = false;                    // of one that got the class
    std::unordered_set<std::string_view> asked_;  // templates
    std::unordered_set<std::string_view> asked_deduced_;
    std::string_view class_;                      // whose members are read
    bool code_names_it_ = true;                   // the function whose lowered code is read

    void inside(const Node& n) {
        inside_.insert(&n);
        for (const NodePtr& c : n.children)
            if (c) inside(*c);
    }

    void members(const Node& n) {
        if (n.kind == NodeKind::BaseSpec) has_bases_ = true;
        const std::string_view name = leaf_of(name_slot(n));
        if (!name.empty()) members_.insert(name);
        for (const NodePtr& c : n.children)
            if (c) members(*c);
    }

    // --- Which names ---

    bool contains_key(std::string_view text) const {
        for (std::size_t at = text.find(key_); at != std::string_view::npos; at = text.find(key_, at + 1))
            if (at == 0 || !identifier_char(text[at - 1])) return true;
        return false;
    }

    bool known(std::string_view name) const {
        return name == head_ || names_->all.count(name) || (local_ && local_->all.count(name));
    }

    bool is_direct_name(std::string_view name) const {
        return name == head_ || names_->direct.count(name) || (local_ && local_->direct.count(name));
    }

    // `Bx<int>` beside the class `Bx<char>`.
    bool is_other_instance(const Node& id) const {
        const Node* const args = child_at(id, 1);
        const Node* const own = target_.synth_args_tree.get();
        return leaf_of(&id) == head_ && args && own && are_different(*args, *own);
    }

    // Is every template of this name one of a class?
    bool is_class_template(std::string_view name) const {
        const auto found = p_.templates.find(name);
        return p_.class_templates.count(name) && !p_.types.count(name) && found != p_.templates.end()
            && std::all_of(found->second.begin(), found->second.end(), [](const Pattern& of) {
                   const Node* const d = NamedOnly::Program::declared_by(*of.decl);
                   return d && (d->kind == NodeKind::ClassDecl || (is_function(*d) && name_slot(*d) && name_slot(*d)->kind == NodeKind::QualifiedName)); });
    }

    // Two lists of arguments of one class template that are not the same, whatever the names in
    // them stand for. The one that is written may leave out what has a default.
    bool are_different(const Node& written, const Node& own) const {
        std::vector<const Node*> args;
        for (const NodePtr& c : written.children) {
            const bool is_pack = c && c->kind == NodeKind::PackExpansion;
            const Node* const name = is_pack ? child_at(*c, 0) : c.get();
            const std::vector<const Node*>* const values = name && name->kind == NodeKind::NameRef ? values_of(*name) : nullptr;
            if (values) args.insert(args.end(), values->begin(), values->end());
            else if (is_pack && name && c == written.children.back()) args.resize(std::max(args.size(), own.children.size()), name);
            else if (!c || is_pack) return false;
            else args.push_back(c.get());
        }
        if (args.size() > own.children.size()) return true;
        for (std::size_t i = 0; i < args.size(); ++i)
            if (args[i] && own.children[i] && is_different(*args[i], *own.children[i])) return true;
        return false;
    }

    // What the parameter `name` stands for in the instance that is read.
    const std::vector<const Node*>* values_of(const Node& name) const {
        if (!local_ || !p_.parameters.count(&name)) return nullptr;
        const auto found = local_->values.find(name.text);
        return found == local_->values.end() ? nullptr : &found->second;
    }

    bool is_different(const Node& a, const Node& b) const {
        const auto is_literal = [](const Node& n) { return n.kind == NodeKind::IntegerLit || n.kind == NodeKind::BoolLit; };
        if (is_literal(a) && is_literal(b)) return a.kind == b.kind && a.int_value != b.int_value;
        // `N` in a key is the text of a template-id.
        const auto head = [&](const Node& n) -> std::string_view {
            const std::string_view name = n.kind == NodeKind::NameRef && n.text.find('<') != std::string_view::npos
                ? last_name(n.text) : n.kind == NodeKind::TemplateId || n.kind == NodeKind::QualifiedName ? leaf_of(&n) : std::string_view{};
            return is_class_template(name) ? name : std::string_view{};
        };
        const std::string_view ha = head(a), hb = head(b);
        if (!ha.empty() && !hb.empty()) {
            const Node* const x = a.kind == NodeKind::TemplateId ? child_at(a, 1) : nullptr;
            const Node* const y = b.kind == NodeKind::TemplateId ? child_at(b, 1) : nullptr;
            return ha != hb || (x && y && are_different(*x, *y));
        }
        if (a.kind != NodeKind::BuiltinType && b.kind != NodeKind::BuiltinType) return false;
        const Node& other = a.kind == NodeKind::BuiltinType ? b : a;
        if (other.kind != NodeKind::BuiltinType) return other.kind == NodeKind::PointerType || !(ha.empty() && hb.empty());
        std::string sa, sb;
        return canonical::spell(a, sa, p_.target) && canonical::spell(b, sb, p_.target) && sa != sb;
    }

    bool is_hidden(const Node& n) const {
        return local_ && n.kind == NodeKind::NameRef && !n.is_global_qualified
            && (local_->hides.count(n.text) || (required_ && has_parameter(*required_, n.text)));
    }

    bool mentions(const Node& n) const {
        if (n.text.empty()) {
            const auto returned_by = [&](PunctuatorId op) {
                return names_->operators.count(static_cast<int>(op)) || (local_ && local_->operators.count(static_cast<int>(op))); };
            const bool conversions = names_->conversions || (local_ && local_->conversions);
            switch (n.kind) {
            case NodeKind::MemberAccess:
                if (child_at(n, 1) && n.children[1]->kind == NodeKind::NameRef && known(n.children[1]->text)) return true;
                [[fallthrough]];
            case NodeKind::BinaryOp: case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp:
                return conversions || returned_by(n.punct_id);
            case NodeKind::SubscriptExpr: return conversions || returned_by(PunctuatorId::LeftBracket);
            case NodeKind::CallExpr: return returned_by(PunctuatorId::LeftParen);
            case NodeKind::QualifiedName:
                return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
                    return c && c->kind == NodeKind::NameRef && !p_.parameters.count(c.get()) && known(c->text); });
            default: return false;
            }
        }
        if (n.kind == NodeKind::StringLit || n.kind == NodeKind::CharLit) return false;
        if (p_.parameters.count(&n)) return local_ && local_->all.count(n.text);
        if (is_hidden(n)) return local_->all.count(n.text);
        if (n.text.find('<') == std::string_view::npos) return known(n.text);
        if (contains_key(n.text)) return true;
        for (std::size_t i = 0; i < n.text.size();) {
            std::size_t end = i;
            while (end < n.text.size() && identifier_char(n.text[end])) ++end;
            if (end > i && n.text.substr(i, end - i) != head_ && known(n.text.substr(i, end - i))) return true;
            i = end + 1;
        }
        return false;
    }

    bool hot(const Node& n) const {
        if (n.kind == NodeKind::TemplateId && is_other_instance(n)) return hot(*n.children[1]);
        return mentions(n) || std::any_of(n.children.begin(), n.children.end(),
                                          [&](const NodePtr& c) { return c && !names_variable(n, *c) && hot(*c); });
    }

    // Is `t` the class itself, or an array of it?
    bool is_direct(const Node* t) const {
        t = peel_cv(t);
        if (!t || !hot(*t)) return false;
        switch (t->kind) {
        case NodeKind::NameRef:
            if (p_.parameters.count(t)) return local_ && local_->direct.count(t->text);
            return is_direct_name(t->text) || ends_with_key(t->text);
        case NodeKind::TemplateId: {
            const std::string_view head = leaf_of(t);
            return head == head_ ? !is_other_instance(*t) : !p_.class_templates.count(head) && !is_alias_of_another(head);
        }
        case NodeKind::QualifiedName: return is_direct(t->children.back().get());
        case NodeKind::ArrayType: return is_direct(child_at(*t, 0));
        case NodeKind::PointerType: case NodeKind::ReferenceType: case NodeKind::FunctionType: return false;
        default: return true;
        }
    }

    // `template <class T> using Al = H<Bx<T>>;` for a class template `H`.
    bool is_alias_of_another(std::string_view name, int depth = 0) const {
        const auto found = p_.templates.find(name);
        return depth < 16 && !p_.types.count(name) && found != p_.templates.end()
            && std::all_of(found->second.begin(), found->second.end(), [&](const Pattern& of) {
                   const Node* const d = NamedOnly::Program::declared_by(*of.decl);
                   const Node* const to = d && d->kind == NodeKind::UsingAliasDecl ? child_at(*d, 1) : nullptr;
                   const std::string_view head = to && to->kind == NodeKind::TemplateId ? leaf_of(to) : std::string_view{};
                   return !head.empty() && head != head_ && (is_class_template(head) || is_alias_of_another(head, depth + 1)); });
    }

    bool ends_with_key(std::string_view text) const {
        return text.size() >= key_.size() && text.compare(text.size() - key_.size(), key_.size(), key_) == 0;
    }

    void spread_all(Names& into, bool instances) {
        std::size_t before = 0;
        do {
            before = into.all.size() + into.direct.size() + into.operators.size();
            for (const NodePtr& r : p_.written)
                if (r) spread(*r, into, false);
            for (const auto& i : p_.registry.entries())
                if (instances && i && i.get() != &target_ && i->tree) spread(*i->tree, into, false);
        } while (before != into.all.size() + into.direct.size() + into.operators.size());
    }

    static bool is_deduced(const Node& result) { return is_auto(&result) || result.kind == NodeKind::DecltypeExpr; }

    // Adds the names that `n` declares by means of the names known so far. `inside`: of one
    // function or template, else those of namespaces and classes.
    bool spread(const Node& n, Names& into, bool inside, bool is_constexpr = false) {
        if (n.kind == NodeKind::TemplateId && is_other_instance(n)) return spread(*n.children[1], into, inside, is_constexpr);
        bool hit = mentions(n);
        const bool own_names = is_function(n) || is_destructor(n)
            || n.kind == NodeKind::FunctionType || n.kind == NodeKind::TemplateParamList;
        // What a function does is nothing of its type, if that is written; but a call may be computed.
        const bool only_type = !inside && !is_constexpr
            && (is_destructor(n) || (is_function(n) && child_at(n, 0) && !is_deduced(*n.children[0])));
        const bool computed = n.kind == NodeKind::DeclModifierList
            && (has_modifier(n, KeywordId::Constexpr) || has_modifier(n, KeywordId::Consteval));
        for (const NodePtr& c : n.children)
            if (c && !names_variable(n, *c) && !(only_type && c->kind == NodeKind::Block)
                && (own_names && !inside ? hot(*c) : spread(*c, into, inside, computed))) hit = true;
        if (!hit) return false;
        if ((n.kind == NodeKind::TypedefDecl && is_direct(child_at(n, 0)))
            || (n.kind == NodeKind::UsingAliasDecl && is_direct(child_at(n, 1)))) into.direct.insert(leaf_of(name_slot(n)));
        if (n.kind == NodeKind::StructuredBindingDecl && child_at(n, 1))
            for (const NodePtr& b : n.children[1]->children)
                if (b && b->kind == NodeKind::NameRef) into.all.insert(b->text);
        if (const Node* name = name_slot(n)) {
            while (name && name->kind == NodeKind::QualifiedName) name = name->children.back().get();
            const Node* const op = name && name->kind == NodeKind::NameRef ? child_at(*name, 0) : name;
            if (op && op->kind == NodeKind::OperatorName) {
                if (op->punct_id == PunctuatorId::Invalid) into.conversions = true;
                else if (op->punct_id != PunctuatorId::Assign) into.operators.insert(static_cast<int>(op->punct_id));
            } else if (const std::string_view text = leaf_of(name); !text.empty()) {
                into.all.insert(text);
            }
        }
        return true;
    }

    // --- The program as it is written ---

    bool any_child(const Node& n, bool constant) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            const Node* const c = n.children[i].get();
            if (!c) continue;
            // `template struct Bx<char>;`
            if (c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Template && i + 1 < n.children.size()
                && n.children[i + 1] && hot(*n.children[i + 1])) return true;
            if (needs(*c, constant)) return true;
        }
        return false;
    }

    // Is a variable named here that is a pointer or of a builtin type, so that no operator
    // function is looked for?
    bool is_scalar(const Node& e) const {
        const Node& n = *ast_helpers::peel_parens(&e);
        if (n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName) return !hot(n);
        const std::vector<const Node*>* const types = variable_types(n);
        return types && std::all_of(types->begin(), types->end(), [](const Node* t) {
                   t = peel_cv(t);
                   return t && (t->kind == NodeKind::PointerType || (t->kind == NodeKind::BuiltinType && !is_auto(t))); });
    }

    static bool is_scalar_type(const Node* t) { return t && t->kind == NodeKind::BuiltinType && !is_auto(t); }

    // `bool(X::value)`, `static_cast<bool>(X::value)`: no conversion function is looked for.
    bool is_scalar_operand(const Node& e) const {
        if (e.kind == NodeKind::ArgList) return e.children.size() == 1 && e.children[0] && is_scalar_operand(*e.children[0]);
        return names_a_variable(e) && is_scalar(e);
    }

    const std::vector<const Node*>* variable_types(const Node& n) const {
        const auto& types = is_hidden(n) ? local_->types : p_.types;
        const std::string_view name = leaf_of(&n);
        const auto found = types.find(name);
        return name.empty() || found == types.end() ? nullptr : &found->second;
    }

    // `a == b`: two pointers of one type, builtin values, or a pointer and `nullptr`. Of pointers to
    // different classes one may be a base of the other.
    bool is_plain_comparison(const Node* a, const Node* b) const {
        a = ast_helpers::peel_parens(a);
        b = ast_helpers::peel_parens(b);
        const auto is_literal = [](const Node* e) {
            return e->kind == NodeKind::NullPtrLit || e->kind == NodeKind::IntegerLit || e->kind == NodeKind::BoolLit
                || e->kind == NodeKind::SizeofExpr || e->kind == NodeKind::SizeofType || e->kind == NodeKind::SizeofPack; };
        if (!a || !b || is_literal(a) || is_literal(b)) return a && b;
        const std::vector<const Node*>* const of_a = variable_types(*a);
        const std::vector<const Node*>* const of_b = variable_types(*b);
        const auto same = [](const Node* x, const Node* y) {
            return x && y && ((peel_cv(x)->kind == NodeKind::BuiltinType && peel_cv(y)->kind == NodeKind::BuiltinType)
                              || same_text(*x, *y)); };
        return of_a && of_b && std::all_of(of_a->begin(), of_a->end(), [&](const Node* x) {
                   return std::all_of(of_b->begin(), of_b->end(), [&](const Node* y) { return same(x, y); }); });
    }

    // Does the part `n` of the program need the class? What is evaluated at run time is read in
    // the lowered code; `constant`: `n` is computed at compile time, or not evaluated at all.
    bool needs(const Node& n, bool constant) {
        if (!hot(n)) return false;
        if (!local_ && (is_function(n) || is_destructor(n))) {
            Names own;
            return with_names_of(n, own) || is_constrained(child_at(n, 0));
        }
        switch (n.kind) {
        case NodeKind::NameRef:
            return std::any_of(n.children.begin(), n.children.end(),
                               [&](const NodePtr& c) { return c && c->kind != NodeKind::OperatorName && hot(*c); });
        case NodeKind::OperatorName: case NodeKind::BuiltinType: case NodeKind::SizeofPack:
            return false;
        case NodeKind::TemplateDecl: {
            const Node* const params = child_at(n, 0);
            if (in_template_ || !params || params->children.empty()) return any_child(n, constant);
            return template_needs_as_written(n);
        }
        case NodeKind::TemplateId: {
            const std::string_view head = leaf_of(&n);
            const Node* const args = child_at(n, 1);
            if (!args || !hot(*args)) return false;
            if (head != head_ && !has_instances(head) && template_needs(head)) return true;
            return any_child(*args, true);
        }
        case NodeKind::QualifiedName:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                const Node* const c = n.children[i].get();
                if (c && ((i + 1 < n.children.size() && is_direct(c)) || needs(*c, constant))) return true;
            }
            return false;
        case NodeKind::ArrayType:
            return (child_at(n, 0) && needs(*n.children[0], constant)) || (child_at(n, 1) && needs(*n.children[1], true));
        case NodeKind::SizeofExpr: case NodeKind::SizeofType: {
            const Node* const of = peel_cv(child_at(n, 0));
            const auto* const variable = of && of->kind == NodeKind::NameRef ? variable_types(*of) : nullptr;
            if (variable) return !std::all_of(variable->begin(), variable->end(), [&](const Node* t) {
                              for (t = peel_cv(t); t && t->kind == NodeKind::ArrayType;) t = peel_cv(child_at(*t, 0));
                              return t && (t->kind == NodeKind::PointerType || (t->kind == NodeKind::BuiltinType && !is_auto(t))); });
            const bool is_type = of && (of->kind == NodeKind::PointerType || of->kind == NodeKind::TemplateId || of->kind == NodeKind::NameRef);
            return !is_type || is_direct(of) || needs(*of, true);
        }
        case NodeKind::DecltypeExpr: {
            const Node* e = child_at(n, 0);
            if (!e) return true;
            if (e->kind == NodeKind::UnaryOp && e->punct_id == PunctuatorId::Star && child_at(*e, 0)
                && e->children[0]->kind == NodeKind::NameRef) return !is_scalar(*e->children[0]);
            if (e->kind == NodeKind::CallExpr && child_at(*e, 0) && child_at(*e, 1) && e->children[1]->children.empty()) {
                e = child_at(*e, 0);
                const auto called = p_.functions.find(leaf_of(e));
                return called == p_.functions.end() || p_.types.count(leaf_of(e)) || needs(*e, true)
                    || std::any_of(called->second.begin(), called->second.end(), [](const Pattern& f) {
                           const Node* const result = child_at(*f.decl, 0);
                           return is_auto(result) || (result && result->kind == NodeKind::DecltypeExpr); });
            }
            return e->kind != NodeKind::NameRef;
        }
        case NodeKind::NoexceptExpr: case NodeKind::NoexceptSpec: case NodeKind::StaticAssertDecl:
        case NodeKind::CaseLabel: case NodeKind::Enumerator: case NodeKind::RequiresClause:
        case NodeKind::ConceptDecl: case NodeKind::ConstrainedAutoType:
            return any_child(n, true);
        case NodeKind::RequiresExpr: {
            const Node* const outer = std::exchange(required_, child_at(n, 0) ? parameters_of(*n.children[0]) : nullptr);
            const bool found = has_compound_requirement(n) || any_child(n, true);
            required_ = outer;
            return found;
        }
        case NodeKind::BitFieldDecl:
            return (child_at(n, 0) && needs(*n.children[0], constant)) || (child_at(n, 2) && needs(*n.children[2], true));
        case NodeKind::CatchClause: {
            const Node* t = child_at(n, 0) && n.children[0]->kind == NodeKind::ParamDecl ? child_at(*n.children[0], 0) : nullptr;
            t = peel_cv(t);
            if (t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType)) t = child_at(*t, 0);
            return is_direct(t) || any_child(n, constant);
        }
        case NodeKind::MemberPointerType:
            return is_direct(child_at(n, 1)) || any_child(n, constant);
        case NodeKind::ParamDecl:
            return is_constrained(child_at(n, 0)) || (constant && is_direct(child_at(n, 0))) || any_child(n, constant);
        case NodeKind::VarDecl:
            return is_constrained(child_at(n, 0)) || makes_by_deduction(child_at(n, 0)) || any_child(n, constant);
        case NodeKind::DeclModifierList: {
            const bool computed = has_modifier(n, KeywordId::Constexpr) || has_modifier(n, KeywordId::Constinit);
            const Node* const decl = n.children.empty() ? nullptr : n.children.back().get();
            if (!decl || has_modifier(n, KeywordId::Consteval)) return true;
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                if (n.children[i] && hot(*n.children[i])) return true;
            if (decl->kind != NodeKind::VarDecl || !computed) {
                const std::string_view cls = class_;
                if (has_modifier(n, KeywordId::Virtual) || has_modifier(n, KeywordId::Friend)) class_ = {};
                const bool found = needs(*decl, constant);
                class_ = cls;
                return found;
            }
            return is_constrained(child_at(*decl, 0)) || makes_by_deduction(child_at(*decl, 0)) || (child_at(*decl, 0) && needs(*decl->children[0], constant))
                || (child_at(*decl, 2) && needs(*decl->children[2], true));
        }
        case NodeKind::IfStmt:
            if (n.keyword_id == KeywordId::Constexpr) {
                for (std::size_t i = 1; i < n.children.size(); ++i)
                    if (n.children[i] && hot(*n.children[i])) return true;
                return child_at(n, 0) && needs(*n.children[0], true);
            }
            return any_child(n, constant);
        case NodeKind::CallExpr: {
            const Node* const callee = child_at(n, 0);
            if (callee && callee->kind == NodeKind::NameRef && callee->text.substr(0, 2) == "__" && !known(callee->text))
                return !asks_no_members(callee->text) || any_child(n, true);
            if (is_scalar_type(callee) && child_at(n, 1) && is_scalar_operand(*n.children[1])) return any_child(n, constant);
            return constant || makes_by_deduction(callee) || any_child(n, constant);
        }
        case NodeKind::MemberAccess: {
            const Node* const object = child_at(n, 0);
            const Node* const member = child_at(n, 1);
            if (constant || !object || !member) return true;
            if (hot(*object) && !is_of_another_class(*object, n.punct_id)
                && (has_bases_ || member->kind != NodeKind::NameRef || member->is_destructor_name
                    || members_.count(member->text))) return true;
            return any_child(n, constant);
        }
        case NodeKind::BinaryOp:
            if (constant)
                switch (n.punct_id) {
                case PunctuatorId::Equal: case PunctuatorId::NotEqual: case PunctuatorId::Less:
                case PunctuatorId::Greater: case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
                    if (!is_plain_comparison(child_at(n, 0), child_at(n, 1))) return true;
                    [[fallthrough]];
                case PunctuatorId::LogicalAnd: case PunctuatorId::LogicalOr:
                    for (const NodePtr& c : n.children)
                        if (!c || needs(*c, true) || (hot(*c) && names_a_variable(*c) && !is_scalar(*c))) return true;
                    return false;
                default:
                    return true;
                }
            return any_child(n, constant);
        case NodeKind::UnaryOp:
            if (constant && (n.punct_id != PunctuatorId::LogicalNot || !child_at(n, 0)
                             || (names_a_variable(*n.children[0]) && !is_scalar(*n.children[0])))) return true;
            return any_child(n, constant);
        case NodeKind::CommaExpr:
            // Of an operand of class type the operator is looked for, too.
            for (const NodePtr& c : n.children)
                if (c && hot(*c) && !(names_a_variable(*c) && is_scalar(*c))) return true;
            return false;
        case NodeKind::NamedCast: case NodeKind::CastExpr: {
            const Node* const to = child_at(n, 0);
            if (is_scalar_type(to) && child_at(n, 1) && is_scalar_operand(*n.children[1])) return any_child(n, constant);
            return constant || n.keyword_id == KeywordId::DynamicCast || !to
                || (!in_template_ && casts_to_it(n)) || any_child(n, constant);
        }
        case NodeKind::ThrowExpr: case NodeKind::PostfixUnaryOp: case NodeKind::SubscriptExpr: case NodeKind::NewExpr:
        case NodeKind::DeleteExpr: case NodeKind::LambdaExpr: case NodeKind::InitList: case NodeKind::DesignatedInit:
            return constant || any_child(n, constant);
        case NodeKind::ClassDecl: {
            const std::string_view outer = class_;
            class_ = has_base(n) ? std::string_view{} : leaf_of(child_at(n, 0));
            const bool found = overrides_with_it(n) || any_child(n, constant);
            class_ = outer;
            return found;
        }
        case NodeKind::TemplateNonTypeParam:
            return is_constrained(child_at(n, 0)) || any_child(n, constant);
        case NodeKind::FuncDecl: case NodeKind::FuncDef:
            for (const NodePtr& c : n.children)
                if (c && (c->kind != NodeKind::Block || !is_unused_member(n)) && needs(*c, constant)) return true;
            return is_constrained(child_at(n, 0));
        case NodeKind::Root: case NodeKind::NamespaceDecl: case NodeKind::NamespaceBody:
        case NodeKind::ClassBody: case NodeKind::BaseSpec: case NodeKind::BaseSpecList: case NodeKind::CtorDecl: case NodeKind::CtorDef: case NodeKind::DtorDecl:
        case NodeKind::DtorDef: case NodeKind::OutOfLineDtorDef: case NodeKind::MemInitList: case NodeKind::MemInit:
        case NodeKind::ParamList: case NodeKind::Block: case NodeKind::TypedefDecl: case NodeKind::UsingAliasDecl:
        case NodeKind::UsingDecl: case NodeKind::FieldDecl: case NodeKind::StructuredBindingDecl: case NodeKind::EnumDecl:
        case NodeKind::TemplateParamList: case NodeKind::TemplateTypeParam:
        case NodeKind::PointerType: case NodeKind::ReferenceType: case NodeKind::QualifiedType: case NodeKind::FunctionType:
        case NodeKind::ArgList: case NodeKind::TemplateArgList: case NodeKind::ParenExpr: case NodeKind::ParenGroup:
        case NodeKind::PackExpansion: case NodeKind::BracketGroup: case NodeKind::TernaryExpr: case NodeKind::CaptureList:
        case NodeKind::Capture: case NodeKind::WhileStmt: case NodeKind::ForStmt: case NodeKind::RangeForStmt:
        case NodeKind::DoStmt: case NodeKind::SwitchStmt: case NodeKind::LabelStmt: case NodeKind::ReturnStmt:
        case NodeKind::ExprStmt: case NodeKind::TryStmt:
            return any_child(n, constant);
        default:
            return true;
        }
    }

    // `K auto* p`, `template <K T>`: the concept is asked about the type.
    bool is_constrained(const Node* t) {
        while (t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType
                     || t->kind == NodeKind::QualifiedType || t->kind == NodeKind::PackExpansion)) t = child_at(*t, 0);
        const bool is_auto = t && t->kind == NodeKind::ConstrainedAutoType;
        const std::string_view name = leaf_of(is_auto ? child_at(*t, 0) : t);
        return p_.concepts.count(name) ? template_needs(name) : is_auto;
    }

    static bool has_base(const Node& cls) {
        return std::any_of(cls.children.begin(), cls.children.end(), [](const NodePtr& c) {
            return c && (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList); });
    }

    // A member function of a class template of which no instance has a body: nothing calls it.
    // (`class_` is empty for a virtual function, and where one may be; a friend is no member.)
    bool is_unused_member(const Node& f) const {
        const std::string_view name = leaf_of(name_slot(f));
        return in_template_ && !class_.empty() && !name.empty() && name_slot(f)->kind == NodeKind::NameRef
            && !p_.members_with_a_body.count(std::string(class_) + "::" + std::string(name));
    }

    // A function that overrides one with another result: is that one a base of it?
    bool overrides_with_it(const Node& cls) const {
        const bool derived = has_base(cls);
        for (const NodePtr& body : cls.children)
            if (derived && body && body->kind == NodeKind::ClassBody)
                for (const NodePtr& m : body->children) {
                    const Node* const f = m && m->kind == NodeKind::DeclModifierList && !m->children.empty()
                        ? m->children.back().get() : m.get();
                    if (!f || (f->kind != NodeKind::FuncDecl && f->kind != NodeKind::FuncDef) || !child_at(*f, 0)
                        || !hot(*f->children[0])) continue;
                    const auto others = p_.functions.find(leaf_of(name_slot(*f)));
                    if (others == p_.functions.end()
                        || std::any_of(others->second.begin(), others->second.end(), [&](const Pattern& o) {
                               return !child_at(*o.decl, 0) || !same_text(*o.decl->children[0], *f->children[0]); })) return true;
                }
        return false;
    }

    static bool same_text(const Node& a, const Node& b) {
        return a.kind == b.kind && a.text == b.text && a.keyword_id == b.keyword_id && a.punct_id == b.punct_id
            && a.type_modifiers == b.type_modifiers && a.children.size() == b.children.size()
            && std::equal(a.children.begin(), a.children.end(), b.children.begin(), [](const NodePtr& x, const NodePtr& y) {
                   return (!x && !y) || (x && y && same_text(*x, *y)); });
    }

    // `static_cast<C&&>(r)`: the lowered code has the address of `r` alone. In a template, what a
    // parameter stands for is read in the instance.
    bool casts_to_it(const Node& n) const {
        const Node* const to = n.kind == NodeKind::NamedCast || n.kind == NodeKind::CastExpr ? child_at(n, 0) : nullptr;
        return to && to->kind == NodeKind::ReferenceType && is_direct(child_at(*to, 0));
    }

    bool has_cast_to_it(const Node& n) const {
        return casts_to_it(n) || std::any_of(n.children.begin(), n.children.end(),
                                             [&](const NodePtr& c) { return c && has_cast_to_it(*c); });
    }

    // `a.v` with `A a;`, `b->v` with `A* b;`
    bool is_of_another_class(const Node& object, PunctuatorId op) const {
        const auto* const types = object.kind == NodeKind::NameRef ? variable_types(object) : nullptr;
        return types && std::all_of(types->begin(), types->end(), [&](const Node* t) {
            t = peel_cv(t);
            if (op == PunctuatorId::Arrow) t = t && t->kind == NodeKind::PointerType ? peel_cv(child_at(*t, 0)) : nullptr;
            return t && (t->kind == NodeKind::NameRef || (t->kind == NodeKind::TemplateId && p_.class_templates.count(leaf_of(t))))
                && !is_direct(t) && !p_.parameters.count(t); });
    }

    static bool names_a_variable(const Node& e) {
        const Node& n = *ast_helpers::peel_parens(&e);
        return n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName;
    }

    // `{ e } -> K<int>;` asks `K` about the type of `e`.
    static bool has_compound_requirement(const Node& n) {
        return (n.kind == NodeKind::TokenPunct && n.punct_id == PunctuatorId::Arrow)
            || std::any_of(n.children.begin(), n.children.end(),
                           [](const NodePtr& c) { return c && has_compound_requirement(*c); });
    }

    // `H h{q};` for a class template `H`: its constructors are asked about the type of `q`.
    bool makes_by_deduction(const Node* t) const {
        t = peel_cv(t);
        while (t && t->kind == NodeKind::QualifiedName) t = t->children.back().get();
        return t && t->kind == NodeKind::NameRef && p_.class_templates.count(t->text);
    }

    // --- Templates ---

    // What a template names without a parameter, `template <class T> void f() { C c; }`, is not
    // looked into. `Bx<T>` is the class in some instance, and so may `Tr<T>::type` be, if some
    // class that is written has it for its `type`.
    bool template_needs_as_written(const Node& n) {
        const Names* const outer = std::exchange(names_, &written_);
        std::unordered_set<std::string_view> own;
        declared_in(n, own);
        const Node* const of = NamedOnly::Program::declared_by(n);
        const bool found = hot(n) && (names_it_without_a_parameter(n, own)
                                      || (!(of && is_own_template(*of))
                                          && (of && of->kind == NodeKind::ClassDecl ? instances_need(n, *of)
                                              : of && (of->kind == NodeKind::VarDecl || of->kind == NodeKind::UsingAliasDecl) ? uses_need(n, *of)
                                              : with_parameters({}, n))));
        names_ = outer;
        return found;
    }

    // A class template, `of` with the head `n`, needs what its instances do.
    bool instances_need(const Node& n, const Node& of) {
        for (const auto& i : p_.registry.entries()) {
            if (!i || !i->tree || i->tree->kind != NodeKind::ClassDecl || i.get() == &target_ || !is_same_place(of, *i->tree)) continue;
            const Node* const args = i->synth_args_tree.get();
            if (!args) {
                if (with_parameters({}, n)) return true;
            } else if (with_parameters({&n}, n, nullptr, args, partial_arguments(of))) {
                if (!p_.holds(*i->tree)) return true;
                asked_.clear();
                asked_deduced_.clear();
            }
        }
        return false;
    }

    // A variable or alias template is not registered for each use.
    bool uses_need(const Node& n, const Node& of) {
        const Node* const name = name_slot(of);
        if (!name || name->kind != NodeKind::NameRef) return with_parameters({}, n);
        const auto uses = p_.ids.find(name->text);
        if (uses == p_.ids.end()) return false;
        return std::any_of(uses->second.begin(), uses->second.end(), [&](const Node* use) {
            const Node* const args = child_at(*use, 1);
            return args ? with_parameters({&n}, n, nullptr, args) : with_parameters({}, n); });
    }

    bool names_a_parameter(const Node& n) const {
        return p_.parameters.count(&n)
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_a_parameter(*c); });
    }

    // Is the argument `a` the class? It may be written with a parameter of the template around:
    // `T` is anything, `H<T>` an `H`.
    bool may_be_direct(const Node& a) const {
        const Node* const t = peel_cv(&a);
        return is_direct(t) || (t && names_a_parameter(*t) && !(t->kind == NodeKind::TemplateId && is_class_template(leaf_of(t))));
    }

    static const Node* partial_arguments(const Node& decl) {
        const Node* const name = name_slot(decl);
        return decl.kind == NodeKind::ClassDecl && name && name->kind == NodeKind::TemplateId ? child_at(*name, 1) : nullptr;
    }

    // `Bx`, or a member of it, `Bx<T>::f`.
    bool is_own_template(const Node& decl) const {
        const Node* const name = name_slot(decl);
        if (!name || name->kind != NodeKind::QualifiedName) return leaf_of(name) == head_;
        return std::any_of(name->children.begin(), name->children.end(),
                           [&](const NodePtr& c) { return c && leaf_of(c.get()) == head_; });
    }

    void declared_in(const Node& n, std::unordered_set<std::string_view>& own) const {
        const std::string_view name = leaf_of(name_slot(n));
        if (!name.empty()) own.insert(name);
        for (const NodePtr& c : n.children)
            if (c) declared_in(*c, own);
    }

    bool names_it_without_a_parameter(const Node& n, const std::unordered_set<std::string_view>& own) const {
        if (n.kind == NodeKind::TemplateId && child_at(n, 1)) {
            const Node& args = *n.children[1];
            if (leaf_of(&n) == head_ && !is_other_instance(n)) return !names_one_of(args, own);
            if (leaf_of(&n) == head_) return names_it_without_a_parameter(args, own);
            if (names_one_of(args, own)) return names_it_without_a_parameter(args, own);
        }
        // `Tr<T>::pointer` is what the instance says.
        if (n.kind == NodeKind::QualifiedName)
            for (const NodePtr& c : n.children) {
                if (c && names_it_without_a_parameter(*c, own)) return true;
                if (c && names_one_of(*c, own)) return false;
            }
        // The name of a member is that of its object's.
        if (n.kind == NodeKind::MemberAccess && child_at(n, 0) && child_at(n, 1) && n.children[1]->kind == NodeKind::NameRef)
            return names_it_without_a_parameter(*n.children[0], own);
        if (n.kind == NodeKind::NameRef && n.text != head_ && !own.count(n.text) && mentions(n)) return true;
        return std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && names_it_without_a_parameter(*c, own); });
    }

    static bool names_one_of(const Node& n, const std::unordered_set<std::string_view>& own) {
        return (n.kind == NodeKind::NameRef && own.count(n.text))
            || std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && names_one_of(*c, own); });
    }

    // Is the class `i` one of a template with the class, or one derived from it, for an argument?
    bool is_made_of_it(const Instance& i) const {
        return i.tree && i.tree->kind == NodeKind::ClassDecl && i.synth_args_tree && is_class_template(last_name(i.name))
            && hot(*i.synth_args_tree);
    }

    // Is there such a class of the class template `name`? Then what it needs is read for each
    // of these (`anything`).
    bool has_instances(std::string_view name) {
        if (!is_class_template(name)) return false;
        const Names* const outer = std::exchange(names_, &everywhere_);
        const Names* const local = std::exchange(local_, nullptr);
        const bool found = std::any_of(p_.registry.entries().begin(), p_.registry.entries().end(), [&](const auto& i) {
            if (!i || !i->tree || i->tree->kind != NodeKind::ClassDecl) return false;
            if (last_name(i->name) == name && is_made_of_it(*i)) return true;
            const std::vector<std::string_view> ids = template_ids_of(i->name);
            return std::any_of(ids.begin(), ids.end(), [&](std::string_view id) {
                return id.substr(0, id.find('<')) == name && contains_key(id); }); });
        names_ = outer;
        local_ = local;
        return found;
    }

    // A type that is compared with an argument as it is written: nothing of it is looked up.
    bool is_plain_pattern(const Node& n) const {
        switch (n.kind) {
        case NodeKind::NameRef: case NodeKind::BuiltinType: case NodeKind::IntegerLit: case NodeKind::BoolLit: return true;
        case NodeKind::TemplateId:
            return child_at(n, 1) && is_class_template(leaf_of(&n)) && is_plain_pattern(*n.children[1]);
        case NodeKind::PointerType: case NodeKind::ReferenceType: case NodeKind::QualifiedType: case NodeKind::ArrayType:
        case NodeKind::FunctionType: case NodeKind::ParamList: case NodeKind::ParamDecl: case NodeKind::PackExpansion:
        case NodeKind::TemplateArgList:
            return std::all_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return !c || is_plain_pattern(*c); });
        default: return false;
        }
    }

    // Is the class template `of`, one of those of a name, chosen or not by the look of the arguments?
    bool is_plain_choice(const Pattern& of) const {
        const Node& decl = *NamedOnly::Program::declared_by(*of.decl);
        const Node* const name = name_slot(decl);
        if (decl.kind != NodeKind::ClassDecl || !name) return false;
        for (const Node* const head : of.heads) {
            const Node* const params = child_at(*head, 0);
            if (!params) return false;
            for (const NodePtr& c : head->children)
                if (c && c->kind == NodeKind::RequiresClause) return false;
            for (const NodePtr& p : params->children)
                if (!p || (p->kind == NodeKind::TemplateNonTypeParam && p_.concepts.count(leaf_of(child_at(*p, 0))))) return false;
        }
        return name->kind == NodeKind::NameRef
            || (name->kind == NodeKind::TemplateId && child_at(*name, 1) && is_plain_pattern(*name->children[1]));
    }

    bool instance_needs(const Instance& i) {
        for (const std::string_view id : template_ids_of(i.name)) {
            const bool is_last = id.data() + id.size() == i.name.data() + i.name.size();
            if ((!contains_key(id) && !(is_last && is_made_of_it(i))) || id == key_) continue;
            const std::string_view name = id.substr(0, id.find('<'));
            const auto found = p_.templates.find(name);
            const bool is_lambda = i.name.find("__lambda_") != std::string::npos;
            const Pattern* own = nullptr;
            bool alone = is_last && !is_lambda && i.tree && found != p_.templates.end();
            for (std::size_t k = 0; alone && k < found->second.size(); ++k) {
                const Node& decl = *NamedOnly::Program::declared_by(*found->second[k].decl);
                if (is_same_place(decl, *i.tree)) own = &found->second[k];
                // The other functions of the name are those of a call; of a class some members may
                // be defined outside.
                else if (!is_function(*i.tree) && !is_plain_choice(found->second[k])) alone = false;
            }
            if (alone && own ? pattern_needs(*own, false, i.synth_args_tree.get())
                             : template_needs(is_lambda ? std::string_view("__lambda_") : name)) return true;
        }
        return false;
    }

    static bool is_same_place(const Node& a, const Node& b) {
        return a.start_loc.offset == b.start_loc.offset && a.start_loc.line == b.start_loc.line
            && a.start_loc.column == b.start_loc.column;
    }

    // Some template of this name got the class, or a type made of it, for a parameter. `deduced`:
    // from the arguments of a call.
    bool template_needs(std::string_view name, bool deduced = false) {
        if (asked_.count(name) || !(deduced ? asked_deduced_ : asked_).insert(name).second) return false;
        const Names* const outer = std::exchange(names_, &everywhere_);
        const bool found = some_template_needs(name, deduced);
        names_ = outer;
        return found;
    }

    bool some_template_needs(std::string_view name, bool deduced) {
        if (name == "__lambda_") {
            for (const Node* l : p_.lambdas)
                if (with_parameters({l}, *l)) return true;
            return false;
        }
        const auto found = p_.templates.find(name);
        if (found == p_.templates.end()) return true;
        for (const Pattern& of : found->second)
            if (pattern_needs(of, deduced, nullptr)) return true;
        return false;
    }

    static void variables(const Node& n, Names& into) {
        NamedOnly::Program::variables(n, into.types);
        for (const NodePtr& c : n.children)
            if (c) variables(*c, into);
    }

    // Does `T` stand in `n` only as an argument of the class, `Bx<T>* p`?
    bool is_its_argument(std::string_view name, const Node& n, bool& found) const {
        if (n.kind == NodeKind::TemplateId && leaf_of(&n) == head_) {
            found = found || names_one_of(n, {name});
            return true;
        }
        return !(n.kind == NodeKind::NameRef && n.text == name)
            && std::all_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return !c || is_its_argument(name, *c, found); });
    }

    bool pattern_needs(const Pattern& of, bool deduced, const Node* args) {
        const Node& decl = *NamedOnly::Program::declared_by(*of.decl);
        const Node* const pattern = partial_arguments(decl);
        const Node* const from = pattern ? pattern : deduced ? parameters_of(decl) : nullptr;
        return with_parameters(of.heads.empty() ? std::vector<const Node*>{of.decl} : of.heads, *of.decl, from, args, pattern);
    }

    // `[](auto p) { }`, `void f(auto p)`: a template without a head.
    static bool is_generic(const Node& n) { return n.kind == NodeKind::LambdaExpr || is_function(n); }

    // What the parameter `name`, the `i`th of `list`, stands for in the instance with the arguments
    // `args`; `pattern`: those of a partial specialization. False when that is not known.
    bool arguments_of(std::string_view name, std::size_t i, const Node& list, const Node* pattern, const Node& args,
                      std::vector<const Node*>& found, bool& whole) const {
        const auto rest = [&](std::size_t from) {
            for (std::size_t k = from; k < args.children.size(); ++k) found.push_back(child_at(args, k));
            return true;
        };
        whole = true;
        if (!pattern) {
            for (std::size_t k = 0; k <= i; ++k)
                if (!list.children[k] || (list.children[k]->is_pack && k + 1 != list.children.size())) return false;
            if (list.children[i]->is_pack) return rest(i);
            if (i >= args.children.size()) return false;
            found.push_back(child_at(args, i));
            return true;
        }
        bool known = false;
        for (std::size_t k = 0; k < pattern->children.size(); ++k) {
            const Node* const of = child_at(*pattern, k);
            if (!of) return false;
            const bool names = names_one_of(*of, {name});
            if (of->kind == NodeKind::PackExpansion) {
                if (k + 1 != pattern->children.size()) return false;
                if (!names) break;
                known = rest(k);
            } else if (k >= args.children.size()) {
                return false;
            } else if (names) {
                found.push_back(child_at(args, k));
                known = true;
            }
            const Node* const only = names && of->kind == NodeKind::PackExpansion ? child_at(*of, 0) : of;
            if (names && (!only || only->kind != NodeKind::NameRef)) whole = false;   // `S<T*>`
        }
        return known;
    }

    // `heads`: whose parameters may be the class. `from`: what they are deduced from, the
    // parameters of a function or the arguments of a partial specialization. `args`: those of the
    // instance, if it is known.
    bool with_parameters(const std::vector<const Node*>& heads, const Node& decl,
                         const Node* from = nullptr, const Node* args = nullptr, const Node* pattern = nullptr) {
        Names local;
        for (const Node* h : heads)
            for (const NodePtr& list : h->children) {
                if (!list || (list->kind != NodeKind::TemplateParamList && (list->kind != NodeKind::ParamList || !is_generic(*h)))) continue;
                for (std::size_t i = 0; i < list->children.size(); ++i) {
                    const Node* const param = list->children[i].get();
                    if (!param) continue;
                    const std::string_view name = leaf_of(name_slot(*param));
                    std::vector<const Node*> given;
                    bool whole = false;
                    const bool known_args = args && h == heads.back() && list->kind == NodeKind::TemplateParamList
                        && arguments_of(name, i, *list, pattern, *args, given, whole)
                        && std::none_of(given.begin(), given.end(), [](const Node* a) { return !a; });
                    if (known_args && whole && !name.empty()) local.values[name] = given;
                    if (known_args && std::none_of(given.begin(), given.end(), [&](const Node* a) { return hot(*a) || names_a_parameter(*a); })) continue;
                    bool found = false;
                    if (name.empty() || (from && is_its_argument(name, *from, found) && found)) continue;
                    local.all.insert(name);
                    if (list->kind == NodeKind::TemplateParamList
                        && (!known_args || !whole || std::any_of(given.begin(), given.end(), [&](const Node* a) { return may_be_direct(*a); })))
                        local.direct.insert(name);
                }
            }
        const bool outer = std::exchange(in_template_, true);
        const bool found = with_names_of(decl, local);
        in_template_ = outer;
        return found;
    }

    // The parameters of `f`, and the variables of its outermost block that are not named before.
    static void hide(const Node& f, std::unordered_set<std::string_view>& hides) {
        if (const Node* const params = parameters_of(f))
            for (const NodePtr& param : params->children)
                if (param) hides.insert(leaf_of(name_slot(*param)));
        std::unordered_set<std::string_view> before;
        for (const NodePtr& body : f.children)
            if (body && body->kind == NodeKind::Block)
                for (const NodePtr& c : body->children) {
                    const Node* const decl = c && c->kind == NodeKind::DeclModifierList && !c->children.empty() ? c->children.back().get() : c.get();
                    if (decl && decl->kind == NodeKind::VarDecl && !before.count(leaf_of(name_slot(*decl)))) hides.insert(leaf_of(name_slot(*decl)));
                    if (c) names_in(*c, before);
                }
    }

    static void names_in(const Node& n, std::unordered_set<std::string_view>& into) {
        if (n.kind == NodeKind::NameRef) into.insert(n.text);
        for (const NodePtr& c : n.children)
            if (c) names_in(*c, into);
    }

    // The parts of `n`, with the names that are declared in it.
    bool with_names_of(const Node& n, Names& local) {
        const Names* const outer = std::exchange(local_, &local);
        const Node* const required = std::exchange(required_, nullptr);
        variables(n, local);
        if (const Node* const f = NamedOnly::Program::declared_by(n); f && (is_function(*f) || is_destructor(*f))) hide(*f, local.hides);
        std::size_t before = 0;
        do {
            before = local.all.size() + local.direct.size() + local.operators.size();
            spread(n, local, true);
        } while (before != local.all.size() + local.direct.size() + local.operators.size());
        const bool found = any_child(n, false);
        local_ = outer;
        required_ = required;
        return found;
    }

    // --- The lowered code ---

    bool is_class(TypePtr t) const {
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        return t && t->kind == TypeKind::Struct && t->class_def && t->class_def->ast_back
            && inside_.count(t->class_def->ast_back);
    }

    static bool is_indirect(TypePtr t) { return t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::Reference); }

    bool points_to_class(TypePtr t) const {
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t && t->kind == TypeKind::Pointer && is_class(t->pointee);
    }

    static bool is_object(TypePtr t) {
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t && t->kind == TypeKind::Struct;
    }

    bool is_pointer_to_class(TypePtr t) const {
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t && t->kind == TypeKind::Pointer && leads_to_class(t);
    }

    bool refers_to_class(TypePtr t) const { return t && t->kind == TypeKind::Reference && is_class(t->pointee); }

    bool made_of_class(TypePtr t, int depth = 0) const {
        if (!t || depth > 16) return t != nullptr;
        if (is_class(t) || (t->member_of && (is_class_def(t->member_of) || contains_key(t->member_of->name)
                                             || made_of_class(t->member_type, depth + 1)))) return true;
        switch (t->kind) {
        case TypeKind::Pointer: case TypeKind::Reference: return made_of_class(t->pointee, depth + 1);
        case TypeKind::Array: return made_of_class(t->array.elem, depth + 1);
        case TypeKind::Struct: return t->class_def && contains_key(t->class_def->name);
        case TypeKind::Function:
            return made_of_class(t->return_type, depth + 1)
                || std::any_of(t->param_types.begin(), t->param_types.end(),
                               [&](TypePtr a) { return made_of_class(a, depth + 1); });
        default: return false;
        }
    }

    bool leads_to_class(TypePtr t) const {
        while (is_indirect(t)) t = t->pointee;
        return is_class(t);
    }

    // A pointer to the class where one to another class is wanted, or the other way round: is the
    // one a base of the other? A pointer from an object is a conversion that is not understood.
    bool relates(TypePtr a, TypePtr b) const {
        if ((is_object(a) && is_pointer_to_class(b)) || (is_object(b) && is_pointer_to_class(a))) return true;
        while (is_indirect(a) && is_indirect(b)) {
            a = a->pointee;
            b = b->pointee;
        }
        return a && b && a != b && a->kind == TypeKind::Struct && b->kind == TypeKind::Struct
            && (is_class(a) || is_class(b));
    }

    bool calls_by_value(TypePtr f) const {
        while (is_indirect(f)) f = f->pointee;
        return f && f->kind == TypeKind::Function
            && (is_class(f->return_type) || std::any_of(f->param_types.begin(), f->param_types.end(),
                                                        [&](TypePtr a) { return is_class(a); }));
    }

    static bool is_variable(const Node& callee) {
        return callee.resolved_decl && callee.resolved_decl->kind == DeclKind::Variable;
    }

    // The other functions that `call` could have meant were asked about the argument `i`.
    bool candidates_need(const IrNode& call, std::size_t i) {
        const bool makes = call.kind == IrKind::Construct || call.kind == IrKind::New || call.callee->is_constructor;
        const std::string_view name = last_name(!makes ? call.callee->name : call.callee->owning_class
                                                ? call.callee->owning_class->name : std::string_view{});
        if (call.callee->owning_class && call.callee->owning_class->name.find("__lambda_") != std::string_view::npos) return false;
        if (makes && p_.inherits_constructors.count(name)) return true;
        const auto found = p_.functions.find(name.size() > 8 && name.substr(0, 8) == "operator" && !identifier_char(name[8])
                                                 ? std::string_view{} : name);   // all operators together
        if (name.empty() || found == p_.functions.end()) return true;
        for (const Pattern& f : found->second) {
            const Node* const params = parameters_of(*f.decl);
            if (!params) return true;
            // Of the function that is called, `relates` has seen the types.
            if (call.callee->ast_back && is_same_place(*f.decl, *call.callee->ast_back)) continue;
            if (i >= params->children.size()) continue;
            const Node* const param = params->children[i].get();
            if (!param || param->kind == NodeKind::VariadicEllipsis) continue;
            const Node* t = child_at(*param, 0);
            while (t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType
                         || t->kind == NodeKind::PackExpansion)) t = child_at(*t, 0);
            if (!t) return true;
            if (t->kind == NodeKind::BuiltinType) continue;
            const std::string_view base = leaf_of(t);
            if (t->kind == NodeKind::NameRef && std::any_of(f.heads.begin(), f.heads.end(),
                                                            [&](const Node* h) { return has_parameter(*h, base); })) continue;
            if (makes && base == name) continue;
            if (t->kind == NodeKind::TemplateId ? base == head_ && (!names_a_parameter(f, *t) || fits_any(f, *t)) : is_direct(t)) continue;
            return true;
        }
        return p_.templates.count(name) && !makes && template_needs(name, true);
    }

    static bool has_parameter(const Node& head, std::string_view name) {
        const Node* const list = head.kind == NodeKind::ParamList ? &head : child_at(head, 0);
        return list && std::any_of(list->children.begin(), list->children.end(), [&](const NodePtr& c) {
            return c && leaf_of(name_slot(*c)) == name; });
    }

    // `Bx<T>`, `Bx<T, U>` with parameters of the function: the class itself is one of these.
    static bool fits_any(const Pattern& f, const Node& t) {
        const Node* const args = child_at(t, 1);
        if (!args || f.heads.empty() || NamedOnly::Program::declared_by(*f.heads.back()) != f.decl) return false;
        std::unordered_set<std::string_view> seen;
        return std::all_of(args->children.begin(), args->children.end(), [&](const NodePtr& a) {
            return a && a->kind == NodeKind::NameRef && has_parameter(*f.heads.back(), a->text) && seen.insert(a->text).second; });
    }

    static bool names_a_parameter(const Pattern& f, const Node& t) {
        if (t.kind == NodeKind::NameRef)
            return std::any_of(f.heads.begin(), f.heads.end(), [&](const Node* h) { return has_parameter(*h, t.text); });
        return std::any_of(t.children.begin(), t.children.end(),
                           [&](const NodePtr& c) { return c && names_a_parameter(f, *c); });
    }

    // An operator whose function may be no member of its operand's class: `=`, `[]`, `()` and `->` are.
    static bool is_operator(const Node* n) {
        return !n || n->kind == NodeKind::UnaryOp || n->kind == NodeKind::PostfixUnaryOp || n->kind == NodeKind::CommaExpr
            || (n->kind == NodeKind::BinaryOp && n->punct_id != PunctuatorId::Assign);
    }

    // `&h`, `h + 1` with a conversion: operator functions are looked for in the classes of an
    // operand, the arguments of a template too.
    bool operand_needs(const IrNode& n) const {
        if (!is_operator(n.ast_back)) return false;
        for (const IrNodePtr& c : n.children) {
            const IrNode* e = c.get();
            while (e && (e->kind == IrKind::Convert || e->kind == IrKind::LValueToRValue) && !e->children.empty()) e = e->children[0].get();
            TypePtr t = e ? e->type : nullptr;
            if (t && t->kind == TypeKind::Reference) t = t->pointee;
            if (t && t->kind == TypeKind::Struct && made_of_class(t)) return true;
            if (e && e->kind == IrKind::Call && e->callee && !e->callee->params.empty() && e->callee->params[0]->name == "this"
                && e->callee->name.substr(0, 9) == "operator " && made_of_class(e->callee->params[0]->type)) return true;
        }
        return false;
    }

    bool call_needs(const IrNode& n) {
        const Function* const f = n.callee;
        if (f && f->owning_class && f->owning_class->ast_back && inside_.count(f->owning_class->ast_back)) return true;
        if (f && (is_class(f->return_type) || std::any_of(f->params.begin(), f->params.end(),
                                                          [&](const auto& v) { return is_class(v->type); }))) return true;
        // The object is an argument of a call, and is none of `Construct`.
        const bool calls = n.kind == IrKind::Call || n.kind == IrKind::VirtualCall;
        const std::size_t object = f && !f->params.empty() && f->params[0]->name == "this" ? 1 : 0;
        const std::size_t skip = calls ? object : 0;
        if (calls && f && object && is_operator(n.ast_back) && made_of_class(f->params[0]->type)) return true;
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            const TypePtr t = n.children[i] ? n.children[i]->type : nullptr;
            for (std::size_t p = calls ? 0 : object; f && p < f->params.size(); ++p)
                if ((n.kind == IrKind::New || p == (calls ? i : i + object)) && relates(t, f->params[p]->type)) return true;
            if (i < skip || !made_of_class(t)) continue;
            if (calls) {
                // [basic.lookup.argdep]: the classes of the arguments are completed, but only for
                // a name that ordinary lookup finds to be a function outside of a class.
                const Node* const at = n.ast_back;
                if (!f || f->is_destructor || f->is_constructor) {
                    if (!f && (!at || at->kind != NodeKind::CallExpr)) return true;
                } else if (!at || !child_at(*at, 0) || is_operator(at)) {
                    return true;
                } else if (at->kind == NodeKind::CallExpr) {
                    const Node& callee = *at->children[0];
                    if ((callee.kind == NodeKind::NameRef || callee.kind == NodeKind::TemplateId) && !f->owning_class
                        && !callee.is_global_qualified && !callee.is_adl_suppressed && !is_variable(callee)) return true;
                }
            }
            if (f && !f->is_destructor && leads_to_class(t) && candidates_need(n, i - skip)) return true;
        }
        return false;
    }

    bool needs(const IrNode* n) {
        if (!n) return false;
        if (is_class(n->type)) return true;
        const auto child = [&](std::size_t i) { return i < n->children.size() ? n->children[i].get() : nullptr; };
        const auto type_of = [&](std::size_t i) { return child(i) ? child(i)->type : nullptr; };
        switch (n->kind) {
        case IrKind::Placeholder:
            if (code_names_it_) return true;
            break;
        case IrKind::FuncAddr:
            if (calls_by_value(n->type) || !n->callee || is_class(n->callee->return_type)) return true;
            break;
        case IrKind::Call: case IrKind::VirtualCall:
            if (call_needs(*n)) return true;
            break;
        case IrKind::Construct:
            if (is_class_def(n->class_ref)) return true;
            if (n->callee) {
                if (call_needs(*n)) return true;
            } else if (n->class_ref) {
                for (std::size_t i = 0; i < n->children.size() && i < n->class_ref->fields.size(); ++i)
                    if (relates(type_of(i), n->class_ref->fields[i].type)) return true;
            }
            break;
        case IrKind::New:
            if (is_indirect(n->type) && is_class(n->type->pointee)) return true;
            if (n->callee && call_needs(*n)) return true;
            break;
        case IrKind::Delete:
            if (points_to_class(type_of(0))) return true;
            break;
        case IrKind::Throw:
            if (is_class(type_of(0)) || refers_to_class(type_of(0)) || points_to_class(type_of(0))) return true;
            break;
        case IrKind::DynCast: case IrKind::TypeId:
        case IrKind::MemberOffsetConst:
            if (made_of_class(n->type) || made_of_class(type_of(0)) || made_of_class(type_of(1))) return true;
            break;
        case IrKind::Convert:
            if (relates(type_of(0), n->type)
                && !(n->ast_back && n->ast_back->kind == NodeKind::NamedCast
                     && n->ast_back->keyword_id == KeywordId::ReinterpretCast)) return true;
            break;
        case IrKind::BinaryOp:
            if (operand_needs(*n)) return true;
            if ((n->bin_op == BinOp::Add || n->bin_op == BinOp::Sub)
                && (points_to_class(type_of(0)) || points_to_class(type_of(1)))) return true;
            if (n->bin_op != BinOp::LogicalAnd && n->bin_op != BinOp::LogicalOr && relates(type_of(0), type_of(1))) return true;
            break;
        case IrKind::FieldAccess: case IrKind::Subscript: case IrKind::MemberPtrAccess:
            if (points_to_class(type_of(0)) || refers_to_class(type_of(0))) return true;
            break;
        case IrKind::UnaryOp:
            if (operand_needs(*n)) return true;
            // `&r`: does the class overload the operator? (A reference is bound by its address, too.)
            if (n->un_op == UnOp::AddrOf && (points_to_class(n->type) || refers_to_class(type_of(0)))
                && (!n->ast_back || n->ast_back->kind == NodeKind::UnaryOp)) return true;
            if ((n->un_op == UnOp::PreInc || n->un_op == UnOp::PreDec || n->un_op == UnOp::PostInc || n->un_op == UnOp::PostDec)
                && (points_to_class(n->type) || points_to_class(type_of(0)))) return true;
            break;
        case IrKind::Assign:
            if (relates(type_of(0), type_of(1))) return true;
            break;
        case IrKind::Ternary:
            if (relates(type_of(1), type_of(2))) return true;
            break;
        case IrKind::VarDecl:
            if (n->var_ref && (is_class(n->var_ref->type) || relates(n->var_ref->type, type_of(0)))) return true;
            break;
        case IrKind::GlobalRef:
            if (n->global_ref && (is_class(n->global_ref->type)
                                  || (n->global_ref->ast_back && inside_.count(n->global_ref->ast_back))
                                  || contains_key(n->global_ref->name))) return true;
            break;
        default:
            break;
        }
        return std::any_of(n->children.begin(), n->children.end(), [&](const IrNodePtr& c) { return needs(c.get()); })
            || std::any_of(n->cleanup.begin(), n->cleanup.end(), [&](const IrNodePtr& c) { return needs(c.get()); });
    }

    bool is_class_def(const Class* c) const { return c && c->ast_back && inside_.count(c->ast_back); }

    // The class itself, or another instance that is only named, too.
    bool is_left_out(const Class* c) const { return is_class_def(c) || (c && c->ast_back && p_.holds(*c->ast_back)); }

    bool code_needs() {
        for (const auto& c : p_.module.classes)
            if ((std::any_of(c->bases.begin(), c->bases.end(), [&](const Class* b) { return is_class_def(b); })
                || std::any_of(c->fields.begin(), c->fields.end(), [&](const Field& f) { return is_class(f.type); })
                || std::any_of(c->field_init_ir.begin(), c->field_init_ir.end(),
                               [&](const IrNodePtr& i) { return needs(i.get()); })) && !is_left_out(c.get())) return true;
        for (const auto& g : p_.module.globals) {
            if (g->ast_back && inside_.count(g->ast_back)) continue;
            if ((is_class(g->type) && !g->declared_only) || needs(g->init.get()) || needs(g->init_cleanup.get())) return true;
        }
        for (const StaticAssert& a : p_.module.static_asserts)
            if (a.instance != target_.tree.get() && (needs(a.cond.get()) || needs(a.message_expr.get()))) return true;
        for (const auto& f : p_.module.functions) {
            code_names_it_ = !f->ast_back || hot(*f->ast_back);
            if (!f->body || is_class_def(f->owning_class)) continue;
            if ((is_class(f->return_type)
                || std::any_of(f->params.begin(), f->params.end(), [&](const auto& v) { return is_class(v->type); })
                || std::any_of(f->locals.begin(), f->locals.end(), [&](const auto& v) { return is_class(v->type); })
                || needs(f->body.get())) && !is_left_out(f->owning_class)) return true;
        }
        return false;
    }
};

}  // namespace

bool NamedOnly::Program::holds(const Node& tree) {
    if (const auto known = answers.find(&tree); known != answers.end()) return known->second;
    answers[&tree] = false;
    const auto found = classes.find(&tree);
    if (found == classes.end() || found->second->explicit_specialization) return false;
    const bool answer = !Need(*this, *found->second).anything();
    answers[&tree] = answer;
    return answer;
}

NamedOnly::NamedOnly(const InstanceRegistry& registry, const Module& module, const target::TargetInfo& target,
                     std::vector<::NodePtr> written)
    : program_(std::make_unique<Program>(registry, module, target, std::move(written))) {}

NamedOnly::~NamedOnly() = default;

bool NamedOnly::holds(const ::Node& tree) { return program_->holds(tree); }

}  // namespace ir
