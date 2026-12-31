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
#include "semantics/argument_values.h"
#include "semantics/builtin_kinds.h"
#include "semantics/deduce.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

namespace {

using Path = std::vector<std::string_view>;

// A data member of an aggregate.
struct Member {
    std::string_view name;
    const Node* type = nullptr;
    const Node* init = nullptr;
    bool open = false;            // the initializer depends on a template parameter
    std::int64_t bits = 0;        // of a bit-field
};

struct NamedClass {
    std::string_view name;
    Path in;   // the named namespaces around it
    bool lists = false;   // `P{1, 2}` may call another constructor than `P(1, 2)`
    std::string_view means = {};   // of an alias or a using-declaration: the last name of what it names
    std::optional<std::vector<Member>> members = {};   // of a class without bases and constructor templates, all public
    std::vector<const Node*> constructors = {};        // an aggregate has none
    std::vector<std::string_view> params = {};         // of the template
    std::vector<std::string_view> declares = {};       // in the class
    std::optional<std::uint32_t> file = {};            // the only one that sees a class of an unnamed namespace

    bool is_seen_from(const Node& n) const { return !file || *file == n.tu_index; }
};

struct Enumeration {
    std::string_view name;
    Path in;   // the named namespaces and the classes around it
    const Node* decl = nullptr;
    std::vector<const Node*> values = {};   // the enumerators
    bool of_class = false;
    bool local = false;

    bool scoped() const { return decl->keyword_id != KeywordId::Invalid; }
};

// The parameter `index` of a template; every argument from there on for a pack.
struct ClassParam {
    std::size_t index = 0;
    bool pack = false;
    const NamedClass* cls = nullptr;
    const Node* type = nullptr;   // as written: `FixedString`, `n::FixedString`, `FixedString<4>`
    bool certain = false;         // every template of the name has this parameter
};

// A piece of an initializer made of literals: a bracket, the name of a member ('.'), a type ('t'), an
// integer ('i'), a floating number ('f'), a string ('s'), a null pointer ('p'), an address ('a'), the
// begin of what a constructor gives the members ('c') or what a default member
// initializer gives that is not a constant ('?').
struct Part {
    char what = 0;
    std::string text = {};      // two pieces with one text are the same; `=` first: converted to the type of the member
    std::int64_t integer = 0;   // for a string its prefix
    double number = 0;
};

// `static constexpr P wide(int w) { return {w, 3}; }`: a function of a namespace or a class whose body is one return
// statement. `value` is null for any other function of the name.
struct Maker {
    Path in = {};   // the named namespaces and the classes around it
    const NamedClass* home = nullptr;   // where its names are looked up: the class, or none but the namespace
    const Node* type = nullptr;
    const Node* params = nullptr;
    const Node* value = nullptr;
    bool of_class = false;
    bool in_template = false;
};

struct Object {
    const Node* type = nullptr;   // as written
    const Node* init = nullptr;
    std::vector<Part> parts = {};
    std::string_view name = {};
    Path in = {};
    bool listed = false;          // in braces: no number changes its value
    NodePtr made = nullptr;       // `init`, when it was written for the object
    NodePtr returned = nullptr;   // the expression that a function returns, with its arguments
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
    std::unordered_map<std::string_view, std::size_t> templates_named_;   // how many
    std::unordered_map<std::string_view, std::vector<ClassParam>> autos_;   // the parameters `auto` of a template, without a class
    std::size_t closures_ = 0;
    std::size_t arguments_ = 0;                                  // that the backend has to compute
    std::size_t outsides_ = 0;                                   // constants of blocks with a copy in the namespace
    const Node* around_ = nullptr;                               // the current declaration of a namespace
    std::optional<std::unordered_set<std::string_view>> unlisted_;       // `add_unlisted_names` of it, once they are asked for
    bool using_inside_ = false;                                  // it has a using-directive
    std::unordered_set<std::string_view> member_names_;                  // of the classes
    std::vector<std::pair<const Node*, std::size_t>> classes_open_;      // the classes around, null for that of `int C::f()`, and how many `locals_` are outside
    std::unordered_map<const Node*, std::pair<NodePtr, const Node*>> outside_;   // constants of blocks and their copies in front of a declaration
    std::unordered_map<std::string_view, std::size_t> inner_names_;   // declared in a function, a class or a template, how often
    std::unordered_set<std::string_view> inner_types_;                // those that may name a type or a namespace
    std::vector<std::unique_ptr<Enumeration>> enumerations_;
    std::unordered_map<std::string_view, std::vector<const Enumeration*>> enumerations_named_;
    std::unordered_map<std::string_view, std::vector<std::pair<const Enumeration*, std::size_t>>> enumerators_;
    std::unordered_map<std::string_view, std::vector<Maker>> makers_;
    std::vector<std::unique_ptr<NamedClass>> homes_;             // of the functions of the namespaces
    std::vector<std::string_view> classes_around_;               // of the declaration being collected
    std::unordered_map<const NamedClass*, std::vector<Object>> objects_;
    std::unordered_map<const NamedClass*, SourceLocation> unclear_;   // may have equal arguments, this one and another: gets no objects
    std::unordered_set<const NamedClass*> spelled_;              // has an argument known by its spelling only, not a name
    std::unordered_map<const NamedClass*, NodePtr> families_;    // has an argument `Size{N, 1}` in a template: the name of `family_of`
    std::unordered_map<std::string_view, std::vector<Declared>> names_;   // of the namespaces, up to the current declaration
    std::vector<NodePtr> kept_;                                  // what the objects point to
    std::unordered_map<std::string_view, std::vector<const Node*>> specialized_;   // the arguments of the specializations
    std::unordered_set<std::string_view> others_;                // templates without a parameter of class type
    bool declaring_ = false;
    bool in_class_ = false;
    std::vector<NodePtr> pending_;                               // objects to declare before the current declaration
    std::vector<std::string_view> outer_params_;                 // of the templates around the current one
    std::optional<std::uint32_t> unnamed_of_;                    // the file of the unnamed namespace that is read
    std::vector<std::pair<std::string_view, Declared>> locals_;  // of the blocks, classes and templates around
    Path here_;

    // Drops at its end what was added to a list of names since.
    template<class List> struct Inside {
        List& list;
        std::size_t size;
        explicit Inside(List& l) : list(l), size(l.size()) {}
        ~Inside() { list.erase(list.begin() + static_cast<std::ptrdiff_t>(size), list.end()); }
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
            const bool unnamed = !n.is_linkage_spec && n.children.size() < 2;
            const auto around = unnamed ? std::exchange(unnamed_of_, n.tu_index) : unnamed_of_;
            for (const auto& c : n.children)
                if (c && c->kind == NodeKind::NamespaceBody) collect(*c, inside);
            unnamed_of_ = around;
            return;
        }
        if (n.kind == NodeKind::TemplateDecl && !n.children.empty()) {
            const Node* const d = unwrap_modifiers(n.children.back().get());
            const bool params = n.children[0] && n.children[0]->kind == NodeKind::TemplateParamList;
            if (d && in_namespace) add_class(*d, in, params ? n.children[0].get() : nullptr);
            if (params) {
                if (d) add_template(*n.children[0], *d, in);
                const Inside template_scope(outer_params_);
                add_names(*n.children[0], outer_params_);
                if (d) add_maker(*n.children.back(), in, true);
                for (const auto& c : n.children)
                    if (c) collect(*c, in, false);
                return;
            }
        } else if (in_namespace) {
            add_class(n, in);
        }
        if (n.kind == NodeKind::EnumDecl) add_enumeration(n, in);
        const Inside class_scope(classes_around_);
        if (n.kind == NodeKind::ClassDecl) classes_around_.push_back(n.children.empty() ? std::string_view{} : last_name_text(n.children[0].get()));
        if (n.kind == NodeKind::Block) classes_around_.push_back({});
        const bool container = n.kind == NodeKind::Root || n.kind == NodeKind::NamespaceBody || n.kind == NodeKind::DeclModifierList;
        for (const auto& c : n.children) {
            if (c && n.kind != NodeKind::DeclModifierList) add_maker(*c, in, !outer_params_.empty());
            if (c) collect(*c, in, in_namespace && container);
        }
    }

    void add_maker(const Node& written, const Path& in, bool in_template) {
        const Node* const f = unwrap_modifiers(&written);
        if (!f || (f->kind != NodeKind::FuncDef && f->kind != NodeKind::FuncDecl) || f->children.size() < 3 || !f->children[1]) return;
        const auto word = [&](KeywordId k) {
            return f != &written && std::any_of(written.children.begin(), written.children.end(), [&](const NodePtr& w) { return w && w->kind == NodeKind::TokenKw && w->keyword_id == k; });
        };
        Maker m{in};
        m.of_class = !classes_around_.empty();
        m.in_template = in_template;
        m.in.insert(m.in.end(), classes_around_.begin(), classes_around_.end());
        m.type = f->children[0].get();
        const Node* body = nullptr;
        for (const auto& c : f->children) {
            if (c && c->kind == NodeKind::ParamList) m.params = c.get();
            if (c && c->kind == NodeKind::Block) body = c.get();
        }
        const Node* const only = body && body->children.size() == 1 ? body->children[0].get() : nullptr;
        if (m.of_class) {
            const auto known = classes_.find(classes_around_.back());
            if (known != classes_.end() && classes_around_.size() == 1)
                for (const auto& k : known->second)
                    if (k->in == in && k->means.empty()) m.home = k.get();
        } else {
            m.home = homes_.emplace_back(std::make_unique<NamedClass>(NamedClass{{}, in})).get();
        }
        const bool constant = (word(KeywordId::Constexpr) || word(KeywordId::Consteval)) && (!m.of_class || word(KeywordId::Static));
        if (constant && !in_template && m.home && m.type && m.params && only && only->kind == NodeKind::ReturnStmt && only->children.size() == 1)
            m.value = only->children[0].get();
        makers_[last_name_text(f->children[1].get())].push_back(std::move(m));
    }

    // An enumeration in a function, or in a class without a name, is not one that an initializer elsewhere can name.
    void add_enumeration(const Node& d, const Path& in) {
        auto e = std::make_unique<Enumeration>();
        e->decl = &d;
        e->in = in;
        e->of_class = !classes_around_.empty();
        for (const std::string_view c : classes_around_) {
            e->local = e->local || c.empty();
            e->in.push_back(c);
        }
        for (const auto& c : d.children) {
            if (c && c->kind == NodeKind::NameRef) e->name = c->text;
            if (!c || c->kind != NodeKind::Enumerator || c->children.empty()) continue;
            enumerators_[last_name_text(c->children[0].get())].push_back({e.get(), e->values.size()});
            e->values.push_back(c.get());
        }
        if (e->values.empty()) return;
        enumerations_named_[e->name].push_back(e.get());
        enumerations_.push_back(std::move(e));
    }

    void add_class(const Node& d, const Path& in, const Node* params = nullptr) {
        if ((d.kind == NodeKind::UsingAliasDecl || d.kind == NodeKind::TypedefDecl) && d.children.size() > 1) {
            const bool with_using = d.kind == NodeKind::UsingAliasDecl;
            const std::string_view name = last_name_text(d.children[with_using ? 0 : 1].get());
            const std::string_view means = last_name_text(d.children[with_using ? 1 : 0].get());
            classes_[name].push_back(std::make_unique<NamedClass>(NamedClass{name, in, false, means.empty() ? "?" : means}));
            classes_[name].back()->file = unnamed_of_;
        } else if (d.kind == NodeKind::UsingDecl && !d.children.empty()) {
            const std::string_view name = last_name_text(d.children[0].get());
            if (!name.empty()) {
                classes_[name].push_back(std::make_unique<NamedClass>(NamedClass{name, in, false, name}));
                classes_[name].back()->file = unnamed_of_;
            }
        }
        if (d.kind != NodeKind::ClassDecl || d.children.empty() || !d.children[0]) return;
        if (d.children[0]->kind != NodeKind::NameRef) {   // a specialization has members of its own
            const Node* id = d.children[0].get();
            while (id->kind == NodeKind::QualifiedName && !id->children.empty()) id = id->children.back().get();
            specialized_[last_name_text(id)].push_back(id->kind == NodeKind::TemplateId ? id->children[1].get() : nullptr);
            return;
        }
        auto& known = classes_[d.children[0]->text];
        auto at = std::find_if(known.begin(), known.end(), [&](const auto& k) { return k->in == in && k->means.empty() && k->file == unnamed_of_; });
        if (at == known.end()) {
            at = known.insert(at, std::make_unique<NamedClass>(NamedClass{d.children[0]->text, in}));
            (*at)->file = unnamed_of_;
        }
        (*at)->lists = (*at)->lists || mentions(d, "initializer_list");
        std::vector<std::string_view> own;
        if (params) add_names(*params, own);
        if (auto members = members_of(d, own, (*at)->constructors)) (*at)->members = std::move(members);
        if (!own.empty()) (*at)->params = std::move(own);
        for (const auto& body : d.children)
            for (std::size_t i = 0; body && body->kind == NodeKind::ClassBody && i < body->children.size(); ++i)
                if (body->children[i]) each_name(*body->children[i], [&](std::string_view name, const Node*, bool) { (*at)->declares.push_back(name); });
    }

    // The data members, in the order in which an initializer gives them ([dcl.init.aggr]), null for a class that
    // has a constructor template, a base, a member that is not public or one without a name.
    static std::optional<std::vector<Member>> members_of(const Node& d, const std::vector<std::string_view>& params, std::vector<const Node*>& constructors) {
        std::vector<Member> out;
        bool defined = false;
        for (const auto& part : d.children) {
            if (part && part->kind == NodeKind::BaseSpec) return std::nullopt;
            if (!part || part->kind != NodeKind::ClassBody) continue;
            if (part->keyword_id != KeywordId::Struct) return std::nullopt;
            defined = true;
            for (const auto& c : part->children) {
                const Node* const m = unwrap_modifiers(c.get());
                if (m && (m->kind == NodeKind::CtorDecl || m->kind == NodeKind::CtorDef)) constructors.push_back(m);
                else if (c && !add_member(*c, params, out)) return std::nullopt;
            }
        }
        if (!defined) return std::nullopt;
        return out;
    }

    // `T{}` or `T(1)` for a `T`.
    static bool names_type(const Node& call, const Node& type) {
        return call.children.size() == 2 && call.children[0] && call.children[1] && call.children[0]->kind == NodeKind::NameRef
            && type.kind == NodeKind::NameRef && call.children[0]->text == type.text;
    }

    static bool add_member(const Node& c, const std::vector<std::string_view>& params, std::vector<Member>& out) {
        const Node* const m = unwrap_modifiers(&c);
        const auto word = [&](KeywordId k) {
            return m != &c && std::any_of(c.children.begin(), c.children.end(), [&](const NodePtr& w) { return w && w->kind == NodeKind::TokenKw && w->keyword_id == k; });
        };
        const auto open = [&](const Node* n) {
            return n && std::any_of(params.begin(), params.end(), [&](std::string_view p) { return mentions(*n, p); });
        };
        if (!m || word(KeywordId::Virtual)) return false;
        if (word(KeywordId::Friend) || word(KeywordId::Static)) return true;
        switch (m->kind) {
            case NodeKind::VarDecl: case NodeKind::BitFieldDecl: {
                const bool field = m->kind == NodeKind::BitFieldDecl;
                if (m->children.size() < 2 || !m->children[0] || !m->children[1]) return false;
                if (m->children[1]->kind != NodeKind::NameRef) return field;   // a bit-field without a name is no member
                const std::size_t init = field ? 3 : 2;
                Member member{m->children[1]->text, m->children[0].get(), m->children.size() > init ? m->children[init].get() : nullptr};
                if (field && (m->children.size() < 3 || !m->children[2] || m->children[2]->kind != NodeKind::IntegerLit)) return false;
                if (field) member.bits = m->children[2]->int_value;
                const Node* const made = member.init && member.init->kind == NodeKind::CallExpr && names_type(*member.init, *member.type) ? member.init->children[1].get() : nullptr;
                member.open = open(made ? made : member.init);
                out.push_back(member);
                return true;
            }
            case NodeKind::AccessSpec: return m->keyword_id == KeywordId::Public;
            case NodeKind::UsingDecl: return m->keyword_id == KeywordId::Enum;
            case NodeKind::ClassDecl: return !m->children.empty() && m->children[0] && m->children[0]->kind == NodeKind::NameRef;
            case NodeKind::TemplateDecl: {
                const Node* const of = m->children.empty() ? nullptr : unwrap_modifiers(m->children.back().get());
                return of && of->kind != NodeKind::CtorDecl && of->kind != NodeKind::CtorDef;
            }
            case NodeKind::FuncDecl: case NodeKind::FuncDef: case NodeKind::DtorDecl: case NodeKind::DtorDef: case NodeKind::EnumDecl:
            case NodeKind::UsingAliasDecl: case NodeKind::TypedefDecl: case NodeKind::StaticAssertDecl: return true;
            default: return false;
        }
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
                if (k->in == at && k->is_seen_from(type) && (!named || k->means.empty())) named = k.get();
            if (named && named->means.empty()) return named;
            if (named && named->means != named->name) return nullptr;
            if (named) break;
        }
        const auto is_class = [&](const auto& k) { return k->means.empty() && k->is_seen_from(type); };   // by a using-directive or a using-declaration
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
        ++templates_named_[name];
        const auto autos = auto_params(params);
        if (!autos.empty()) autos_[name].insert(autos_[name].end(), autos.begin(), autos.end());
        auto found = class_params(params, in);
        if (found.empty()) { others_.insert(name); return; }
        auto& known = templates_[name];
        known.insert(known.end(), found.begin(), found.end());
    }

    // `member`: `n` is declared in a class, or is an enumeration or a template there.
    void collect_inner_names(const Node& n, bool inner, bool member = false) {
        const bool is_member = member;
        if (member && n.kind == NodeKind::UsingDecl && !n.children.empty()) member_names_.insert(last_name_text(n.children[0].get()));
        inner = inner || n.kind == NodeKind::TemplateParamList || n.kind == NodeKind::ParamList
            || n.kind == NodeKind::ClassBody || n.kind == NodeKind::Block;
        if (n.kind == NodeKind::ClassBody) member = true;
        else if (n.kind != NodeKind::DeclModifierList && n.kind != NodeKind::TemplateDecl && n.kind != NodeKind::EnumDecl) member = false;
        if (inner)
            for (std::size_t i = first_name(n.kind); i < n.children.size(); ++i) {
                if (n.children[i] && n.children[i]->kind == NodeKind::NameRef) {
                    ++inner_names_[n.children[i]->text];
                    if (is_member) member_names_.insert(n.children[i]->text);
                    if (!names_a_value(n.kind)) inner_types_.insert(n.children[i]->text);
                }
                if (n.kind != NodeKind::StructuredBindingDecl) break;
            }
        for (const auto& c : n.children)
            if (c) collect_inner_names(*c, inner, member);
    }

    static bool names_a_value(NodeKind k) {
        return k == NodeKind::VarDecl || k == NodeKind::FieldDecl || k == NodeKind::BitFieldDecl || k == NodeKind::ParamDecl || k == NodeKind::Enumerator
            || k == NodeKind::StructuredBindingDecl || k == NodeKind::FuncDecl || k == NodeKind::FuncDef || k == NodeKind::TemplateNonTypeParam
            || k == NodeKind::Capture;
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
        const auto keeps = [](const Object& o, const Part& p) { return o.listed || (!p.text.empty() && p.text[0] == '='); };
        const auto apart = [&](const Part& x, const Part& y, bool in_type) {
            const bool exact = keeps(a, x) && keeps(b, y);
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
            if ((x.what == 'a' || x.what == 'p') && (y.what == 'a' || y.what == 'p')) return Same::No;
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

    // The name of `cls`. The `P` in the unnamed namespace of this file, where another one has a `P` there too: the nodes made
    // here belong to no file, and every file sees them.
    NodePtr class_name(const NamedClass& cls, const Node& at) const {
        NodePtr name = global_name(cls.in, cls.name, at);
        if (!cls.file) return name;
        name->tu_index = *cls.file;
        for (const auto& part : name->children) part->tu_index = *cls.file;
        return name;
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
    // `type`: the name of a type; in front of `::` ([basic.lookup.qual.general]/1) and of `{` no other hides one.
    bool hidden(const Node& n, bool type = false) const {
        const std::string_view name = first_name_text(n);
        type = type || n.kind == NodeKind::QualifiedName;
        return (in_class_ && (type ? inner_types_.count(name) : inner_names_.count(name)))
            || std::any_of(locals_.begin(), locals_.end(), [&](const auto& l) {
                   return l.first == name && !(type && l.second.decl && names_a_value(l.second.decl->kind)); });
    }

    // The same for the class that `V{…}` or `V(…)` names.
    bool class_hidden(const Node& call) const {
        return hidden(*call.children[0], call.children.size() > 1 && call.children[1] && call.children[1]->kind == NodeKind::InitList);
    }

    // ---- the values that an initializer gives the members of an aggregate ----

    // Where the names of an initializer are looked up: at the argument, in the initializer of a constant of
    // a block around it, or in a declaration of the namespace `in`.
    struct View {
        const Path* in = nullptr;
        enum From { Here, Block, Away } from = Here;
        const Enumeration* own = nullptr;   // the value of one of its enumerators
        const NamedClass* cls = nullptr;    // the initializer of a member of this class
    };

    static View view_of(const NamedClass& cls) { return {&cls.in, View::Away, nullptr, &cls}; }

    // May the first name of `n` be declared inside of the namespace that `v` is in?
    bool hidden(const Node& n, const View& v) const {
        if (v.from != View::Away) return hidden(n);
        const std::string_view name = first_name_text(n);
        const auto among = [&](const std::vector<std::string_view>& names) { return std::find(names.begin(), names.end(), name) != names.end(); };
        return v.cls && (among(v.cls->declares) || among(v.cls->params));
    }

    View view_of(const Declared& d) const { return d.local ? View{&here_, View::Block} : View{&d.in, View::Away}; }

    // Are the members those of the primary template, for a class with the arguments `args`?
    bool known_members(const NamedClass& cls, const Node* args) const {
        const auto found = specialized_.find(cls.name);
        if (!cls.members || found == specialized_.end()) return cls.members.has_value();
        return args && std::all_of(found->second.begin(), found->second.end(), [&](const Node* other) {
            for (std::size_t i = 0; other && i < other->children.size() && i < args->children.size(); ++i) {
                const Node &x = *other->children[i], &y = *args->children[i];
                const auto a = number_of(x, {&cls.in, View::Away}), b = number_of(y, {&here_, View::Here});
                if (a && b && a->kind && b->kind && a->integer != b->integer) return true;
                if (x.kind == NodeKind::BuiltinType && y.kind == NodeKind::BuiltinType && integer_kind(x) != integer_kind(y)) return true;
            }
            return false;
        });
    }

    static const Node* arguments_of(const Node& type) { return type.kind == NodeKind::TemplateId && type.children.size() > 1 ? type.children[1].get() : nullptr; }

    struct Number {
        std::optional<target::IntKind> kind = {};   // null: a `double`
        std::int64_t integer = 0;
        double real = 0;
    };

    const Declared* constant_named(const Node& n, const View& v) const {
        if (n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName) return nullptr;
        const std::string_view name = last_name_text(&n);
        if (v.from != View::Away) {
            const Declared* const d = meaning(n);
            const auto same = [&](const auto& l) { return l.first == name; };
            return d && !(d->local && v.from == View::Block && std::count_if(locals_.begin(), locals_.end(), same) > 1) ? d : nullptr;
        }
        const auto known = names_.find(name);
        if (known == names_.end() || hidden(n, v)) return nullptr;
        Path written;
        for (std::size_t i = 0; n.kind == NodeKind::QualifiedName && i + 1 < n.children.size(); ++i) written.push_back(last_name_text(n.children[i].get()));
        const Declared* found = nullptr;
        for (const Declared& d : known->second) {   // around the namespace `in`, or the only one with the name
            if (d.in.size() < written.size() || !std::equal(written.rbegin(), written.rend(), d.in.rbegin())) continue;
            const std::size_t around = d.in.size() - written.size();
            const bool seen = around <= v.in->size() && std::equal(d.in.begin(), d.in.begin() + static_cast<std::ptrdiff_t>(around), v.in->begin());
            if (!seen && known->second.size() > 1) continue;
            if (found && found->in.size() == d.in.size()) return nullptr;
            if (!found || found->in.size() < d.in.size()) found = &d;
        }
        return found;
    }

    // The one enumeration that is called so, null when something else may be meant.
    const Enumeration* enumeration_named(const Node& n, const View& v) const {
        const std::string_view name = last_name_text(&n);
        const auto found = enumerations_named_.find(name);
        if (found == enumerations_named_.end() || found->second.size() != 1 || classes_.count(name)) return nullptr;
        const Enumeration* const e = found->second.front();
        return !e->local && certain(n, name, e->of_class, v) ? e : nullptr;
    }

    // Is `name`, the last of `n`, known to be the one of a class, or of a namespace, that has been found?
    bool certain(const Node& n, std::string_view name, bool of_class, const View& v) const {
        const auto inner = inner_names_.find(name);
        return of_class ? inner != inner_names_.end() && inner->second == 1 : n.kind == NodeKind::QualifiedName || !hidden(n, v);
    }

    using EnumeratorOf = std::pair<const Enumeration*, std::size_t>;

    static std::optional<EnumeratorOf> enumerator_of(const Enumeration& e, std::string_view name) {
        for (std::size_t i = 0; i < e.values.size(); ++i)
            if (last_name_text(e.values[i]->children[0].get()) == name) return EnumeratorOf{&e, i};
        return std::nullopt;
    }

    std::optional<EnumeratorOf> enumerator_named(const Node& n, const View& v) const {
        if (n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName) return std::nullopt;
        const std::string_view name = last_name_text(&n);
        if (v.own && n.kind == NodeKind::NameRef)
            if (const auto e = enumerator_of(*v.own, name)) return e;
        const Node* const outer = n.kind == NodeKind::QualifiedName && n.children.size() > 1 ? n.children[n.children.size() - 2].get() : nullptr;
        const std::string_view of = outer ? last_name_text(outer) : std::string_view{};
        if (const Enumeration* const e = outer ? enumeration_named(*outer, v) : nullptr) return enumerator_of(*e, name);
        const auto found = enumerators_.find(name);
        if (found == enumerators_.end() || found->second.size() != 1) return std::nullopt;
        const Enumeration& e = *found->second.front().first;
        if (e.local || e.scoped() || names_.count(name)) return std::nullopt;
        if (outer ? e.in.empty() || e.in.back() != of : !certain(n, name, e.of_class, v)) return std::nullopt;
        return found->second.front();
    }

    std::optional<std::int64_t> value_of_enumerator(const EnumeratorOf& e, unsigned depth) const {
        static const Path nowhere;
        for (std::size_t i = e.second + 1; i-- > 0;) {
            const auto& given = e.first->values[i]->children;
            const auto after = static_cast<std::int64_t>(e.second - i);
            if (given.size() > 2) return std::nullopt;
            if (given.size() == 2) {
                const auto first = number_of(*given[1], {&nowhere, View::Away, e.first}, depth);
                if (!first || !first->kind || first->integer > INT64_MAX - after) return std::nullopt;
                return first->integer + after;
            }
        }
        return static_cast<std::int64_t>(e.second);
    }

    // The kind of an integer type, by one of the names of the standard library as well.
    std::optional<target::IntKind> integer_kind(const Node& type) const {
        if (type.kind == NodeKind::QualifiedType && !type.children.empty()) return integer_kind(*type.children[0]);
        if (type.kind == NodeKind::BuiltinType) return semantics::int_kind_of(type);
        if (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName) return std::nullopt;
        using target::IntKind;
        const std::string_view name = last_name_text(&type);
        if (name == "size_t") return st_.target_info().size_type;
        if (name == "ptrdiff_t") return st_.target_info().ptrdiff_type;
        if (name == "int8_t") return IntKind::SChar;
        if (name == "uint8_t") return IntKind::UChar;
        if (name == "int16_t") return IntKind::Short;
        if (name == "uint16_t") return IntKind::UShort;
        if (name == "int32_t") return IntKind::Int;
        if (name == "uint32_t") return IntKind::UInt;
        if (name == "int64_t") return IntKind::LongLong;
        if (name == "uint64_t") return IntKind::ULongLong;
        return std::nullopt;
    }

    std::optional<Number> converted(const Number& x, target::IntKind to) const {
        const target::TargetInfo& ti = st_.target_info();
        if (!semantics::int_kind_fits_folder(to, ti)) return std::nullopt;
        if (!x.kind && !(std::fabs(x.real) < 9.0e15)) return std::nullopt;
        if (!x.kind && to == target::IntKind::Bool) return Number{to, x.real != 0};
        return Number{to, semantics::convert_to_int_kind(x.kind ? x.integer : static_cast<std::int64_t>(x.real), to, ti)};
    }

    // The value of an expression of arithmetic type made of literals, enumerators and constants.
    std::optional<Number> number_of(const Node& n, const View& v, unsigned depth = 0) const {
        const target::TargetInfo& ti = st_.target_info();
        if (depth > 64 || !n.ud_suffix.empty()) return std::nullopt;
        if (const auto k = semantics::integer_literal_kind_of(n, ti)) return Number{k, n.int_value};
        if (const auto c = ast_literals::character_value(n, ti)) return Number{ast_literals::character_kind(n), *c};
        if (const auto k = semantics::floating_literal_kind_of(n, ti)) {
            if (*k == target::FloatKind::Float) return Number{{}, 0, static_cast<double>(static_cast<float>(n.float_value))};
            return *k == target::FloatKind::Double ? std::optional<Number>(Number{{}, 0, n.float_value}) : std::nullopt;
        }
        switch (n.kind) {
            case NodeKind::BoolLit: return Number{target::IntKind::Bool, n.keyword_id == KeywordId::True};
            case NodeKind::ParenExpr: return n.children.size() == 1 && n.children[0] ? number_of(*n.children[0], v, depth + 1) : std::nullopt;
            case NodeKind::NameRef: case NodeKind::QualifiedName: {
                if (const auto e = enumerator_named(n, v)) {
                    const auto value = e->first->scoped() && e->first != v.own ? std::nullopt : value_of_enumerator(*e, depth + 1);
                    return value ? converted(Number{target::IntKind::LongLong, *value}, target::IntKind::Int) : std::nullopt;
                }
                const Declared* const d = constant_named(n, v);
                if (!d || d->decl->kind != NodeKind::VarDecl || d->decl->children.size() != 3 || !d->decl->children[0] || !d->decl->children[2]) return std::nullopt;
                const Node& type = *d->decl->children[0];
                const auto kind = integer_kind(type);
                const bool constant = d->constant || (kind && type.kind == NodeKind::QualifiedType && type.keyword_id == KeywordId::Const);
                const Node* init = d->decl->children[2].get();
                if (init->kind == NodeKind::InitList && init->children.size() == 1) init = init->children[0].get();
                const auto value = constant && kind && init ? number_of(*init, view_of(*d), depth + 1) : std::nullopt;
                return value ? converted(*value, *kind) : std::nullopt;
            }
            case NodeKind::UnaryOp: {
                const auto x = n.children.size() == 1 && n.children[0] ? number_of(*n.children[0], v, depth + 1) : std::nullopt;
                if (!x) return std::nullopt;
                if (n.punct_id == PunctuatorId::LogicalNot) return Number{target::IntKind::Bool, x->kind ? x->integer == 0 : x->real == 0};
                if (!x->kind) return n.punct_id == PunctuatorId::Minus ? std::optional<Number>(Number{{}, 0, -x->real}) : std::nullopt;
                const target::IntKind k = semantics::promoted_int_kind(*x->kind, ti);
                if (n.punct_id == PunctuatorId::Minus && x->integer != INT64_MIN) return in_range(-x->integer, k);
                if (n.punct_id == PunctuatorId::Tilde) return converted(Number{k, ~x->integer}, k);
                return n.punct_id == PunctuatorId::Plus ? std::optional<Number>(Number{k, x->integer}) : std::nullopt;
            }
            case NodeKind::BinaryOp: {
                if (n.children.size() != 2 || !n.children[0] || !n.children[1]) return std::nullopt;
                const auto a = number_of(*n.children[0], v, depth + 1);
                const auto b = a ? number_of(*n.children[1], v, depth + 1) : std::nullopt;
                return b && a->kind && b->kind ? integer_of(n.punct_id, *a, *b) : std::nullopt;
            }
            default: return std::nullopt;
        }
    }

    // The result of an operation in the type `k`: modulo its size when unsigned, no constant when it does not fit.
    std::optional<Number> in_range(std::int64_t value, target::IntKind k) const {
        const auto got = converted(Number{target::IntKind::LongLong, value}, k);
        return got && (got->integer == value || !semantics::int_is_signed(k, st_.target_info())) ? got : std::nullopt;
    }

    std::optional<Number> integer_of(PunctuatorId op, const Number& a, const Number& b) const {
        const target::TargetInfo& ti = st_.target_info();
        const auto small = [](std::int64_t x) { return x > -(std::int64_t{1} << 31) && x < std::int64_t{1} << 31; };
        if (op == PunctuatorId::LeftShift || op == PunctuatorId::RightShift) {
            const target::IntKind k = semantics::promoted_int_kind(*a.kind, ti);
            if (a.integer < 0 || b.integer < 0 || b.integer >= static_cast<std::int64_t>(semantics::int_width(k, ti))) return std::nullopt;
            if (op == PunctuatorId::RightShift) return Number{k, a.integer >> b.integer};
            return b.integer < 62 && a.integer < std::int64_t{1} << (62 - b.integer) ? in_range(a.integer << b.integer, k) : std::nullopt;
        }
        const target::IntKind k = semantics::usual_arithmetic_int_kind(*a.kind, *b.kind, ti);
        const auto l = converted(a, k), r = converted(b, k);
        if (!l || !r || !small(l->integer) || !small(r->integer)) return std::nullopt;
        const std::int64_t x = l->integer, y = r->integer;
        const auto truth = [](bool t) { return Number{target::IntKind::Bool, t}; };
        switch (op) {
            case PunctuatorId::Plus: return in_range(x + y, k);
            case PunctuatorId::Minus: return in_range(x - y, k);
            case PunctuatorId::Star: return in_range(x * y, k);
            case PunctuatorId::Slash: return y == 0 ? std::nullopt : in_range(x / y, k);
            case PunctuatorId::Percent: return y == 0 ? std::nullopt : in_range(x % y, k);
            case PunctuatorId::Amp: return in_range(x & y, k);
            case PunctuatorId::Pipe: return in_range(x | y, k);
            case PunctuatorId::Caret: return in_range(x ^ y, k);
            case PunctuatorId::Less: return truth(x < y);
            case PunctuatorId::Greater: return truth(x > y);
            case PunctuatorId::LessEqual: return truth(x <= y);
            case PunctuatorId::GreaterEqual: return truth(x >= y);
            case PunctuatorId::Equal: return truth(x == y);
            case PunctuatorId::NotEqual: return truth(x != y);
            default: return std::nullopt;
        }
    }

    static NodePtr literal(const Number& x, const Node& at) {
        if (!x.kind) {
            auto real = make_node(NodeKind::FloatLit, at);
            real->keyword_id = KeywordId::Double;
            real->float_value = std::fabs(x.real);
            if (!std::signbit(x.real)) return real;
            auto minus = make_node(NodeKind::UnaryOp, at);
            minus->punct_id = PunctuatorId::Minus;
            minus->children.push_back(std::move(real));
            return minus;
        }
        const bool truth = *x.kind == target::IntKind::Bool;
        auto n = make_node(truth ? NodeKind::BoolLit : NodeKind::IntegerLit, at);
        if (truth) n->keyword_id = x.integer ? KeywordId::True : KeywordId::False;
        n->int_value = x.integer;
        if (!truth) semantics::stamp_int_literal_kind(*n, *x.kind);
        return n;
    }

    NodePtr enumerator_name(const EnumeratorOf& e, const Node& at) const {
        Path in = e.first->in;
        if (e.first->name.substr(0, 7) != "__enum_") in.push_back(e.first->name);
        return global_name(in, last_name_text(e.first->values[e.second]->children[0].get()), at);
    }

    // The initializer of the constant that `n` names, null when it names none.
    const Node* initializer_named(const Node& n, View& v) const {
        const Declared* const d = constant_named(n, v);
        if (!d || !d->constant) return nullptr;
        v = view_of(*d);
        return d->decl->children[2].get();
    }

    // The functions below append what `n` gives an object, with null for `{}`, and return an initializer that
    // means the same in every place. Null when that is not a constant that they know.

    NodePtr value_of_any(const Node* n, View v, const Node& at, std::vector<Part>& out) const {
        if (!n) {
            out.push_back({'i', "z"});
            return make_node(NodeKind::InitList, at);
        }
        if (n->kind == NodeKind::InitList || n->kind == NodeKind::ArgList || n->kind == NodeKind::ParenExpr) {
            auto list = make_node(n->kind, *n);
            out.push_back({n->kind == NodeKind::InitList ? '{' : '('});
            for (const auto& c : n->children) {
                const bool named = c && c->kind == NodeKind::DesignatedInit;
                if (named) out.push_back({'.', std::string(last_name_text(c->children[0].get()))});
                NodePtr value = c ? value_of_any(named ? c->children[1].get() : c.get(), v, at, out) : nullptr;
                if (!value) return nullptr;
                list->children.push_back(named ? designated(last_name_text(c->children[0].get()), std::move(value), *c) : std::move(value));
            }
            out.push_back({')'});
            return list;
        }
        if (const auto e = enumerator_named(*n, v)) {
            const auto value = value_of_enumerator(*e, 0);
            if (!value) return nullptr;
            out.push_back({'i', "e" + std::to_string(*value), *value, static_cast<double>(*value)});
            return enumerator_name(*e, at);
        }
        if (NodePtr address = address_of(*n, v, at, out)) return address;
        if (add_parts(*n, out)) return deep_copy(*n);
        const auto x = number_of(*n, v);
        if (x) {
            NodePtr value = literal(*x, at);
            return add_parts(*value, out) ? std::move(value) : nullptr;
        }
        const Node* const named = initializer_named(*n, v);
        return named && (named->kind == NodeKind::NameRef || named->kind == NodeKind::QualifiedName) ? value_of_any(named, v, at, out) : nullptr;
    }

    // `&x` and `f` for a variable and a function of a namespace.
    NodePtr address_of(const Node& n, const View& v, const Node& at, std::vector<Part>& out) const {
        const bool amp = n.kind == NodeKind::UnaryOp && n.punct_id == PunctuatorId::Amp && n.children.size() == 1 && n.children[0];
        const Declared* const d = constant_named(amp ? *n.children[0] : n, v);
        if (!d || d->local) return nullptr;
        const NodeKind k = d->decl->kind;
        if (k != NodeKind::FuncDecl && k != NodeKind::FuncDef && !(amp && k == NodeKind::VarDecl && d->decl->children[0]->kind != NodeKind::ReferenceType)) return nullptr;
        const std::string_view name = last_name_text(d->decl->children[1].get());
        std::string text;
        for (const std::string_view part : d->in) text.append(part).append("::");
        out.push_back({'a', text.append(name)});
        auto address = make_node(NodeKind::UnaryOp, at);
        address->punct_id = PunctuatorId::Amp;
        address->children.push_back(global_name(d->in, name, at));
        return address;
    }

    // `type` with the arguments of its template in place of the parameters; null when one of them may mean
    // another type at the class than at the argument.
    NodePtr with_arguments(const Node& type, const NamedClass& cls, const Node* args) const {
        if (type.kind == NodeKind::NameRef)
            for (std::size_t i = 0; i < cls.params.size(); ++i) {
                if (cls.params[i] != type.text) continue;
                const Node* const arg = args && i < args->children.size() ? args->children[i].get() : nullptr;
                const bool named = arg && (arg->kind == NodeKind::NameRef || arg->kind == NodeKind::QualifiedName || arg->kind == NodeKind::TemplateId);
                return arg && (!named || class_named(*arg, cls.in) == class_named(*arg, here_)) ? deep_copy(*arg) : nullptr;
            }
        NodePtr copy = deep_copy(type);
        for (auto& c : copy->children)
            if (c && !(c = with_arguments(*c, cls, args))) return nullptr;
        return copy;
    }

    NodePtr value_of_enumeration(const Node* n, const Enumeration& e, View v, const Node& at, std::vector<Part>& out) const {
        const auto known = [&](std::int64_t value) { out.push_back({'i', "=" + std::to_string(value), value, static_cast<double>(value)}); };
        if (!n) {
            known(0);
            return make_node(NodeKind::InitList, at);
        }
        if (const auto named = enumerator_named(*n, v)) {
            const auto value = named->first == &e ? value_of_enumerator(*named, 0) : std::nullopt;
            if (!value) return nullptr;
            known(*value);
            return enumerator_name(*named, at);
        }
        const Node* const init = initializer_named(*n, v);
        return init ? value_of_enumeration(init, e, v, at, out) : nullptr;
    }

    // The clauses of an initializer list in order; an aggregate without braces of its own takes as many as it
    // has members ([dcl.init.aggr]/15).
    struct Clauses {
        const Node* list = nullptr;
        std::size_t next = 0;

        const Node* front() const { return list && next < list->children.size() ? list->children[next].get() : nullptr; }
    };

    static bool is_list(const Node* n) { return n && (n->kind == NodeKind::InitList || n->kind == NodeKind::ArgList || n->kind == NodeKind::ParenExpr); }

    NodePtr value_of_array(Clauses& from, const Node& type, const NamedClass& cls, const View& v, const Node& at, std::vector<Part>& out) const {
        const Node* const bound = type.children.size() > 1 ? type.children[1].get() : nullptr;
        const auto size = bound ? number_of(*bound, {&cls.in, View::Away}) : std::nullopt;
        if (!size || !size->kind || size->integer < 1 || size->integer > 1024 || !type.children[0]) return nullptr;
        const auto n = static_cast<std::size_t>(size->integer);
        const Node* string = from.front();
        if (string && string->kind == NodeKind::InitList && string->children.size() == 1) string = string->children[0].get();
        out.push_back({'{'});
        if (string && string->kind == NodeKind::StringLit && string->ud_suffix.empty() && integer_kind(*type.children[0])
            && st_.target_info().int_rep(ast_literals::character_kind(*string)).size == 1) {
            ++from.next;
            for (std::size_t i = 0; i < n; ++i) {
                const std::int64_t c = i < string->text.size() ? static_cast<unsigned char>(string->text[i]) : 0;
                const auto x = converted(Number{target::IntKind::Int, c}, *integer_kind(*type.children[0]));
                if (!x) return nullptr;
                out.push_back({'i', "=" + std::to_string(x->integer), x->integer, static_cast<double>(x->integer)});
            }
            out.push_back({')'});
            return deep_copy(*string);
        }
        Clauses own{from.front()};
        const bool braces = own.list && own.list->kind == NodeKind::InitList;
        if (braces) ++from.next;
        if (braces && own.list->children.size() > n) return nullptr;
        Clauses& clauses = braces ? own : from;
        auto list = make_node(NodeKind::InitList, at);
        for (std::size_t i = 0; i < n; ++i) {
            NodePtr value = value_of_member(clauses, {{}, type.children[0].get()}, cls, v, at, out);
            if (!value) return nullptr;
            list->children.push_back(std::move(value));
        }
        out.push_back({')'});
        return list;
    }

    // `m`: a member of `cls`, or an element of one that is an array. Takes the clause for it, or for its parts.
    NodePtr value_of_member(Clauses& from, const Member& m, const NamedClass& cls, const View& v, const Node& at, std::vector<Part>& out) const {
        const target::TargetInfo& ti = st_.target_info();
        const Node* type = m.type;
        while (type && type->kind == NodeKind::QualifiedType && !type->children.empty()) type = type->children[0].get();
        if (from.front() && from.front()->kind == NodeKind::DesignatedInit) return nullptr;
        if (type && type->kind == NodeKind::ArrayType) return value_of_array(from, *type, cls, v, at, out);
        const bool named = type && (type->kind == NodeKind::NameRef || type->kind == NodeKind::QualifiedName);
        const NamedClass* const inner = named || (type && type->kind == NodeKind::TemplateId) ? class_named(*type, cls.in) : nullptr;
        const Node* const args = type ? arguments_of(*type) : nullptr;
        if (inner && inner->constructors.empty() && known_members(*inner, args)) {
            if (!from.front() || from.front()->kind == NodeKind::InitList || names_object_of(*from.front(), *inner, v))
                return value_of_members(from.list ? from.list->children.size() > from.next ? from.list->children[from.next++].get() : nullptr : nullptr, *inner, args, v, at, out);
            return value_of_each(from, *inner, args, v, at, out);
        }
        const Node* n = from.front();
        if (n) ++from.next;
        while (n && n->kind == NodeKind::ParenExpr && n->children.size() == 1) n = n->children[0].get();
        const Enumeration* const e = named ? enumeration_named(*type, view_of(cls)) : nullptr;
        const auto kind = type ? integer_kind(*type) : std::nullopt;
        const auto real = type && type->kind == NodeKind::BuiltinType ? semantics::float_kind_of(*type, ti) : std::nullopt;
        const bool pointer = type && type->kind == NodeKind::PointerType;
        if (!e && !kind && !real && !pointer) return value_of_any(n, v, at, out);
        if (n && n->kind == NodeKind::CallExpr && type && names_type(*n, *type)) n = n->children[1].get();
        if (is_list(n) && n->children.size() < 2) n = n->children.empty() ? nullptr : n->children[0].get();
        if (e) return value_of_enumeration(n, *e, v, at, out);
        if (pointer) {
            if (n && n->kind != NodeKind::NullPtrLit && !(n->kind == NodeKind::IntegerLit && n->int_value == 0)) return address_of(*n, v, at, out);
            out.push_back({'p'});
            return make_node(NodeKind::NullPtrLit, at);
        }
        const auto given = n ? number_of(*n, v) : std::optional<Number>(Number{target::IntKind::Int});
        if (!given) return nullptr;
        if (kind) {
            const auto x = converted(*given, *kind);
            const std::int64_t bits = m.bits - (semantics::int_is_signed(*kind, ti) ? 1 : 0);
            if (!x || (m.bits && (x->integer < 0 || (bits < 63 && x->integer >> bits != 0)))) return nullptr;
            out.push_back({'i', "=" + std::to_string(x->integer), x->integer, static_cast<double>(x->integer)});
            return literal(*x, at);
        }
        if (*real != target::FloatKind::Float && *real != target::FloatKind::Double) return nullptr;
        Number x{{}, 0, given->kind ? static_cast<double>(given->integer) : given->real};
        if (*real == target::FloatKind::Float) x.real = static_cast<double>(static_cast<float>(x.real));
        std::int64_t bits = 0;
        std::memcpy(&bits, &x.real, sizeof bits);
        out.push_back({'f', "=" + std::to_string(bits), 0, x.real});
        return literal(x, at);
    }

    static NodePtr designated(std::string_view name, NodePtr value, const Node& at) {
        auto d = make_node(NodeKind::DesignatedInit, at);
        d->children.push_back(make_node(NodeKind::NameRef, at));
        d->children[0]->text = name;
        d->children.push_back(std::move(value));
        return d;
    }

    // `P{1, 2}` and the name of a constant for a `P`: goes on to the initializer.
    bool names_object_of(const Node& n, const NamedClass& cls, const View& v) const {
        if (n.kind == NodeKind::CallExpr) return n.children.size() == 2 && n.children[0] && n.children[1] && class_named(*n.children[0], *v.in) == &cls;
        const Declared* const d = constant_named(n, v);
        return d && d->constant && d->decl->children[0] && class_named(*d->decl->children[0], *view_of(*d).in) == &cls;
    }

    NodePtr value_of_members(const Node* n, const NamedClass& cls, const Node* args, View v, const Node& at, std::vector<Part>& out) const {
        for (unsigned steps = 0; n && steps < 16; ++steps) {
            const Node* const only = n->kind == NodeKind::InitList && n->children.size() == 1 ? n->children[0].get() : n;
            if (!only || !names_object_of(*only, cls, v)) break;
            n = only->kind == NodeKind::CallExpr ? only->children[1].get() : initializer_named(*only, v);
        }
        if (n && !is_list(n)) return nullptr;
        Clauses clauses{n};
        NodePtr value = value_of_each(clauses, cls, args, v, at, out);
        return value && !clauses.front() ? std::move(value) : nullptr;
    }

    using ParamValues = std::vector<std::pair<std::string_view, NodePtr>>;

    // The values of `params`, of a function that `cls` or its namespace declares, for the arguments `list`. False when one is not known.
    bool values_of_params(const Node& params, const Node& list, const NamedClass& cls, const Node* args, const View& v, const Node& at, ParamValues& values) const {
        for (std::size_t i = 0; i < params.children.size(); ++i) {
            const Node* const p = params.children[i].get();
            if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.size() < 2 || !p->children[0] || !p->children[1]) return false;
            const bool given = i < list.children.size();
            if (!given && (p->children.size() < 3 || !p->children[2])) return false;
            auto own = make_node(NodeKind::InitList, at);
            own->children.push_back(deep_copy(given ? *list.children[i] : *p->children[2]));
            const Node* type = p->children[0].get();
            if (type->kind == NodeKind::ReferenceType) type = type->children[0].get();
            const NodePtr of_class = with_arguments(*type, cls, args);
            Clauses clause{own.get()};
            std::vector<Part> ignored;
            NodePtr value = value_of_member(clause, {{}, of_class.get()}, cls, given ? v : view_of(cls), at, ignored);
            if (!value) return false;
            values.push_back({last_name_text(p->children[1].get()), std::move(value)});
        }
        return true;
    }

    // The function that `call` calls, null when it is not certain.
    const Maker* maker_called(const Node& call, const View& v) const {
        if (call.kind != NodeKind::CallExpr || call.children.size() != 2 || !call.children[0] || !call.children[1] || call.children[1]->kind != NodeKind::ArgList) return nullptr;
        const Node& name = *call.children[0];
        if ((name.kind != NodeKind::NameRef && name.kind != NodeKind::QualifiedName) || hidden(name, v)) return nullptr;
        const auto known = makers_.find(last_name_text(&name));
        if (known == makers_.end()) return nullptr;
        Path written;
        for (std::size_t i = 0; name.kind == NodeKind::QualifiedName && i + 1 < name.children.size(); ++i) {
            if (!name.children[i] || name.children[i]->kind != NodeKind::NameRef) return nullptr;
            written.push_back(name.children[i]->text);
        }
        if (written.empty() && known->second.size() > 1) return nullptr;
        const Maker* found = nullptr;
        for (const Maker& m : known->second) {
            if (written.empty() ? m.of_class : m.in.size() < written.size() || !std::equal(written.rbegin(), written.rend(), m.in.rbegin())) continue;
            if (found) return nullptr;
            found = &m;
        }
        return found && found->value && call.children[1]->children.size() <= found->params->children.size() ? found : nullptr;
    }

    // A copy of `n` with the values of the parameters of a function in place of their names.
    static NodePtr with_values(const Node& n, const ParamValues& values) {
        if (n.kind == NodeKind::NameRef)
            for (const auto& v : values)
                if (v.first == n.text) return deep_copy(*v.second);
        NodePtr copy = deep_copy(n);
        for (std::size_t i = n.kind == NodeKind::DesignatedInit ? 1 : 0; i < copy->children.size(); ++i)
            if (copy->children[i]) copy->children[i] = with_values(*n.children[i], values);
        return copy;
    }

    // Appends what the constructor for the arguments `list` gives the members. False when that takes more than
    // its member initializers, or more than the number of the arguments to choose it.
    bool value_of_constructor(const Node& list, const NamedClass& cls, const Node* args, const View& v, const Node& at, std::vector<Part>& out, unsigned depth) const {
        if (!is_list(&list) || cls.lists || depth > 8) return false;
        const Node* chosen = nullptr;
        for (const Node* const c : cls.constructors) {
            const auto params = std::find_if(c->children.begin(), c->children.end(), [](const NodePtr& p) { return p && p->kind == NodeKind::ParamList; });
            if (params == c->children.end()) return false;
            const auto& all = (*params)->children;
            const auto optional = std::find_if(all.begin(), all.end(), [](const NodePtr& p) { return !p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.size() > 2; });
            const Node* const first = all.size() == 1 && all[0] && !all[0]->children.empty() ? all[0]->children[0].get() : nullptr;
            if (first && first->kind == NodeKind::ReferenceType && mentions(*first, cls.name)) continue;   // a copy of an object is no list of literals
            if (list.children.size() > all.size() || list.children.size() < static_cast<std::size_t>(optional - all.begin())) continue;
            if (chosen) return false;
            chosen = c;
        }
        if (!chosen || chosen->kind != NodeKind::CtorDef) return false;
        const Node* inits = nullptr;
        ParamValues values;
        for (const auto& c : chosen->children) {
            if (c && c->kind == NodeKind::MemInitList) inits = c.get();
            if (c && c->kind == NodeKind::Block && !c->children.empty()) return false;
            if (c && c->kind == NodeKind::ParamList && !values_of_params(*c, list, cls, args, v, at, values)) return false;
        }
        const auto named = [&](std::string_view name) -> const Node* {
            for (std::size_t i = 0; inits && i < inits->children.size(); ++i)
                if (const Node* const m = inits->children[i].get(); m && m->children.size() == 2 && last_name_text(m->children[0].get()) == name) return m->children[1].get();
            return nullptr;
        };
        if (const Node* const other = named(cls.name))
            return value_of_constructor(*with_values(*other, values), cls, args, view_of(cls), at, out, depth + 1);
        for (const Member& m : *cls.members) {
            const NodePtr type = with_arguments(*m.type, cls, args);
            const Node* const init = named(m.name);
            if (!init && (!m.init || m.open)) return false;
            const NodePtr given = init ? with_values(*init, values) : deep_copy(*m.init);
            auto own = make_node(NodeKind::InitList, at);
            if (init && given->kind != NodeKind::InitList) {
                if (!is_list(given.get()) || given->children.size() > 1) return false;
                for (auto& c : given->children) own->children.push_back(std::move(c));
            } else {
                own->children.push_back(deep_copy(*given));
            }
            Clauses clause{own.get()};
            if (!value_of_member(clause, {m.name, type.get(), nullptr, false, m.bits}, cls, view_of(cls), at, out)) return false;
        }
        return true;
    }

    // A value for each member, that of its own initializer for one without ([dcl.init.aggr]/5).
    NodePtr value_of_each(Clauses& from, const NamedClass& cls, const Node* args, const View& v, const Node& at, std::vector<Part>& out) const {
        const bool by_name = from.front() && from.front()->kind == NodeKind::DesignatedInit;
        auto list = make_node(NodeKind::InitList, at);
        bool holes = false;
        out.push_back({'{'});
        for (const Member& m : *cls.members) {
            const std::size_t before = out.size();
            const NodePtr type = with_arguments(*m.type, cls, args);
            const Member member{m.name, type.get(), m.init, m.open, m.bits};
            NodePtr value;
            const Node* const clause = from.front();
            const bool given = clause && (!by_name || (clause->kind == NodeKind::DesignatedInit && last_name_text(clause->children[0].get()) == m.name));
            if (given && by_name) {
                Clauses named{clause, 1};
                ++from.next;
                value = value_of_member(named, member, cls, v, at, out);
                if (named.next != 2) return nullptr;
            } else if (given) {
                value = value_of_member(from, member, cls, v, at, out);
            } else if (!m.open) {
                auto own = make_node(NodeKind::InitList, at);
                if (m.init) own->children.push_back(deep_copy(*m.init));
                Clauses init{own.get()};
                value = value_of_member(init, member, cls, view_of(cls), at, out);
            }
            if (!value && given) return nullptr;
            if (!value) {
                out.resize(before);
                out.push_back({'?'});
                holes = true;
            } else {
                list->children.push_back(designated(m.name, std::move(value), at));
            }
        }
        if (by_name && from.front()) return nullptr;   // not in the order of the members, or one that is not there
        out.push_back({')'});
        if (!holes)
            for (auto& c : list->children) c = std::move(c->children[1]);
        return list;
    }

    // `"id"`, `{1, 2}`, `P{1, 2}`, `P(1, 2)`, `P::wide()` as an initializer of the class, null for anything else.
    std::optional<Object> value_of(const Node& arg, const Node& type, const NamedClass& cls, const View& from, unsigned depth = 0) const {
        const Path& in = *from.in;
        if (const Maker* const m = maker_called(arg, from)) {
            const bool placeholder = m->type->kind == NodeKind::BuiltinType && m->type->keyword_id == KeywordId::Auto && m->value->kind == NodeKind::CallExpr;
            ParamValues values;
            if (depth > 8 || (!placeholder && class_named(*m->type, m->home->in) != &cls)
                || !values_of_params(*m->params, *arg.children[1], *m->home, nullptr, from, arg, values)) return std::nullopt;
            NodePtr returned = with_values(*m->value, values);
            std::optional<Object> value = value_of(*returned, placeholder ? type : *m->type, cls, view_of(*m->home), depth + 1);
            if (value) value->returned = std::move(returned);
            return value;
        }
        Object o{&type, &arg};
        if (arg.kind == NodeKind::CallExpr && arg.children.size() == 2 && arg.children[0] && arg.children[1]) {
            if (class_named(*arg.children[0], in) != &cls) return std::nullopt;
            if (arg.children[0]->kind == NodeKind::TemplateId || type.kind == NodeKind::BuiltinType) o.type = arg.children[0].get();
            o.init = arg.children[1].get();
        }
        if (o.init->kind == NodeKind::ParenGroup && o.init->children.size() == 1) o.init = o.init->children[0].get();   // `S s(1, 2);`
        const bool list = o.init->kind == NodeKind::InitList || o.init->kind == NodeKind::ArgList || o.init->kind == NodeKind::ParenExpr;
        const bool known = known_members(cls, arguments_of(*o.type));
        const bool string = list && !(known && cls.constructors.empty()) && o.init->children.size() == 1 && o.init->children[0] && o.init->children[0]->kind == NodeKind::StringLit;
        if (!list && o.init->kind != NodeKind::StringLit) return std::nullopt;
        if (o.type->kind == NodeKind::TemplateId ? o.type->children.size() < 2 || !add_parts(*o.type->children[1], o.parts) : o.type->kind == NodeKind::BuiltinType) return std::nullopt;
        o.listed = o.init->kind == NodeKind::InitList;
        if (string || !list) {   // `FixedString("id")` is the value that "id" gives
            if (!add_parts(string ? *o.init->children[0] : *o.init, o.parts)) return std::nullopt;
            return o;
        }
        const std::size_t of_type = o.parts.size();
        if (known && cls.constructors.empty()) o.made = value_of_members(o.init, cls, arguments_of(*o.type), from, arg, o.parts);
        if (!o.made) {
            o.parts.resize(of_type);
            o.made = value_of_any(o.init, from, arg, o.parts);
        }
        if (!o.made) return std::nullopt;
        if (known && !cls.constructors.empty()) {
            std::vector<Part> given(o.parts.begin(), o.parts.begin() + static_cast<std::ptrdiff_t>(of_type));
            given.push_back({'c'});
            if (value_of_constructor(*o.init, cls, arguments_of(*o.type), from, arg, given, 0)) o.parts = std::move(given);
        }
        o.init = o.made.get();
        return o;
    }

    // The name of the object with the value of `arg`, null when it stays as written: neither it nor the
    // constant that it names is made of literals, or the class has an argument that may be equal to another.
    // `shared`: another template of the same name has no parameter of class type.
    NodePtr object_for(const Node& arg, const ClassParam& param, bool shared) {
        const NamedClass& cls = *param.cls;
        if (last_name_text(&arg).substr(0, 9) == "__object_") return nullptr;   // done for another template of the name
        std::optional<Object> value;
        if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName || (arg.kind == NodeKind::TemplateId && (!shared || param.certain))) {
            const Declared* d = meaning(arg);
            if (d && d->decl->kind == NodeKind::UsingDecl) d = meaning(*d->decl->children[0]);
            if (d && d->decl->kind == NodeKind::UsingDecl) d = nullptr;
            if (d ? d->decl->kind != NodeKind::VarDecl && d->decl->kind != NodeKind::ParamDecl : shared && !param.certain && classes_.count(last_name_text(&arg)) != 0) return nullptr;   // a type
            const Node& declared = d ? *d->decl->children[0] : arg;
            const bool deduced = d && param.type->kind == NodeKind::TemplateId && d->decl->children[0]->kind != NodeKind::TemplateId && d->decl->children[0]->kind != NodeKind::BuiltinType;
            const Node& type = deduced ? *param.type : declared;
            if (type.kind == NodeKind::BuiltinType && type.keyword_id != KeywordId::Auto) return d && (!shared || param.certain) ? object_by_value(arg, nullptr, param, false, d, true) : nullptr;
            if (d && d->constant) {
                const View from = view_of(*d);
                if (type.kind == NodeKind::BuiltinType || ((!d->local || !hidden(declared)) && class_named(declared, *from.in) == &cls))
                    value = value_of(*d->decl->children[2], type, cls, from);
            }
            if (d || !shared || param.certain)
                if (NodePtr name = object_by_value(arg, value ? &*value : nullptr, param, false, d,
                                                   d && type.kind != NodeKind::BuiltinType && class_named(type, *view_of(*d).in) != &cls)) return name;
            if (declaring_ && (spelled_.count(&cls) || (!value && families_.count(&cls))) && (d || !shared)) refuse(arg, cls);
            if (!value && shared && arg.kind == NodeKind::TemplateId) return nullptr;
            if (!value) unclear_.emplace(&cls, arg.start_loc);   // is known by its name only
        } else if (arg.kind != NodeKind::CallExpr || !class_hidden(arg)) {
            value = value_of(arg, *param.type, cls, {&here_, View::Here});
        }
        if (!value && !shared && !cls.constructors.empty() && is_number(arg)) {
            auto list = make_node(NodeKind::ArgList, arg);
            list->children.push_back(deep_copy(arg));
            value = value_of(*kept_.emplace_back(std::move(list)), *param.type, cls, {&here_, View::Here});
            if (value && std::none_of(value->parts.begin(), value->parts.end(), [](const Part& p) { return p.what == 'c'; })) value.reset();
        }
        const bool sure = !shared || param.certain || (arg.kind == NodeKind::CallExpr && class_returned(arg) == &cls);
        const bool expression = is_value(arg, param, !sure);
        if (expression && depends(arg)) {
            by_backend_[&cls].open = true;
        } else if (arg.kind != NodeKind::NameRef && arg.kind != NodeKind::QualifiedName && arg.kind != NodeKind::TemplateId
                   && (value || expression || (sure && is_number(arg)))) {
            if (NodePtr name = object_by_value(arg, value ? &*value : nullptr, param, expression)) return name;
        }
        if (!value && is_value(arg, param, shared) && depends(arg))
            if (NodePtr parts = parts_of(arg, cls)) return member_of_family(std::move(parts), cls, arg);
        // `3` for a class with a constructor from it, and `Size{f(N)}` in a template. Beside them no other argument is clear.
        if (!value && (is_value(arg, param, shared) ? depends(arg) : !shared && is_number(arg))) {
            unclear_[&cls] = arg.start_loc;
            spelled_.insert(&cls);
        }
        if (!value || unclear_.count(&cls)) return nullptr;
        auto& objects = objects_[&cls];
        auto same = objects.end();
        for (auto o = objects.begin(); o != objects.end(); ++o) {
            const Same s = same_value(*o, *value, cls.lists);
            if (s == Same::Unclear) {
                unclear_.emplace(&cls, arg.start_loc);
                by_backend_[&cls].needed = true;
            }
            if (s == Same::Yes) same = o;
        }
        if (same == objects.end()) {
            for (const Node** const n : {&value->type, &value->init}) *n = kept_.emplace_back(deep_copy(**n)).get();   // the argument goes away
            same = objects.insert(same, std::move(*value));
        }
        if (!declaring_) return nullptr;
        if (families_.count(&cls)) {
            NodePtr parts = parts_of(*same->init, cls);
            if (!parts) refuse(arg, cls);
            return member_of_family(std::move(parts), cls, arg);
        }
        if (same->name.empty()) declare(*same, cls, arg);
        return global_name(same->in, same->name, arg);
    }

    // ---- the objects of an argument whose value only the backend computes (argument_values.h) ----

    // The arguments of a class that are looked at by their values: `P::loop(4)`, a constant that is `P::loop(4)`.
    struct ByBackend {
        bool needed = false;       // there is one that nothing else tells from the others
        bool open = false;         // one of them has no place in a constant of the namespace: they are as they were before
        bool named = false;        // there is a constant without a known value
        std::unordered_set<std::string> looks = {};   // the arguments that do not look the same
    };
    std::unordered_map<const NamedClass*, ByBackend> by_backend_;

    // The name of the constant with the value of `arg`; null when the arguments of its class are told apart without that.
    // `named`: the constant whose name `arg` is. `expression`: `arg` is neither a name nor a number. `converted`: the
    // constant may be of another type, and the object is what a constructor makes of it.
    NodePtr object_by_value(const Node& arg, const Object* value, const ClassParam& param, bool expression, const Declared* named = nullptr,
                            bool converted = false) {
        if (!semantics::notes_arguments()) return nullptr;
        const NamedClass& cls = *param.cls;
        ByBackend& all = by_backend_[&cls];
        std::string look;   // of two that look the same it is taken for granted, until the backend has their values, that they are
        if (value) look = pieces_of(*value);
        else if (named) look = '@' + std::to_string(reinterpret_cast<std::uintptr_t>(named->decl));
        else append_node_shape(arg, look);
        if (!declaring_) {
            all.looks.insert(std::move(look));
            if (value) return nullptr;
            if (!can_stand_in_the_namespace(param) || !copy_for_the_namespace(arg)) all.open = true;
            all.needed = all.needed || expression || converted;
            all.named = true;
            return nullptr;
        }
        if (all.open || !(all.needed || (all.named && all.looks.size() > 1))) return nullptr;
        semantics::NotedArgument noted;
        noted.variable = st_.intern("__object_argument_" + std::to_string(++arguments_));
        noted.in = here_;
        noted.of_class = path_text(cls);
        noted.look = std::move(look);
        noted.at = arg.start_loc;
        noted.tu_index = arg.tu_index;
        noted.is_expression = expression;
        if (value) {
            declare_object(*value, cls, noted.variable, arg);
        } else {
            const Node* init = &arg;
            while (init->kind == NodeKind::ParenExpr && init->children.size() == 1) init = init->children[0].get();
            NodePtr copy = copy_for_the_namespace(*init);
            declare_constant(noted.variable, type_of_argument(param, arg), std::move(copy), arg);
        }
        noted.user = declare_user(noted.variable, arg);
        const semantics::NotedArgument* const equal = semantics::note_argument(std::move(noted));
        return global_name(equal->in, equal->variable, arg);
    }

    // `FixedString`, `n::FixedString`, `FixedString<4>`, `auto`, as the constant of the namespace names it.
    NodePtr type_of_argument(const ClassParam& param, const Node& at) const {
        if (param.type->kind == NodeKind::BuiltinType) return deep_copy(*param.type);
        NodePtr type = class_name(*param.cls, at);
        if (param.type->kind != NodeKind::TemplateId) return type;
        auto id = make_node(NodeKind::TemplateId, at);
        id->children.push_back(std::move(type));
        id->children.push_back(deep_copy(*param.type->children[1]));
        return id;
    }

    bool can_stand_in_the_namespace(const ClassParam& param) const {
        std::vector<Part> parts;
        return param.type->kind != NodeKind::TemplateId || (param.type->children.size() > 1 && add_parts(*param.type->children[1], parts));
    }

    // A copy of `n` that means in front of the declaration around it what `n` means here; null when there may be none. A
    // constant of a block or a class becomes one of the namespace: `constexpr P l{5}; Grid<l.next()> g;`.
    NodePtr copy_for_the_namespace(const Node& n) {
        if (!unlisted_) {
            unlisted_.emplace();
            using_inside_ = false;
            add_unlisted_names(*around_);
        }
        NodePtr copy = using_inside_ ? nullptr : deep_copy(n);
        return copy && move_outside(copy, locals_.size()) ? std::move(copy) : nullptr;
    }

    // The names that `n` declares for more than the node that they stand in: `locals_` has them no longer when they are used.
    void add_unlisted_names(const Node& n) {
        const auto add = [&](const Node* c) { if (c && c->kind == NodeKind::NameRef) unlisted_->insert(c->text); };
        if (n.kind == NodeKind::UsingDirective) using_inside_ = true;
        if ((n.kind == NodeKind::Enumerator || n.kind == NodeKind::Capture) && !n.children.empty()) add(n.children[0].get());
        const bool loop = n.kind == NodeKind::RangeForStmt || n.kind == NodeKind::TemplateForStmt;
        for (const auto& c : n.children) {
            if (loop) add(c.get());
            if (loop && c && c->kind == NodeKind::StructuredBindingDecl)
                for (const auto& name : c->children) add(name.get());
            if (n.kind == NodeKind::ForStmt && c && c->kind == NodeKind::Block && c == n.children[0])   // `for (int i = 0, k = 1;;)`
                for (const auto& d : c->children)
                    if (d) each_name(*d, [&](std::string_view name, const Node*, bool) { unlisted_->insert(name); });
            if (c) add_unlisted_names(*c);
        }
    }

    // `visible`: how many of `locals_` are declared where `slot` stands.
    bool move_outside(NodePtr& slot, std::size_t visible) {
        Node& n = *slot;
        if (n.kind == NodeKind::ThisExpr || n.kind == NodeKind::LambdaExpr || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::Block) return false;
        if (n.kind == NodeKind::NameRef) {
            if (n.is_global_qualified) return true;
            if (unlisted_->count(n.text)) return false;
            std::size_t at = visible;
            while (at > 0 && locals_[at - 1].first != n.text) --at;
            if (may_be_a_member(n.text, at)) return false;
            if (at == 0) return true;
            NodePtr outside = constant_outside(at - 1, n);
            if (!outside) return false;
            slot = std::move(outside);
            return true;
        }
        const bool members_follow = n.kind == NodeKind::MemberAccess || n.kind == NodeKind::QualifiedName;
        for (std::size_t i = n.kind == NodeKind::DesignatedInit ? 1 : 0; i < n.children.size(); ++i) {
            NodePtr& c = n.children[i];
            const bool member = i > 0 ? members_follow : n.kind == NodeKind::QualifiedName && n.is_global_qualified;
            if (!c || (member && c->kind == NodeKind::NameRef)) continue;
            const bool with_arguments = member && c->kind == NodeKind::TemplateId && c->children.size() > 1 && c->children[1];
            if (!move_outside(with_arguments ? c->children[1] : c, visible)) return false;
        }
        return true;
    }

    // Does a class around that is further inside than `locals_[at - 1]` have a member `name`? It may be declared behind the
    // use, or in a base, or the class is not to be seen: `int C::f() { … }`.
    bool may_be_a_member(std::string_view name, std::size_t at) const {
        return member_names_.count(name) != 0 && std::any_of(classes_open_.begin(), classes_open_.end(), [&](const auto& c) {
            const auto& [decl, begin] = c;
            if (at > begin) return false;
            return !decl || std::any_of(decl->children.begin(), decl->children.end(), [&](const NodePtr& part) {
                return part && (part->kind == NodeKind::BaseSpec || (part->kind == NodeKind::ClassBody && declares_member(*part, name))); });
        });
    }

    static bool declares_member(const Node& n, std::string_view name) {
        bool found = false;
        each_name(n, [&](std::string_view of, const Node*, bool) { found = found || of == name; });
        if (n.kind == NodeKind::UsingDecl && !n.children.empty()) found = found || last_name_text(n.children[0].get()) == name;
        return found || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && declares_member(*c, name); });
    }

    // The name of a constant of the namespace that has the value of the constant `locals_[index]` of a block or a class.
    NodePtr constant_outside(std::size_t index, const Node& at) {
        const Declared d = locals_[index].second;
        const Node* const type = d.decl->kind == NodeKind::VarDecl && d.decl->children.size() == 3 && d.decl->children[2] ? d.decl->children[0].get() : nullptr;
        const bool number = type && type->kind == NodeKind::QualifiedType && !type->children.empty() && type->children[0]
            && type->children[0]->kind == NodeKind::BuiltinType && type->keyword_id == KeywordId::Const;   // `const int n = 4;`
        if (!type || !(d.constant || number)) return nullptr;
        const auto known = outside_.find(d.decl);
        if (known != outside_.end() && known->second.second == around_) return deep_copy(*known->second.first);
        NodePtr copy = deep_copy(*type), init = deep_copy(*d.decl->children[2]);
        if (!move_outside(copy, index) || !move_outside(init, index)) return nullptr;
        if (!declaring_) return deep_copy(at);
        const std::string_view name = st_.intern("__object_outside_" + std::to_string(++outsides_));
        declare_constant(name, std::move(copy), std::move(init), at);
        NodePtr outside = global_name(here_, name, at);
        outside_[d.decl] = {deep_copy(*outside), around_};
        return outside;
    }

    // `inline void __object_user_1() { __object_argument_1; }`
    const Node* declare_user(std::string_view constant, const Node& at) {
        const auto name = [&](std::string_view text) {
            auto n = make_node(NodeKind::NameRef, at);
            n->text = text;
            return n;
        };
        auto statement = make_node(NodeKind::ExprStmt, at);
        statement->children.push_back(name(constant));
        auto body = make_node(NodeKind::Block, at);
        body->children.push_back(std::move(statement));
        auto type = make_node(NodeKind::BuiltinType, at);
        type->keyword_id = KeywordId::Void;
        auto function = make_node(NodeKind::FuncDef, at);
        function->children.push_back(std::move(type));
        function->children.push_back(name(st_.intern("__object_user_" + std::to_string(arguments_))));
        function->children.push_back(make_node(NodeKind::ParamList, at));
        function->children.push_back(std::move(body));
        const Node* const made = function.get();
        auto decl = make_node(NodeKind::DeclModifierList, at);
        decl->children.push_back(make_node(NodeKind::TokenKw, at));
        decl->children.back()->keyword_id = KeywordId::Inline;
        decl->children.push_back(std::move(function));
        pending_.push_back(std::move(decl));
        return made;
    }

    static std::string path_text(const NamedClass& cls) {
        std::string text(cls.name);
        for (const std::string_view part : cls.in) text.append("::").append(part);
        if (cls.file) text.append("@").append(std::to_string(*cls.file));
        return text;
    }

    static std::string pieces_of(const Object& object) {
        std::string text;
        for (const Part& p : object.parts) text += p.what + p.text + '/' + std::to_string(p.integer);
        return text;
    }

    // ---- the objects of an argument whose value depends on a parameter ----
    //
    // `Size{N, 1}` is `__object_Size_of<N, 1>`, a specialization of `template <int a, int b> inline constexpr Size
    // __object_Size_of{a, b};`: a value for each member, so that equal objects are one specialization when the values of the
    // parameters are known. Every other argument of the class is one of them then, too.

    // The type of a template parameter for the values of `m`, null when it may have none that is told apart by its value.
    NodePtr type_of_part(const Member& m, const NamedClass& cls) const {
        const Node* type = m.type;
        while (type && type->kind == NodeKind::QualifiedType && !type->children.empty()) type = type->children[0].get();
        if (!type || m.bits) return nullptr;
        if (type->kind == NodeKind::BuiltinType) return integer_kind(*type) ? deep_copy(*type) : nullptr;
        if (type->kind != NodeKind::NameRef && type->kind != NodeKind::QualifiedName) return nullptr;
        if (const Enumeration* const e = enumeration_named(*type, view_of(cls)); e && e->name.substr(0, 7) != "__enum_") return global_name(e->in, e->name, *type);
        const auto kind = integer_kind(*type);
        return kind ? semantics::int_kind_type_node(*kind, *type) : nullptr;
    }

    // The template arguments for the initializer `arg` of an aggregate, null when a member has no value of its own.
    NodePtr parts_of(const Node& arg, const NamedClass& cls) const {
        if (!cls.members || !cls.constructors.empty() || !cls.params.empty()) return nullptr;
        const bool call = arg.kind == NodeKind::CallExpr && arg.children.size() == 2 && arg.children[0] && arg.children[1];
        if (call && class_named(*arg.children[0], here_) != &cls) return nullptr;
        const Node& list = call ? *arg.children[1] : arg;
        if (list.kind != NodeKind::InitList && (!call || list.kind != NodeKind::ArgList)) return nullptr;
        auto parts = make_node(NodeKind::TemplateArgList, arg);
        std::size_t next = 0;
        for (const Member& m : *cls.members) {
            const NodePtr type = type_of_part(m, cls);
            const Node* n = type && next < list.children.size() ? list.children[next].get() : nullptr;
            if (!type) return nullptr;
            if (n && n->kind == NodeKind::DesignatedInit) n = last_name_text(n->children[0].get()) == m.name ? n->children[1].get() : nullptr;
            else if (n == nullptr && next < list.children.size()) return nullptr;
            if (n) ++next;
            if (n && n->kind == NodeKind::InitList && n->children.size() == 1) n = n->children[0].get();
            auto own = make_node(NodeKind::InitList, arg);
            if (m.init) own->children.push_back(deep_copy(*m.init));
            Clauses init{own.get()};
            std::vector<Part> value;
            NodePtr part = value_of_member(init, m, cls, view_of(cls), arg, value);   // for each: other arguments leave it out
            if (!part) return nullptr;
            if (n && n->kind != NodeKind::InitList) {
                if (n->kind == NodeKind::PackExpansion || names_object_parameter(*n)) return nullptr;
                part = deep_copy(*n);
            } else if (n || part->kind == NodeKind::InitList) {   // `{}`
                auto zero = make_node(NodeKind::ArgList, arg);
                zero->children.push_back(literal(Number{target::IntKind::Int}, arg));
                part = make_node(NodeKind::CallExpr, arg);
                part->children.push_back(deep_copy(*type));
                part->children.push_back(std::move(zero));
            }
            parts->children.push_back(std::move(part));
        }
        return next == list.children.size() ? std::move(parts) : nullptr;
    }

    // `V` with `template <Size V>`: `Size{V}` is a copy.
    bool names_object_parameter(const Node& n) const {
        return n.kind == NodeKind::NameRef && std::any_of(locals_.begin(), locals_.end(), [&](const auto& l) {
            const Node& d = *l.second.decl;
            return l.first == n.text && d.kind == NodeKind::TemplateNonTypeParam && !d.children.empty() && d.children[0] && class_named(*d.children[0], here_);
        });
    }

    NodePtr member_of_family(NodePtr parts, const NamedClass& cls, const Node& at) {
        NodePtr& family = families_[&cls];
        if (!declaring_) return nullptr;
        if (unclear_.count(&cls)) refuse(at, cls);
        if (!family) family = declare_family(cls, at);
        auto id = make_node(NodeKind::TemplateId, at);
        id->children.push_back(deep_copy(*family));
        id->children.push_back(std::move(parts));
        return id;
    }

    NodePtr declare_family(const NamedClass& cls, const Node& at) {
        auto params = make_node(NodeKind::TemplateParamList, at);
        auto list = make_node(NodeKind::InitList, at);
        for (const Member& m : *cls.members) {
            auto name = make_node(NodeKind::NameRef, at);
            name->text = st_.intern("__part_" + std::to_string(list->children.size()));
            list->children.push_back(deep_copy(*name));
            auto param = make_node(NodeKind::TemplateNonTypeParam, at);
            param->children.push_back(type_of_part(m, cls));
            param->children.push_back(std::move(name));
            params->children.push_back(std::move(param));
        }
        std::string in;
        for (const std::string_view part : cls.in) in.append("::").append(part);
        if (cls.file) in.append("@").append(std::to_string(*cls.file));
        const std::string_view name = st_.intern("__object_" + std::string(cls.name) + "_of" + (in.empty() ? in : "_" + std::to_string(fnv1a(in))));
        declare_constant(name, class_name(cls, at), std::move(list), at);
        auto family = make_node(NodeKind::TemplateDecl, at);
        family->children.push_back(std::move(params));
        family->children.push_back(std::move(pending_.back()));
        pending_.back() = std::move(family);
        return global_name(here_, name, at);
    }

    // The same for `template<auto C>`, where the argument names the class, `S<Less{}>`, or is a lambda
    // expression. A value that is not known, or that may or may not be equal to another, stays as written.
    NodePtr object_for_auto(const Node& arg, const ClassParam& param) {
        if (last_name_text(&arg).substr(0, 9) == "__object_") return nullptr;
        if (arg.kind == NodeKind::CallExpr && arg.children[0] && !class_hidden(arg) && depends(arg)) {
            const NamedClass* const cls = class_named(*arg.children[0], here_);
            NodePtr parts = cls && !unclear_.count(cls) ? parts_of(arg, *cls) : nullptr;
            return parts ? member_of_family(std::move(parts), *cls, arg) : nullptr;
        }
        if (arg.kind == NodeKind::LambdaExpr) return declaring_ ? object_of_closure(arg, *param.type) : nullptr;
        const Node* type = param.type;
        const Node* init = &arg;
        View from{&here_, View::Here};
        const Declared* named = nullptr;
        if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName) {
            const Declared* d = meaning(arg);
            if (d && d->decl->kind == NodeKind::UsingDecl) d = meaning(*d->decl->children[0]);
            if (!d || !d->constant) return nullptr;
            named = d;
            type = d->decl->children[0].get();
            init = d->decl->children[2].get();
            if (d->local && hidden(*type)) return nullptr;
            from = view_of(*d);
        }
        const Node* const names = type->kind != NodeKind::BuiltinType ? type
            : type->keyword_id == KeywordId::Auto && init->kind == NodeKind::CallExpr ? init->children[0].get() : nullptr;
        if (!names || (init == &arg && hidden(*names))) return nullptr;
        const NamedClass* cls = class_named(*names, *from.in);
        if (!cls && init == &arg) cls = class_returned(arg);
        const std::optional<Object> value = cls ? value_of(*init, *type, *cls, from) : std::nullopt;
        if (cls && !depends(arg))
            if (NodePtr name = object_by_value(arg, value ? &*value : nullptr, {param.index, param.pack, cls, param.type}, false, named)) return name;
        if (!value || !declaring_ || unclear_.count(cls)) return nullptr;
        for (const Object& o : objects_[cls])
            if (same_value(o, *value, cls->lists) == Same::Unclear) return nullptr;
        return object_for(arg, {param.index, param.pack, cls, param.type}, true);
    }

    // The class that every function of the name returns, `P::loop(4)`, `p.next()`; null when there is none.
    const NamedClass* class_returned(const Node& call) const {
        const Node* const callee = call.children[0].get();
        const bool member = callee->kind == NodeKind::MemberAccess && callee->children.size() == 2 && callee->children[1];
        const auto known = makers_.find(last_name_text(member ? callee->children[1].get() : callee));
        const Declared* const d = member ? nullptr : meaning(*callee);
        if (known == makers_.end() || (d && (d->decl->kind == NodeKind::VarDecl || d->decl->kind == NodeKind::ParamDecl))) return nullptr;
        const NamedClass* cls = nullptr;
        for (const Maker& m : known->second) {
            const NamedClass* const returned = m.type && !m.in_template ? class_named(*m.type, m.in) : nullptr;
            if (!returned || (cls && cls != returned)) return nullptr;
            cls = returned;
        }
        return cls;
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
        object.name = st_.intern("__object_" + std::string(cls.name) + "_" + std::to_string(fnv1a(path_text(cls) + pieces_of(object))));
        object.in = here_;
        declare_object(object, cls, object.name, at);
    }

    void declare_object(const Object& object, const NamedClass& cls, std::string_view name, const Node& at) {
        NodePtr type = class_name(cls, at);
        if (object.type->kind == NodeKind::TemplateId) {
            auto id = make_node(NodeKind::TemplateId, at);
            id->children.push_back(std::move(type));
            id->children.push_back(deep_copy(*object.type->children[1]));
            type = std::move(id);
        }
        const Node& init = *object.init;
        NodePtr value = init.kind == NodeKind::ArgList ? nullptr : deep_copy(init);
        if (!value && init.children.empty()) value = make_node(NodeKind::InitList, at);
        if (!value && init.children.size() == 1 && init.children[0]->kind == NodeKind::StringLit) {
            value = make_node(NodeKind::ParenExpr, at);
            value->children.push_back(deep_copy(*init.children[0]));
        }
        if (!value) {   // the shape of `P x(1, 2);`
            value = make_node(NodeKind::ParenGroup, at);
            value->is_pack = true;
            value->children.push_back(deep_copy(init));
        }
        declare_constant(name, std::move(type), std::move(value), at);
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
            around_ = c;
            unlisted_.reset();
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
            const Inside classes_of_the_node(classes_open_);
            if (slot->kind == NodeKind::ClassDecl) classes_open_.push_back({slot.get(), locals_.size()});
            else if (declared && declared->kind == NodeKind::QualifiedName) classes_open_.push_back({nullptr, locals_.size()});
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
            for (ClassParam p : known->second) {
                const auto same = [&](const ClassParam& o) { return o.index == p.index && o.cls == p.cls && o.pack == p.pack; };
                p.certain = static_cast<std::size_t>(std::count_if(known->second.begin(), known->second.end(), same)) == templates_named_.find(known->first)->second;
                for (std::size_t i = p.index; i < n.children[1]->children.size() && (p.pack || i == p.index); ++i)
                    if (!is_function_type(n.children[1]->children[i].get()))
                        replace(n.children[1]->children[i], p, shared || known->second.size() > 1);
            }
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

    // `X()` as a template argument is the type of a function, never an object ([temp.arg.general]/2), where `X`
    // names no function and no variable.
    bool is_function_type(const Node* arg) const {
        if (!arg || arg->kind != NodeKind::CallExpr || arg->children.size() != 2 || !arg->children[0] || !arg->children[1]
            || arg->children[1]->kind != NodeKind::ArgList || !arg->children[1]->children.empty()
            || makers_.count(last_name_text(arg->children[0].get()))) return false;
        const Declared* const d = meaning(*arg->children[0]);
        return !d || !names_a_value(d->decl->kind);
    }

    void replace_autos(Node& args, const ClassParam& p) {
        for (std::size_t i = p.index; i < args.children.size() && (p.pack || i == p.index); ++i)
            if (args.children[i] && !is_function_type(args.children[i].get()))
                if (NodePtr name = object_for_auto(*args.children[i], p)) args.children[i] = std::move(name);
    }

    void replace(NodePtr& arg, const ClassParam& p, bool shared) {
        if (!arg) return;
        if (arg->kind == NodeKind::PackExpansion && !arg->children.empty()) return replace(arg->children[0], p, shared);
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
