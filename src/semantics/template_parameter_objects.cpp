#include "semantics/template_parameter_objects.h"

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "parser/ast.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

namespace {

using Path = std::vector<std::string_view>;

struct NamedClass {
    std::string_view name;
    Path in;   // the named namespaces around it
};

// The parameter `index` of a template; every argument from there on for a pack.
struct ClassParam {
    std::size_t index = 0;
    bool pack = false;
    const NamedClass* cls = nullptr;
    const Node* type = nullptr;   // as written: `FixedString`, `n::FixedString`, `FixedString<4>`
};

NodePtr make_node(NodeKind kind, const Node& at) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = at.start_loc;
    n->end_loc = at.end_loc;
    return n;
}

const Node* unwrap_modifiers(const Node* n) {
    while (n && n->kind == NodeKind::DeclModifierList && !n->children.empty()) n = n->children.back().get();
    return n;
}

const Node* last_name(const Node* n) {
    while (n && !n->children.empty() && (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId))
        n = n->kind == NodeKind::TemplateId ? n->children.front().get() : n->children.back().get();
    return n;
}

std::string_view first_name_text(const Node& n) {
    const Node* f = &n;
    while (!f->children.empty() && f->children[0] && (f->kind == NodeKind::QualifiedName || f->kind == NodeKind::TemplateId)) f = f->children[0].get();
    return f->text;
}

std::string_view last_name_text(const Node* n) {
    n = last_name(n);
    return n && n->kind == NodeKind::NameRef ? n->text : std::string_view{};
}

// The name slot of a declaration; null for a kind that declares no template.
const Node* declared_name_slot(const Node& d) {
    std::size_t slot = 0;
    switch (d.kind) {
        case NodeKind::ClassDecl: case NodeKind::UsingAliasDecl: case NodeKind::ConceptDecl: break;
        case NodeKind::FuncDef: case NodeKind::FuncDecl: case NodeKind::VarDecl: slot = 1; break;
        default: return nullptr;
    }
    return slot < d.children.size() ? d.children[slot].get() : nullptr;
}

class ParameterObjects {
public:
    explicit ParameterObjects(SymbolTable& st) : st_(st) {}

    void run(Node& root) {
        collect(root, {});
        if (templates_.empty()) return;
        collect_inner_names(root, false);
        rewrite_container(root, {});
    }

private:
    SymbolTable& st_;
    std::unordered_map<std::string_view, std::vector<std::unique_ptr<NamedClass>>> classes_;
    std::unordered_map<std::string_view, std::vector<ClassParam>> templates_;
    std::unordered_set<std::string_view> inner_names_;           // declared in a function, a class or a template
    std::unordered_map<std::string, std::string_view> objects_;  // the type and the value -> the name
    std::unordered_map<std::string_view, Path> object_in_;
    std::vector<NodePtr> pending_;                               // objects to declare before the current declaration
    std::vector<std::string_view> outer_params_;                 // of the templates around the current one
    std::vector<std::pair<std::string_view, const Node*>> locals_;   // the constants of the blocks around; null for another name
    Path here_;

    // Drops at its end what was added to a list of names since.
    template<class List> struct Inside {
        List& list;
        std::size_t size;
        explicit Inside(List& l) : list(l), size(l.size()) {}
        ~Inside() { list.resize(size); }
        Inside(const Inside&) = delete;
        Inside& operator=(const Inside&) = delete;
    };

    static void add_names(const Node& params, std::vector<std::string_view>& to) {
        for (const auto& p : params.children) {
            const std::size_t name = p ? first_name(p->kind) : 0;
            if (p && name < p->children.size()) to.push_back(last_name_text(p->children[name].get()));
        }
    }

    static Path extended(Path path, const Node& ns) {
        if (ns.children.size() < 2 || !ns.children[0]) return path;
        const Node& name = *ns.children[0];
        if (name.kind == NodeKind::NameRef) path.push_back(name.text);
        for (const auto& c : name.children)
            if (c && c->kind == NodeKind::NameRef) path.push_back(c->text);
        return path;
    }

    // ---- the classes and the templates of the program ----

    void collect(const Node& n, const Path& in, bool in_namespace = true) {
        if (n.kind == NodeKind::NamespaceDecl) {
            const Path inside = extended(in, n);
            for (const auto& c : n.children)
                if (c && c->kind == NodeKind::NamespaceBody) collect(*c, inside);
            return;
        }
        if (n.kind == NodeKind::TemplateDecl && !n.children.empty()) {
            const Node* const d = unwrap_modifiers(n.children.back().get());
            if (d && in_namespace) add_class(*d, in);
            if (n.children[0] && n.children[0]->kind == NodeKind::TemplateParamList) {
                if (d) add_template(*n.children[0], *d, in);
                const Inside template_scope(outer_params_);
                add_names(*n.children[0], outer_params_);
                for (const auto& c : n.children)
                    if (c) collect(*c, in, false);
                return;
            }
        } else if (in_namespace) {
            add_class(n, in);
        }
        const bool container = n.kind == NodeKind::Root || n.kind == NodeKind::NamespaceBody || n.kind == NodeKind::DeclModifierList;
        for (const auto& c : n.children)
            if (c) collect(*c, in, in_namespace && container);
    }

    void add_class(const Node& d, const Path& in) {
        if (d.kind != NodeKind::ClassDecl || d.children.empty() || !d.children[0] || d.children[0]->kind != NodeKind::NameRef) return;
        auto& known = classes_[d.children[0]->text];
        for (const auto& k : known)
            if (k->in == in) return;
        known.push_back(std::make_unique<NamedClass>(NamedClass{d.children[0]->text, in}));
    }

    // The class that the type of a parameter names from the namespace `in`.
    const NamedClass* class_named(const Node& type, const Path& in) const {
        const auto found = classes_.find(last_name_text(&type));
        if (found == classes_.end()) return nullptr;
        const Node& head = type.kind == NodeKind::TemplateId ? *type.children[0] : type;
        Path written;
        if (head.kind == NodeKind::QualifiedName)
            for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
                if (!head.children[i] || head.children[i]->kind != NodeKind::NameRef) return nullptr;
                written.push_back(head.children[i]->text);
            }
        for (std::size_t up = in.size() + 1; up-- > 0;) {
            Path at(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(up));
            at.insert(at.end(), written.begin(), written.end());
            for (const auto& k : found->second)
                if (k->in == at) return k.get();
        }
        return found->second.size() == 1 ? found->second.front().get() : nullptr;   // by a using-directive
    }

    std::vector<ClassParam> class_params(const Node& params, const Path& in) const {
        std::vector<ClassParam> out;
        std::unordered_set<std::string_view> own(outer_params_.begin(), outer_params_.end());
        for (std::size_t i = 0; i < params.children.size(); ++i) {
            const Node* const p = params.children[i].get();
            if (!p) continue;
            if (p->kind == NodeKind::TemplateNonTypeParam && !p->children.empty() && p->children[0]) {
                const Node* type = p->children[0].get();
                while (type->kind == NodeKind::QualifiedType && !type->children.empty() && type->children[0]) type = type->children[0].get();
                const NamedClass* const cls = own.count(last_name_text(type)) ? nullptr : class_named(*type, in);
                if (cls) out.push_back({i, p->is_pack, cls, type});
            }
            const std::size_t name = first_name(p->kind);
            if (name < p->children.size()) own.insert(last_name_text(p->children[name].get()));
        }
        return out;
    }

    void add_template(const Node& params, const Node& d, const Path& in) {
        const Node* const slot = declared_name_slot(d);
        if (!slot || slot->kind == NodeKind::TemplateId) return;   // a specialization has parameters of its own
        const std::string_view name = declared_name_of(*last_name(slot), st_);
        if (name.empty()) return;
        auto found = class_params(params, in);
        if (found.empty()) return;
        auto& known = templates_[name];
        known.insert(known.end(), found.begin(), found.end());
    }

    void collect_inner_names(const Node& n, bool inner) {
        inner = inner || n.kind == NodeKind::TemplateParamList || n.kind == NodeKind::ParamList
            || n.kind == NodeKind::ClassBody || n.kind == NodeKind::Block;
        if (inner)
            for (std::size_t i = first_name(n.kind); i < n.children.size(); ++i) {
                if (n.children[i] && n.children[i]->kind == NodeKind::NameRef) inner_names_.insert(n.children[i]->text);
                if (n.kind != NodeKind::StructuredBindingDecl) break;
            }
        for (const auto& c : n.children)
            if (c) collect_inner_names(*c, inner);
    }

    // The child of a declaration that is the declared name; past the end for another node.
    static std::size_t first_name(NodeKind k) {
        switch (k) {
            case NodeKind::ClassDecl: case NodeKind::EnumDecl: case NodeKind::Enumerator: case NodeKind::UsingAliasDecl:
            case NodeKind::TemplateTypeParam: case NodeKind::TemplateTemplateParam: case NodeKind::Capture: return 0;
            case NodeKind::VarDecl: case NodeKind::FieldDecl: case NodeKind::BitFieldDecl: case NodeKind::ParamDecl:
            case NodeKind::StructuredBindingDecl: case NodeKind::TypedefDecl: case NodeKind::FuncDecl: case NodeKind::FuncDef:
            case NodeKind::TemplateNonTypeParam: return 1;
            default: return static_cast<std::size_t>(-1);
        }
    }

    // ---- the values ----

    // Does `n` mean the same thing in the namespace as where it is written?
    bool means_the_same_outside(const Node& n) const {
        switch (n.kind) {
            case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit: case NodeKind::StringLit:
                return n.ud_suffix.empty();
            case NodeKind::BoolLit: case NodeKind::NullPtrLit: case NodeKind::BuiltinType:
                return true;
            case NodeKind::NameRef:
                return !n.text.empty() && !inner_names_.count(n.text);
            case NodeKind::DesignatedInit:
                return n.children.size() == 2 && n.children[1] && means_the_same_outside(*n.children[1]);
            case NodeKind::QualifiedName:
                return !n.children.empty() && n.children[0] && means_the_same_outside(*n.children[0]);
            case NodeKind::UnaryOp: case NodeKind::BinaryOp: case NodeKind::ParenExpr: case NodeKind::InitList:
            case NodeKind::ArgList: case NodeKind::CallExpr: case NodeKind::TemplateId: case NodeKind::TemplateArgList:
            case NodeKind::NamedCast: case NodeKind::CastExpr:
                return std::all_of(n.children.begin(), n.children.end(),
                                   [&](const NodePtr& c) { return c && means_the_same_outside(*c); });
            default:
                return false;
        }
    }

    NodePtr global_name(const Path& in, std::string_view name, const Node& at) const {
        auto leaf = make_node(NodeKind::NameRef, at);
        leaf->text = name;
        if (in.empty()) {
            leaf->is_global_qualified = true;
            return leaf;
        }
        auto q = make_node(NodeKind::QualifiedName, at);
        q->is_global_qualified = true;
        for (const std::string_view part : in) {
            auto c = make_node(NodeKind::NameRef, at);
            c->text = part;
            q->children.push_back(std::move(c));
        }
        q->children.push_back(std::move(leaf));
        return q;
    }

    // `"id"`, `{1, 2}`, `P{1, 2}`, `P(1, 2)` for a parameter of the class `P`: the name of the object
    // with this value. Null for anything else.
    NodePtr object_for(const Node& arg, const ClassParam& param) {
        const Node* type = param.type;
        const Node* init = nullptr;
        if (const Node* const local = arg.kind == NodeKind::NameRef ? local_constant(arg.text) : nullptr)
            return !inner_names_.count(first_name_text(*local->children[0])) && class_named(*local->children[0], here_) == param.cls
                ? object_with_value(*local->children[2], *local->children[0], param, arg) : nullptr;
        if (arg.kind == NodeKind::StringLit || arg.kind == NodeKind::InitList) {
            init = &arg;
        } else if (arg.kind == NodeKind::CallExpr && arg.children.size() == 2 && arg.children[0] && arg.children[1]
                   && (arg.children[1]->kind == NodeKind::ArgList || arg.children[1]->kind == NodeKind::InitList)
                   && !inner_names_.count(first_name_text(*arg.children[0])) && class_named(*arg.children[0], here_) == param.cls) {
            init = arg.children[1].get();
            if (arg.children[0]->kind == NodeKind::TemplateId) type = arg.children[0].get();
            if (init->children.size() == 1 && init->children[0] && init->children[0]->kind == NodeKind::StringLit)
                init = init->children[0].get();   // `FixedString("id")` is the value that "id" gives
        }
        return init ? object_with_value(*init, *type, param, arg) : nullptr;
    }

    NodePtr object_with_value(const Node& value_of, const Node& type_of, const ClassParam& param, const Node& arg) {
        const Node* const type = &type_of;
        const Node* init = &value_of;
        if (init->children.size() == 1 && init->children[0]   // `S s("ab");`, `S s(1, 2);`
            && ((init->kind == NodeKind::ParenExpr && init->children[0]->kind == NodeKind::StringLit)
                || (init->kind == NodeKind::ParenGroup && init->children[0]->kind == NodeKind::ArgList))) init = init->children[0].get();
        if (!means_the_same_outside(*init)) return nullptr;
        if (type->kind == NodeKind::TemplateId && (type->children.size() < 2 || !type->children[1]
                                                    || !means_the_same_outside(*type->children[1]))) return nullptr;

        NodePtr named = global_name(param.cls->in, param.cls->name, arg);
        if (type->kind == NodeKind::TemplateId) {
            auto id = make_node(NodeKind::TemplateId, arg);
            id->children.push_back(std::move(named));
            id->children.push_back(deep_copy(*type->children[1]));
            named = std::move(id);
        }
        std::ostringstream value;
        print_ast(*named, value);
        print_ast(*init, value);
        value << static_cast<int>(init->keyword_id);   // the prefix of a string literal
        const auto [slot, fresh] = objects_.try_emplace(value.str());
        if (fresh) {
            slot->second = st_.intern("__object_" + std::string(param.cls->name) + "_" + std::to_string(fnv1a(slot->first)));
            object_in_[slot->second] = here_;
            declare(slot->second, std::move(named), *init, arg);
        }
        return global_name(object_in_[slot->second], slot->second, arg);
    }

    static std::uint64_t fnv1a(const std::string& s) {
        std::uint64_t h = 14695981039346656037ull;
        for (const char c : s) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
        return h;
    }

    void declare(std::string_view name, NodePtr type, const Node& init, const Node& at) {
        NodePtr value = init.kind == NodeKind::ArgList ? nullptr : deep_copy(init);
        if (!value && init.children.empty()) value = make_node(NodeKind::InitList, at);
        if (!value && init.children.size() == 1) {
            value = make_node(NodeKind::ParenExpr, at);
            value->children.push_back(deep_copy(*init.children[0]));
        }
        if (!value) {   // the shape of `P x(1, 2);`
            value = make_node(NodeKind::ParenGroup, at);
            value->is_pack = true;
            value->children.push_back(deep_copy(init));
        }
        auto name_ref = make_node(NodeKind::NameRef, at);
        name_ref->text = name;
        auto var = make_node(NodeKind::VarDecl, at);
        var->children.push_back(std::move(type));
        var->children.push_back(std::move(name_ref));
        var->children.push_back(std::move(value));
        auto decl = make_node(NodeKind::DeclModifierList, at);
        for (const KeywordId kw : {KeywordId::Inline, KeywordId::Constexpr}) {
            auto word = make_node(NodeKind::TokenKw, at);
            word->keyword_id = kw;
            decl->children.push_back(std::move(word));
        }
        decl->children.push_back(std::move(var));
        pending_.push_back(std::move(decl));
    }

    // ---- the uses ----

    void rewrite_container(Node& body, const Path& in) {
        for (std::size_t i = 0; i < body.children.size(); ++i) {
            Node* const c = body.children[i].get();
            if (!c) continue;
            if (c->kind == NodeKind::NamespaceDecl) {
                const Path inside = extended(in, *c);
                for (auto& b : c->children)
                    if (b && b->kind == NodeKind::NamespaceBody) rewrite_container(*b, inside);
                continue;
            }
            here_ = in;
            rewrite(body.children[i]);
            for (NodePtr& object : std::exchange(pending_, {})) {
                body.children.insert(body.children.begin() + static_cast<std::ptrdiff_t>(i), std::move(object));
                ++i;
            }
        }
    }

    // `constexpr Size s{4, 4};` of a block, null for a name that means something else there.
    const Node* local_constant(std::string_view name) const {
        for (auto it = locals_.rbegin(); it != locals_.rend(); ++it)
            if (it->first == name) return it->second;
        return nullptr;
    }

    void add_local(const Node& d) {
        const Node* const var = unwrap_modifiers(&d);
        const std::size_t name = var ? first_name(var->kind) : 0;
        if (!var || name >= var->children.size()) return;
        const bool constant = var != &d && var->kind == NodeKind::VarDecl && var->children.size() == 3 && var->children[0] && var->children[2]
            && std::any_of(d.children.begin(), d.children.end(), [](const NodePtr& c) {
                   return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Constexpr; });
        for (std::size_t i = name; i < var->children.size(); ++i) {
            if (var->children[i] && var->children[i]->kind == NodeKind::NameRef) locals_.emplace_back(var->children[i]->text, constant ? var : nullptr);
            if (var->kind != NodeKind::StructuredBindingDecl) break;
        }
    }

    void rewrite(NodePtr& slot) {
        {
            const Inside names_of_the_node(locals_);
            const bool one_scope = slot->kind != NodeKind::DeclModifierList && slot->kind != NodeKind::ParamList && slot->kind != NodeKind::TemplateParamList;
            if (one_scope)
                for (auto& c : slot->children)
                    if (c && (c->kind == NodeKind::ParamList || c->kind == NodeKind::TemplateParamList))
                        for (const auto& p : c->children)
                            if (p) add_local(*p);
            for (auto& c : slot->children) {
                if (!c) continue;
                rewrite(c);
                if (one_scope) add_local(*c);
            }
        }
        Node& n = *slot;
        if (n.kind == NodeKind::TemplateId && n.children.size() > 1 && n.children[0] && n.children[1]) {
            const Node* const head = last_name(n.children[0].get());
            const auto known = head ? templates_.find(declared_name_of(*head, st_)) : templates_.end();
            if (known == templates_.end()) return;
            for (const ClassParam& p : known->second)
                for (std::size_t i = p.index; i < n.children[1]->children.size() && (p.pack || i == p.index); ++i)
                    replace(n.children[1]->children[i], p);
        } else if (n.kind == NodeKind::TemplateParamList) {
            for (const ClassParam& p : class_params(n, here_))
                if (n.children[p.index]->children.size() > 2) replace(n.children[p.index]->children[2], p);
        } else if (n.kind == NodeKind::StringLit && !n.ud_suffix.empty()) {
            call_literal_operator_template(slot);
        }
    }

    void replace(NodePtr& arg, const ClassParam& p) {
        if (NodePtr name = arg ? object_for(*arg, p) : nullptr) arg = std::move(name);
    }

    void call_literal_operator_template(NodePtr& literal) {
        const auto known = templates_.find(st_.intern("operator\"\"" + std::string(literal->ud_suffix)));
        if (known == templates_.end() || known->second.front().index != 0) return;
        const NodePtr plain = deep_copy(*literal);
        plain->ud_suffix = {};
        NodePtr object = object_for(*plain, known->second.front());
        if (!object) return;
        auto name = make_node(NodeKind::OperatorName, *literal);
        name->ud_suffix = literal->ud_suffix;
        auto args = make_node(NodeKind::TemplateArgList, *literal);
        args->children.push_back(std::move(object));
        auto id = make_node(NodeKind::TemplateId, *literal);
        id->children.push_back(std::move(name));
        id->children.push_back(std::move(args));
        auto call = make_node(NodeKind::CallExpr, *literal);
        call->children.push_back(std::move(id));
        call->children.push_back(make_node(NodeKind::ArgList, *literal));
        literal = std::move(call);
    }
};

}  // namespace

void name_template_parameter_objects(SymbolTable& st, Node& root) { ParameterObjects(st).run(root); }
