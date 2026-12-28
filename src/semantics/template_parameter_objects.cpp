#include "semantics/template_parameter_objects.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "parser/ast.h"
#include "parser/literal_value.h"
#include "semantics/builtin_kinds.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

namespace {

using Path = std::vector<std::string_view>;

struct NamedClass {
    std::string_view name;
    Path in;   // the named namespaces around it
    bool lists = false;   // `P{1, 2}` may call another constructor than `P(1, 2)`
    std::string_view means = {};   // of an alias or a using-declaration: the last name of what it names
};

// The parameter `index` of a template; every argument from there on for a pack.
struct ClassParam {
    std::size_t index = 0;
    bool pack = false;
    const NamedClass* cls = nullptr;
    const Node* type = nullptr;   // as written: `FixedString`, `n::FixedString`, `FixedString<4>`
};

// A piece of an initializer made of literals: a bracket, the name of a member ('.'), a type ('t'), an
// integer ('i'), a floating number ('f'), a string ('s') or a null pointer ('p').
struct Part {
    char what = 0;
    std::string text = {};      // two pieces with one text are the same
    std::int64_t integer = 0;   // for a string its prefix
    double number = 0;
};

struct Object {
    const Node* type = nullptr;   // as written
    const Node* init = nullptr;
    std::vector<Part> parts = {};
    std::string_view name = {};
    Path in = {};
};

// What a name of a block, a class or a namespace declares.
struct Declared {
    const Node* decl = nullptr;
    bool constant = false;   // a constexpr variable
    bool local = true;
    Path in = {};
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
        if (templates_.empty() && autos_.empty()) return;
        collect_inner_names(root, false);
        rewrite_container(root, {});   // finds the values
        names_.clear();
        declaring_ = true;
        rewrite_container(root, {});
    }

private:
    SymbolTable& st_;
    std::unordered_map<std::string_view, std::vector<std::unique_ptr<NamedClass>>> classes_;
    std::unordered_map<std::string_view, std::vector<ClassParam>> templates_;
    std::unordered_map<std::string_view, std::vector<ClassParam>> autos_;   // the parameters `auto` of a template, without a class
    std::size_t closures_ = 0;
    std::unordered_set<std::string_view> inner_names_;           // declared in a function, a class or a template
    std::unordered_map<const NamedClass*, std::vector<Object>> objects_;
    std::unordered_map<const NamedClass*, SourceLocation> unclear_;   // may have equal arguments, this one and another: gets no objects
    std::unordered_set<const NamedClass*> spelled_;              // has an argument known by its spelling only, not a name
    std::unordered_map<std::string_view, std::vector<Declared>> names_;   // of the namespaces, up to the current declaration
    std::vector<NodePtr> kept_;                                  // what the objects point to
    std::unordered_set<std::string_view> others_;                // templates without a parameter of class type
    bool declaring_ = false;
    bool in_class_ = false;
    std::vector<NodePtr> pending_;                               // objects to declare before the current declaration
    std::vector<std::string_view> outer_params_;                 // of the templates around the current one
    std::vector<std::pair<std::string_view, Declared>> locals_;  // of the blocks, classes and templates around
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
        if ((d.kind == NodeKind::UsingAliasDecl || d.kind == NodeKind::TypedefDecl) && d.children.size() > 1) {
            const bool with_using = d.kind == NodeKind::UsingAliasDecl;
            const std::string_view name = last_name_text(d.children[with_using ? 0 : 1].get());
            const std::string_view means = last_name_text(d.children[with_using ? 1 : 0].get());
            classes_[name].push_back(std::make_unique<NamedClass>(NamedClass{name, in, false, means.empty() ? "?" : means}));
        } else if (d.kind == NodeKind::UsingDecl && !d.children.empty()) {
            const std::string_view name = last_name_text(d.children[0].get());
            if (!name.empty()) classes_[name].push_back(std::make_unique<NamedClass>(NamedClass{name, in, false, name}));
        }
        if (d.kind != NodeKind::ClassDecl || d.children.empty() || !d.children[0] || d.children[0]->kind != NodeKind::NameRef) return;
        auto& known = classes_[d.children[0]->text];
        auto at = std::find_if(known.begin(), known.end(), [&](const auto& k) { return k->in == in && k->means.empty(); });
        if (at == known.end()) at = known.insert(at, std::make_unique<NamedClass>(NamedClass{d.children[0]->text, in}));
        (*at)->lists = (*at)->lists || mentions(d, "initializer_list");
    }

    static bool mentions(const Node& n, std::string_view name) {
        return n.text == name || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && mentions(*c, name); });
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
            const NamedClass* named = nullptr;
            for (const auto& k : found->second)
                if (k->in == at && (!named || k->means.empty())) named = k.get();
            if (named && named->means.empty()) return named;
            if (named && named->means != named->name) return nullptr;
            if (named) break;
        }
        const auto is_class = [](const auto& k) { return k->means.empty(); };   // by a using-directive or a using-declaration
        const auto only = std::find_if(found->second.begin(), found->second.end(), is_class);
        return std::count_if(found->second.begin(), found->second.end(), is_class) == 1 ? only->get() : nullptr;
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

    static std::vector<ClassParam> auto_params(const Node& params) {
        std::vector<ClassParam> out;
        for (std::size_t i = 0; i < params.children.size(); ++i) {
            const Node* const p = params.children[i].get();
            const Node* type = p && p->kind == NodeKind::TemplateNonTypeParam && !p->children.empty() ? p->children[0].get() : nullptr;
            while (type && type->kind == NodeKind::QualifiedType && !type->children.empty()) type = type->children[0].get();
            if (type && type->kind == NodeKind::BuiltinType && type->keyword_id == KeywordId::Auto) out.push_back({i, p->is_pack, nullptr, type});
        }
        return out;
    }

    void add_template(const Node& params, const Node& d, const Path& in) {
        const Node* const slot = declared_name_slot(d);
        if (!slot || slot->kind == NodeKind::TemplateId) return;   // a specialization has parameters of its own
        const std::string_view name = declared_name_of(*last_name(slot), st_);
        if (name.empty()) return;
        const auto autos = auto_params(params);
        if (!autos.empty()) autos_[name].insert(autos_[name].end(), autos.begin(), autos.end());
        auto found = class_params(params, in);
        if (found.empty()) { others_.insert(name); return; }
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

    // Adds the pieces of `n`; false when it is not made of literals.
    bool add_parts(const Node& n, std::vector<Part>& out) const {
        const target::TargetInfo& ti = st_.target_info();
        const auto integer = [&](target::IntKind k, std::int64_t v) {
            out.push_back({'i', std::to_string(static_cast<int>(k)) + ":" + std::to_string(v), v, static_cast<double>(v)});
            return true;
        };
        if (!n.ud_suffix.empty()) return false;
        if (const auto k = semantics::integer_literal_kind_of(n, ti)) return integer(*k, n.int_value);
        if (const auto v = ast_literals::character_value(n, ti)) return integer(ast_literals::character_kind(n), *v);
        if (const auto k = semantics::floating_literal_kind_of(n, ti)) {
            std::int64_t bits = 0;
            std::memcpy(&bits, &n.float_value, sizeof bits);
            out.push_back({'f', std::to_string(static_cast<int>(*k)) + ":" + std::to_string(bits), 0, n.float_value});
            return *k == target::FloatKind::Float || *k == target::FloatKind::Double;   // `float_value` is not all of a wider one
        }
        switch (n.kind) {
            case NodeKind::BoolLit: return integer(target::IntKind::Bool, n.keyword_id == KeywordId::True);
            case NodeKind::NullPtrLit: out.push_back({'p'}); return true;
            case NodeKind::StringLit: out.push_back({'s', std::string(n.text), static_cast<int>(n.keyword_id)}); return true;
            case NodeKind::BuiltinType:
                if (const auto k = semantics::int_kind_of(n)) out.push_back({'t', "i" + std::to_string(static_cast<int>(*k))});
                else if (const auto f = semantics::float_kind_of(n, ti)) out.push_back({'t', "f" + std::to_string(static_cast<int>(*f))});
                else return false;
                return true;
            case NodeKind::UnaryOp: {
                if (n.punct_id != PunctuatorId::Minus || !add_parts(*n.children[0], out)) return false;
                Part& p = out.back();
                const auto k = semantics::integer_literal_kind_of(*n.children[0], ti);
                if ((p.what != 'i' && p.what != 'f') || (k && !semantics::int_is_signed(*k, ti))) return false;
                p = {p.what, "-" + p.text, -p.integer, -p.number};
                return true;
            }
            case NodeKind::DesignatedInit: out.push_back({'.', std::string(last_name_text(n.children[0].get()))}); return add_parts(*n.children[1], out);
            case NodeKind::InitList: case NodeKind::ArgList: case NodeKind::TemplateArgList: case NodeKind::ParenExpr:
                out.push_back({n.kind == NodeKind::TemplateArgList ? '<' : n.kind == NodeKind::InitList ? '{' : '('});
                for (const auto& c : n.children)
                    if (!c || !add_parts(*c, out)) return false;
                out.push_back({n.kind == NodeKind::TemplateArgList ? '>' : ')'});
                return true;
            default: return false;
        }
    }

    enum class Same { Yes, No, Unclear };

    // Have two initializers of one class the same value ([temp.type]/2)? A constructor is taken to keep what
    // it is given; a number keeps its value in braces ([dcl.init.list]/7), else `256` may be 0 and `1.5` 1.
    static Same same_value(const Object& a, const Object& b, bool lists) {
        const bool exact = a.init->kind == NodeKind::InitList && b.init->kind == NodeKind::InitList;
        const auto apart = [&](const Part& x, const Part& y, bool in_type) {
            if (x.what == 's') return x.integer == y.integer && x.text.substr(0, x.text.find_last_not_of('\0') + 1) != y.text.substr(0, y.text.find_last_not_of('\0') + 1);
            if (x.what == 'i' && y.what == 'i') return exact || in_type ? x.integer != y.integer : ((x.integer ^ y.integer) & 0xff) != 0;
            return exact ? static_cast<float>(x.number) != static_cast<float>(y.number) || std::signbit(x.number) != std::signbit(y.number)
                         : std::trunc(x.number) != std::trunc(y.number);
        };
        bool same = a.parts.size() == b.parts.size();
        bool in_type = false;
        for (std::size_t i = 0; i < a.parts.size() && i < b.parts.size(); ++i) {
            const Part& x = a.parts[i];
            const Part& y = b.parts[i];
            if (x.what == '<' || x.what == '>') in_type = x.what == '<';
            if (x.what == y.what && x.text == y.text && x.integer == y.integer) continue;
            if ((x.what == '{' && y.what == '(') || (x.what == '(' && y.what == '{')) { same = same && !lists; continue; }
            const bool numbers = (x.what == 'i' || x.what == 'f') && (y.what == 'i' || y.what == 'f');
            if (x.what == 't' && y.what == 't') return Same::No;
            if (!numbers && (x.what != 's' || y.what != 's')) return Same::Unclear;
            if (apart(x, y, in_type)) return Same::No;
            same = false;
        }
        return same ? Same::Yes : Same::Unclear;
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

    // What the name `n` declares, null when that is not certain.
    const Declared* meaning(const Node& n) const {
        const std::string_view name = last_name_text(&n);
        Path written;
        for (std::size_t i = 0; n.kind == NodeKind::QualifiedName && i + 1 < n.children.size(); ++i) written.push_back(last_name_text(n.children[i].get()));
        const bool plain = written.empty() && !n.is_global_qualified;
        for (auto it = locals_.rbegin(); plain && it != locals_.rend(); ++it)
            if (it->first == name) return &it->second;
        const auto known = names_.find(name);
        if (known == names_.end() || (plain && hidden(n))) return nullptr;
        if (plain && known->second.size() == 1) return &known->second.front();
        const Declared* found = nullptr;
        std::size_t depth = 0, count = 0;   // without qualification: how many of the namespaces around hold it
        for (const Declared& d : known->second) {
            const auto common = static_cast<std::size_t>(std::mismatch(d.in.begin(), d.in.end(), here_.begin(), here_.end()).first - d.in.begin());
            if (plain && common > depth) { depth = common; count = 0; }   // one that is further inside may be shown by a using-directive
            if (plain ? common < depth || d.in.size() != depth : d.in.size() < written.size() || (n.is_global_qualified && d.in != written)
                    || !std::equal(written.rbegin(), written.rend(), d.in.rbegin())) continue;
            ++count;
            found = &d;
        }
        return count == 1 ? found : nullptr;
    }

    // May the first name of `n` be one of a block, a class or a template? A member may be declared behind the use, or in a base.
    bool hidden(const Node& n) const {
        const std::string_view name = first_name_text(n);
        return (in_class_ && inner_names_.count(name)) || std::any_of(locals_.begin(), locals_.end(), [&](const auto& l) { return l.first == name; });
    }

    // `"id"`, `{1, 2}`, `P{1, 2}`, `P(1, 2)` as an initializer of the class, null for anything else.
    std::optional<Object> value_of(const Node& arg, const Node& type, const NamedClass& cls, const Path& in) const {
        Object o{&type, &arg};
        if (arg.kind == NodeKind::CallExpr && arg.children.size() == 2 && arg.children[0] && arg.children[1]) {
            if (class_named(*arg.children[0], in) != &cls) return std::nullopt;
            if (arg.children[0]->kind == NodeKind::TemplateId || type.kind == NodeKind::BuiltinType) o.type = arg.children[0].get();
            o.init = arg.children[1].get();
        }
        if (o.init->kind == NodeKind::ParenGroup && o.init->children.size() == 1) o.init = o.init->children[0].get();   // `S s(1, 2);`
        const bool list = o.init->kind == NodeKind::InitList || o.init->kind == NodeKind::ArgList || o.init->kind == NodeKind::ParenExpr;
        const bool string = list && o.init->children.size() == 1 && o.init->children[0] && o.init->children[0]->kind == NodeKind::StringLit;
        if (!list && o.init->kind != NodeKind::StringLit) return std::nullopt;
        if (o.type->kind == NodeKind::TemplateId ? o.type->children.size() < 2 || !add_parts(*o.type->children[1], o.parts) : o.type->kind == NodeKind::BuiltinType) return std::nullopt;
        if (!add_parts(string ? *o.init->children[0] : *o.init, o.parts)) return std::nullopt;   // `FixedString("id")` is the value that "id" gives
        return o;
    }

    // The name of the object with the value of `arg`, null when it stays as written: neither it nor the
    // constant that it names is made of literals, or the class has an argument that may be equal to another.
    // `shared`: another template of the same name has no parameter of class type.
    NodePtr object_for(const Node& arg, const ClassParam& param, bool shared) {
        const NamedClass& cls = *param.cls;
        if (last_name_text(&arg).substr(0, 9) == "__object_") return nullptr;   // done for another template of the name
        std::optional<Object> value;
        if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName || (arg.kind == NodeKind::TemplateId && !shared)) {
            const Declared* d = meaning(arg);
            if (d && d->decl->kind == NodeKind::UsingDecl) d = meaning(*d->decl->children[0]);
            if (d && d->decl->kind == NodeKind::UsingDecl) d = nullptr;
            if (d ? d->decl->kind != NodeKind::VarDecl && d->decl->kind != NodeKind::ParamDecl : shared && classes_.count(last_name_text(&arg)) != 0) return nullptr;   // a type
            const Node& type = d ? *d->decl->children[0] : arg;
            if (type.kind == NodeKind::BuiltinType && type.keyword_id != KeywordId::Auto) return nullptr;
            if (d && d->constant) {
                const Path& in = d->local ? here_ : d->in;
                if (type.kind == NodeKind::BuiltinType || ((!d->local || !hidden(type)) && class_named(type, in) == &cls))
                    value = value_of(*d->decl->children[2], type, cls, in);
            }
            if (declaring_ && spelled_.count(&cls) && (d || !shared)) refuse(arg, cls);
            if (!value) unclear_.emplace(&cls, arg.start_loc);   // is known by its name only
        } else if (arg.kind != NodeKind::CallExpr || !hidden(*arg.children[0])) {
            value = value_of(arg, *param.type, cls, here_);
        }
        // `3` for a class with a constructor from it, and `Size{N, 1}` in a template. Beside them no other argument is clear.
        if (!value && (is_value(arg, param, shared) ? depends(arg) : !shared && is_number(arg))) {
            unclear_[&cls] = arg.start_loc;
            spelled_.insert(&cls);
        }
        if (!value || unclear_.count(&cls)) return nullptr;
        auto& objects = objects_[&cls];
        auto same = objects.end();
        for (auto o = objects.begin(); o != objects.end(); ++o) {
            const Same s = same_value(*o, *value, cls.lists);
            if (s == Same::Unclear) unclear_.emplace(&cls, arg.start_loc);
            if (s == Same::Yes) same = o;
        }
        if (same == objects.end()) {
            for (const Node** const n : {&value->type, &value->init}) *n = kept_.emplace_back(deep_copy(**n)).get();   // the argument goes away
            same = objects.insert(same, std::move(*value));
        }
        if (!declaring_) return nullptr;
        if (same->name.empty()) declare(*same, cls, arg);
        return global_name(same->in, same->name, arg);
    }

    // The same for `template<auto C>`, where the argument names the class, `S<Less{}>`, or is a lambda
    // expression. A value that is not known, or that may or may not be equal to another, stays as written.
    NodePtr object_for_auto(const Node& arg, const ClassParam& param) {
        if (!declaring_ || last_name_text(&arg).substr(0, 9) == "__object_") return nullptr;
        if (arg.kind == NodeKind::LambdaExpr) return object_of_closure(arg, *param.type);
        const Node* type = param.type;
        const Node* init = &arg;
        const Path* in = &here_;
        if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName) {
            const Declared* d = meaning(arg);
            if (d && d->decl->kind == NodeKind::UsingDecl) d = meaning(*d->decl->children[0]);
            if (!d || !d->constant) return nullptr;
            type = d->decl->children[0].get();
            init = d->decl->children[2].get();
            if (d->local && hidden(*type)) return nullptr;
            if (!d->local) in = &d->in;
        }
        const Node* const names = type->kind != NodeKind::BuiltinType ? type
            : type->keyword_id == KeywordId::Auto && init->kind == NodeKind::CallExpr ? init->children[0].get() : nullptr;
        if (!names || (init == &arg && hidden(*names))) return nullptr;
        const NamedClass* const cls = class_named(*names, *in);
        const std::optional<Object> value = cls && !unclear_.count(cls) ? value_of(*init, *type, *cls, *in) : std::nullopt;
        if (!value) return nullptr;
        for (const Object& o : objects_[cls])
            if (same_value(o, *value, cls->lists) == Same::Unclear) return nullptr;
        return object_for(arg, {param.index, param.pack, cls, param.type}, true);
    }

    // `[](int a, int b) { return a < b; }`: an object of its own for each lambda expression.
    NodePtr object_of_closure(const Node& lambda, const Node& type) {
        std::unordered_set<std::string_view> own;
        if (lambda.children.empty() || !lambda.children[0] || lambda.children[0]->kind != NodeKind::CaptureList
            || !lambda.children[0]->children.empty() || !closed(lambda, own)) return nullptr;
        const std::string_view name = st_.intern("__object_closure_" + std::to_string(closures_++));
        declare_constant(name, deep_copy(type), deep_copy(lambda), lambda);
        return global_name(here_, name, lambda);
    }

    // Does everything in `n` that `n` does not declare mean the same thing in the namespace? `own`: the
    // names that the nodes around declare.
    bool closed(const Node& n, std::unordered_set<std::string_view>& own) const {
        if (n.kind == NodeKind::LambdaExpr) add_declared(n, own);
        if (n.kind == NodeKind::ThisExpr) return false;
        if (n.kind == NodeKind::NameRef) return own.count(n.text) || !inner_names_.count(n.text);
        const bool members_follow = n.kind == NodeKind::MemberAccess || n.kind == NodeKind::QualifiedName;
        for (std::size_t i = n.kind == NodeKind::DesignatedInit ? 1 : 0; i < n.children.size(); ++i) {
            const Node* const c = n.children[i].get();
            if (c && !(members_follow && i > 0 && c->kind == NodeKind::NameRef) && !closed(*c, own)) return false;
        }
        return true;
    }

    static void add_declared(const Node& n, std::unordered_set<std::string_view>& own) {
        for (std::size_t i = first_name(n.kind); i < n.children.size(); ++i) {
            if (n.children[i] && n.children[i]->kind == NodeKind::NameRef) own.insert(n.children[i]->text);
            if (n.kind != NodeKind::StructuredBindingDecl) break;
        }
        for (const auto& c : n.children)
            if (c) add_declared(*c, own);
    }

    static std::uint64_t fnv1a(const std::string& s) {
        std::uint64_t h = 14695981039346656037ull;
        for (const char c : s) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
        return h;
    }

    void declare(Object& object, const NamedClass& cls, const Node& at) {
        std::string key(cls.name);
        for (const std::string_view part : cls.in) key.append("::").append(part);
        for (const Part& p : object.parts) key += p.what + p.text + '/' + std::to_string(p.integer);
        object.name = st_.intern("__object_" + std::string(cls.name) + "_" + std::to_string(fnv1a(key)));
        object.in = here_;
        NodePtr type = global_name(cls.in, cls.name, at);
        if (object.type->kind == NodeKind::TemplateId) {
            auto id = make_node(NodeKind::TemplateId, at);
            id->children.push_back(std::move(type));
            id->children.push_back(deep_copy(*object.type->children[1]));
            type = std::move(id);
        }
        const Node& init = *object.init;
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
        declare_constant(object.name, std::move(type), std::move(value), at);
    }

    // `inline constexpr <type> <name> = <value>;` in front of the current declaration.
    void declare_constant(std::string_view name, NodePtr type, NodePtr value, const Node& at) {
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
            each_name(*body.children[i], [&](std::string_view name, const Node* decl, bool constant) { names_[name].push_back({decl, constant, false, in}); });
        }
    }

    template<class F> static void each_name(const Node& d, F f) {
        const Node* const var = unwrap_modifiers(&d);
        if (var && var->kind == NodeKind::UsingDecl && !var->children.empty()) f(last_name_text(var->children[0].get()), var, false);
        const std::size_t name = var ? first_name(var->kind) : 0;
        if (!var || name >= var->children.size()) return;
        const bool constant = var != &d && var->kind == NodeKind::VarDecl && var->children.size() == 3 && var->children[0] && var->children[2]
            && std::any_of(d.children.begin(), d.children.end(), [](const NodePtr& c) {
                   return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Constexpr; });
        for (std::size_t i = name; i < var->children.size(); ++i) {
            if (var->children[i] && var->children[i]->kind == NodeKind::NameRef) f(var->children[i]->text, var, constant);
            if (var->kind != NodeKind::StructuredBindingDecl) break;
        }
    }

    void add_local(const Node& d) {
        each_name(d, [&](std::string_view name, const Node* decl, bool constant) { locals_.push_back({name, {decl, constant}}); });
    }

    void rewrite(NodePtr& slot) {
        const Node* const declared = declared_name_slot(*slot);
        const bool outer = std::exchange(in_class_, in_class_ || slot->kind == NodeKind::ClassBody || (declared && declared->kind == NodeKind::QualifiedName));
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
        in_class_ = outer;
        Node& n = *slot;
        if (n.kind == NodeKind::TemplateId && n.children.size() > 1 && n.children[0] && n.children[1]) {
            const Node* const head = last_name(n.children[0].get());
            const std::string_view name = head ? declared_name_of(*head, st_) : std::string_view{};
            if (const auto autos = autos_.find(name); head && autos != autos_.end())
                for (const ClassParam& p : autos->second) replace_autos(*n.children[1], p);
            const auto known = head ? templates_.find(name) : templates_.end();
            if (known == templates_.end()) return;
            const bool shared = others_.count(known->first) != 0;
            for (const ClassParam& p : known->second)
                for (std::size_t i = p.index; i < n.children[1]->children.size() && (p.pack || i == p.index); ++i)
                    replace(n.children[1]->children[i], p, shared || known->second.size() > 1);
        } else if (n.kind == NodeKind::TemplateParamList) {
            for (const ClassParam& p : class_params(n, here_))
                if (n.children[p.index]->children.size() > 2) replace(n.children[p.index]->children[2], p, false);
            for (const ClassParam& p : auto_params(n)) {
                Node& param = *n.children[p.index];
                NodePtr name = param.children.size() > 2 && param.children[2] ? object_for_auto(*param.children[2], p) : nullptr;
                if (name) param.children[2] = std::move(name);
            }
        } else if (n.kind == NodeKind::StringLit && !n.ud_suffix.empty()) {
            call_literal_operator_template(slot);
        }
    }

    void replace_autos(Node& args, const ClassParam& p) {
        for (std::size_t i = p.index; i < args.children.size() && (p.pack || i == p.index); ++i)
            if (args.children[i])
                if (NodePtr name = object_for_auto(*args.children[i], p)) args.children[i] = std::move(name);
    }

    void replace(NodePtr& arg, const ClassParam& p, bool shared) {
        if (!arg) return;
        if (NodePtr name = object_for(*arg, p, shared)) arg = std::move(name);
        else if (declaring_ && is_value(*arg, p, shared) && !depends(*arg)) refuse(*arg, *p.cls);
    }

    [[noreturn]] void refuse(const Node& arg, const NamedClass& cls) const {
        const auto at = [](const SourceLocation& l) { return std::to_string(l.line) + ":" + std::to_string(l.column); };
        const auto other = unclear_.find(&cls);
        throw std::runtime_error(at(arg.start_loc) + ": this template argument of type '" + std::string(cls.name) + "' "
                                 + (other == unclear_.end() || at(other->second) == at(arg.start_loc) ? "is not made of literals: its value is not known"
                                                                                     : "may or may not be equal to the one at " + at(other->second)));
    }

    bool is_number(const Node& n) const {
        std::vector<Part> parts;
        return n.kind != NodeKind::StringLit && n.kind != NodeKind::BuiltinType && add_parts(n, parts) && parts.size() == 1;
    }

    // The passes behind this one compare what is left as it is spelled: `is_same_v<A<S{1 + 2}>, A<S{3}>>` was false.
    bool is_value(const Node& arg, const ClassParam& p, bool shared) const {
        switch (arg.kind) {
            case NodeKind::StringLit: case NodeKind::InitList: return true;
            case NodeKind::CallExpr: return !shared || class_named(*arg.children[0], here_) == p.cls;
            case NodeKind::UnaryOp: return !shared && !is_number(arg);
            case NodeKind::BinaryOp: case NodeKind::ParenExpr: case NodeKind::TernaryExpr: case NodeKind::MemberAccess:
            case NodeKind::SubscriptExpr: case NodeKind::NamedCast: case NodeKind::CastExpr: return !shared;
            default: return false;
        }
    }

    // Does `n` name a parameter of a template around it?
    bool depends(const Node& n) const {
        const auto param = [&](const auto& l) {
            return l.first == n.text && (l.second.decl->kind == NodeKind::TemplateNonTypeParam || l.second.decl->kind == NodeKind::TemplateTypeParam);
        };
        return (n.kind == NodeKind::NameRef && std::any_of(locals_.begin(), locals_.end(), param))
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && depends(*c); });
    }

    void call_literal_operator_template(NodePtr& literal) {
        const auto known = templates_.find(st_.intern("operator\"\"" + std::string(literal->ud_suffix)));
        if (known == templates_.end() || known->second.front().index != 0) return;
        const NodePtr plain = deep_copy(*literal);
        plain->ud_suffix = {};
        NodePtr object = object_for(*plain, known->second.front(), true);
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
