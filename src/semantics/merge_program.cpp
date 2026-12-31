#include "semantics/merge_program.h"

#include "semantics/ast_helpers.h"
#include "semantics/deduce.h"
#include <algorithm>
#include <cstdint>
#include <cstring>

#include "diagnostics/diagnostics.h"

namespace semantics {

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// Deterministic spelling of a parse subtree: node kind plus every
// parse-time payload field, length-prefixed where content is free-form.
// Two textually identical header inclusions parse to subtrees that spell
// identically, up to an ambiguity (below); any surviving source difference
// spells differently. Loc fields, tu_order, serials and driver marks are
// deliberately excluded — they differ between TUs by construction.
//
// `get<I>(t)` is an `Ambiguous` node with both readings where the unit also
// has a `get` that is no template, and the call alone where it has none. The
// tokens are the same, so the definition is ([basic.def.odr]/15). A
// definition spells all readings, `?reading|reading;`, for `same_definition`;
// a key can be compared for equality only and spells the first.
enum class Readings { First, All };
void spell(const Node& n, std::string& out, Readings readings = Readings::First) {
    if (n.kind == NodeKind::Ambiguous && !n.children.empty() && n.children[0]) {
        if (readings == Readings::First) return spell(*n.children[0], out);
        char mark = '?';
        for (const NodePtr& c : n.children) {
            if (!c) continue;
            out += mark;
            spell(*c, out, readings);
            mark = '|';
        }
        out += ';';
        return;
    }
    out += std::to_string(static_cast<int>(n.kind));
    out += '(';
    if (n.keyword_id != KeywordId::Invalid) {
        out += 'k';
        out += std::to_string(static_cast<int>(n.keyword_id));
        out += ',';
    }
    if (n.punct_id != PunctuatorId::Invalid) {
        out += 'p';
        out += std::to_string(static_cast<int>(n.punct_id));
        out += ',';
    }
    if (!n.text.empty()) {
        out += 't';
        out += std::to_string(n.text.size());
        out += ':';
        out += n.text;
    }
    if (n.int_value != 0) {
        out += 'i';
        out += std::to_string(n.int_value);
        out += ',';
    }
    if (n.float_value != 0.0) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &n.float_value, sizeof(bits));
        out += 'f';
        out += std::to_string(bits);
        out += ',';
    }
    if (!n.ud_suffix.empty()) {
        out += 'u';
        out += std::to_string(n.ud_suffix.size());
        out += ':';
        out += n.ud_suffix;
    }
    if (n.type_modifiers != 0) {
        out += 'm';
        out += std::to_string(static_cast<int>(n.type_modifiers));
        out += ',';
    }
    const unsigned flags = (n.is_pack ? 1u : 0u) | (n.is_defaulted ? 2u : 0u)
                           | (n.is_noexcept ? 4u : 0u) | (n.is_final ? 8u : 0u)
                           | (n.is_pure_virtual ? 16u : 0u)
                           | (n.is_deleted ? 32u : 0u)
                           | (n.is_destructor_name ? 64u : 0u);
    if (flags != 0) {
        out += 'b';
        out += std::to_string(flags);
        out += ',';
    }
    if (!n.deleted_reason.empty()) {
        out += 'r';
        out += std::to_string(n.deleted_reason.size());
        out += ':';
        out += n.deleted_reason;
    }
    for (const NodePtr& c : n.children) {
        if (c) {
            spell(*c, out, readings);
        } else {
            out += '~';
        }
    }
    out += ')';
}

std::string spell(const Node& n, Readings readings = Readings::First) {
    std::string out;
    spell(n, out, readings);
    return out;
}

// The end of the kind and the payload of the node spelled at `i`: its first
// child, or the `)`.
std::size_t payload_end(std::string_view s, std::size_t i) {
    while (s[i] != '(') ++i;
    ++i;
    while (s[i] >= 'a' && s[i] <= 'z') {
        const char field = s[i++];
        std::size_t n = 0;
        for (; (s[i] >= '0' && s[i] <= '9') || s[i] == '-'; ++i)
            if (s[i] != '-') n = n * 10 + static_cast<std::size_t>(s[i] - '0');
        if (field == 't' || field == 'u' || field == 'r') i += 1 + n;   // `:` and the text
        // (a comma ends a number: the next child begins with digits)
        if (s[i] == ',') ++i;
    }
    return i;
}

std::size_t node_end(std::string_view s, std::size_t i) {
    if (s[i] == '~') return i + 1;
    if (s[i] == '?') {
        while (s[i] != ';') i = node_end(s, i + 1);
        return i + 1;
    }
    i = payload_end(s, i);
    while (s[i] != ')') i = node_end(s, i);
    return i + 1;
}

// Do the nodes spelled at `i` and `j` have a reading in common?
bool same_reading(std::string_view a, std::size_t i, std::string_view b, std::size_t j) {
    const std::size_t a_end = node_end(a, i), b_end = node_end(b, j);
    if (a.substr(i, a_end - i) == b.substr(j, b_end - j)) return true;
    if (a[i] == '?') {
        for (; a[i] != ';'; i = node_end(a, i + 1))
            if (same_reading(a, i + 1, b, j)) return true;
        return false;
    }
    if (b[j] == '?') return same_reading(b, j, a, i);
    if (a[i] == '~' || b[j] == '~') return false;
    const std::size_t a_child = payload_end(a, i), b_child = payload_end(b, j);
    if (a.substr(i, a_child - i) != b.substr(j, b_child - j)) return false;
    i = a_child;
    j = b_child;
    while (a[i] != ')' && b[j] != ')') {
        if (!same_reading(a, i, b, j)) return false;
        i = node_end(a, i);
        j = node_end(b, j);
    }
    return a[i] == b[j];
}

// Are two definitions, spelled with all readings, the same tokens?
bool same_definition(const std::string& a, const std::string& b) {
    if (a == b) return true;
    const auto ambiguous = [](const std::string& s) { return s.find('?') != std::string::npos; };
    return (ambiguous(a) || ambiguous(b)) && same_reading(a, 0, b, 0);
}

// Last NameRef text in the subtree — the human name for the diagnostic
// (`K::m` names m, matching validate_redefinitions' bare-NameRef style).
// Template arguments are skipped: the entity a specialization defines is
// `X`, not the last name mentioned inside its argument list (`X<T*>`
// would otherwise diagnose as 'T').
std::string_view last_name_ref(const Node& n) {
    std::string_view found;
    if (n.kind == NodeKind::NameRef && !n.text.empty()) found = n.text;
    for (const NodePtr& c : n.children) {
        if (!c || c->kind == NodeKind::TemplateArgList) continue;
        std::string_view inner = last_name_ref(*c);
        if (!inner.empty()) found = inner;
    }
    return found;
}

using ast_helpers::child_at;   // #1052 D1 — one definition

bool has_child_of_kind(const Node& n, NodeKind k) {
    for (const NodePtr& c : n.children) {
        if (c && c->kind == k) return true;
    }
    return false;
}

// How the merge treats one top-level (or namespace-member) node.
struct Entity {
    enum class Bucket {
        Passthrough,  // declarations, TU-locals, unrecognised shapes
        KeyedDef,     // functions / classes / variables: identity key
        Opaque,       // enums / aliases / typedefs / concepts: spelling key
    };
    Bucket bucket = Bucket::Passthrough;
    std::string key;       // KeyedDef: scope + identity; Opaque: spelling
    std::string spelling;  // KeyedDef: full subtree spelling
    const Node* diag_node = nullptr;
    std::string name;
    // D7 — set for an alias/typedef in the Opaque bucket: dedup asks
    // `alias_decls_equivalent` about this node instead of comparing
    // the declaration's raw spelling.
    const Node* alias_node = nullptr;
    bool declares_function = false;   // without a body
};

// Spell every direct child except the listed kinds — the definition's
// "identity" part (name, parameters, template head) without its body.
void spell_children_except(const Node& n, std::string& out, NodeKind skip1,
                           NodeKind skip2 = NodeKind::Root) {
    for (const NodePtr& c : n.children) {
        if (!c) {
            out += '~';
            continue;
        }
        if (c->kind == skip1 || c->kind == skip2) continue;
        spell(*c, out);
    }
}

// `want_spelling` is false on the merge walk, which only needs the key:
// whether a definition is dropped depends solely on whether an earlier
// TU contributed the same key, and the full-subtree spelling (the
// expensive part) was already recorded by the observe walk.
Entity classify(const Node& top, const std::string& path,
                bool want_spelling, const ast_helpers::AliasCvFn* alias_cv) {
    Entity e;
    const Node* cur = &top;
    bool is_extern = false;
    bool is_inline = false;
    bool is_constexpr = false;
    bool templated = false;
    std::string head;  // spelled modifier keywords + template heads
    // Peel DeclModifierList and TemplateDecl wrappers (in any nesting
    // order); their non-decl children become part of the identity key so
    // `template <class T>` overloads keyed apart from non-templates.
    while (true) {
        if (cur->kind == NodeKind::DeclModifierList) {
            if (cur->children.empty()) return e;
            for (std::size_t i = 0; i + 1 < cur->children.size(); ++i) {
                const Node* m = cur->children[i].get();
                if (!m) continue;
                if (m->keyword_id == KeywordId::Static
                    || m->keyword_id == KeywordId::Friend) {
                    return e;  // TU-local / non-defining: passthrough
                }
                if (m->keyword_id == KeywordId::Extern) is_extern = true;
                if (m->keyword_id == KeywordId::Inline) is_inline = true;
                if (m->keyword_id == KeywordId::Constexpr) {
                    is_constexpr = true;
                }
                spell(*m, head);
            }
            const Node* inner = cur->children.back().get();
            if (!inner) return e;
            cur = inner;
            continue;
        }
        if (cur->kind == NodeKind::TemplateDecl) {
            const Node* wrapped = template_wrapped_decl(*cur);
            if (!wrapped) return e;
            templated = true;
            for (const NodePtr& c : cur->children) {
                if (!c || c.get() == wrapped) continue;
                // `template <class T> static int f(T)`: each TU has its own, whatever the text.
                if (c->kind == NodeKind::DeclModifierList
                    && std::any_of(c->children.begin(), c->children.end(), [](const NodePtr& m) {
                           return m && m->kind == NodeKind::TokenKw && m->keyword_id == KeywordId::Static; })) return e;
                spell(*c, head);
            }
            cur = wrapped;
            continue;
        }
        break;
    }

    auto keyed = [&](const char* tag, std::string identity) {
        e.bucket = Entity::Bucket::KeyedDef;
        e.key = path;
        e.key += tag;
        e.key += head;
        e.key += identity;
        if (want_spelling) e.spelling = spell(top, Readings::All);
        e.diag_node = cur;
    };

    switch (cur->kind) {
        case NodeKind::FuncDef: {
            std::string id;
            spell_children_except(*cur, id, NodeKind::Block);
            keyed("fn:", std::move(id));
            const Node* name = child_at(*cur, 1);
            if (name) e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::CtorDef: {
            std::string id;
            spell_children_except(*cur, id, NodeKind::Block,
                                  NodeKind::MemInitList);
            keyed("ctor:", std::move(id));
            const Node* name = child_at(*cur, 0);
            if (name) e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::DtorDef: {
            std::string id;
            spell_children_except(*cur, id, NodeKind::Block);
            keyed("dtor:", std::move(id));
            const Node* name = child_at(*cur, 0);
            if (name) e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::ClassDecl: {
            // A body-less head is a forward declaration. It can never
            // CONFLICT (re-declaring a class is a no-op in C++), but it
            // must still DEDUP: #1467 — every TU that includes the same
            // header contributed its own `struct Node;` /
            // `template<class,class> class basic_ostream;`, and
            // `ir::Lowerer::collect_classes` builds one `ir::Class` per
            // ClassDecl node, so N TUs sharing a header produced N
            // extra `ir::Class`es for ONE program-wide entity. A
            // reference typed by one of them bound to an object of
            // another is "unrelated" to #1409's refusal — the IR is
            // wrong, not the refusal. So a forward declaration goes in
            // the OPAQUE bucket, keyed on its own full spelling: an
            // exact duplicate an earlier TU already contributed is
            // dropped, anything that spells differently stays, and
            // nothing here ever diagnoses. The key tag is distinct from
            // the definition's `class:`, so a TU holding the definition
            // and another holding only the forward declaration keep
            // both, exactly as a single TU would.
            if (!has_child_of_kind(*cur, NodeKind::ClassBody)) {
                e.bucket = Entity::Bucket::Opaque;
                e.key = path;
                e.key += "opaque-fwd-class:";
                e.key += spell(top);
                const Node* fname = child_at(*cur, 0);
                if (fname) e.name = std::string(last_name_ref(*fname));
                return e;
            }
            const Node* name = child_at(*cur, 0);
            if (!name) return e;
            keyed("class:", spell(*name));
            e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::VarDecl: {
            // `extern int x;` (no initializer) only declares.
            if (is_extern && cur->children.size() < 3) return e;
            // [basic.link]/3.2 — a non-inline, non-extern `const` /
            // `constexpr` variable has INTERNAL linkage: every TU that
            // writes it (a header's `const int K = 3;` included twice)
            // has its OWN object, and another TU's `const int K = 9;` is
            // not a redefinition. TU-local like `static` above: never
            // merged, never diagnosed — scope building tags each copy
            // with its TU (`register_var_decl`). #2879 — a `const` that
            // arrives through an alias this TU declared (`typedef const
            // int CI; CI TC = 2;`) counts too (`alias_cv`).
            if (!templated
                && ast_helpers::const_gives_internal_linkage(
                       *cur, is_constexpr, is_extern, is_inline, alias_cv)) {
                return e;
            }
            const Node* declarator = child_at(*cur, 1);
            if (!declarator) return e;
            keyed("var:", spell(*declarator));
            e.name = std::string(last_name_ref(*declarator));
            break;
        }
        case NodeKind::UsingAliasDecl:
        case NodeKind::TypedefDecl: {
            // D7 — an alias keys on scope+NAME and dedups structurally
            // (`alias_decls_equivalent`), not on the declaration's raw
            // spelling: the two spellings of one type used to be two
            // entities. A mismatch still never diagnoses here — the
            // conflicting-type case is left to the resolver, exactly as
            // the textual key left it.
            const Node* nm = ast_helpers::alias_name_of(*cur);
            if (!nm) return e;
            e.bucket = Entity::Bucket::Opaque;
            e.alias_node = cur;
            e.key = path;
            e.key += "opaque-alias:";
            // `head` holds the TemplateDecl's non-wrapped children (the
            // parameter list) when the alias is an alias TEMPLATE, so
            // `template<class T> using A = X<T>;` and
            // `template<class T, class U> using A = X<T>;` do not share
            // a key — `alias_decls_equivalent` compares TARGETS only and
            // would call those two equivalent (round-2 review, minor).
            e.key += head;
            e.key += last_name_ref(*nm);
            e.name = std::string(last_name_ref(*nm));
            break;
        }
        case NodeKind::FuncDecl:
        case NodeKind::DeductionGuide: {
            // A function declaration, like a forward declaration of a
            // class, never conflicts; the same one from the same header in
            // every TU is one ([basic.def]/1). Kept, each would lengthen
            // every candidate list of its name by the number of TUs.
            e.bucket = Entity::Bucket::Opaque;
            e.key = path;
            e.key += "opaque-fn:";
            e.key += spell(top);
            const Node* name = child_at(*cur, cur->kind == NodeKind::FuncDecl ? 1 : 0);
            if (name) e.name = std::string(last_name_ref(*name));
            e.declares_function = cur->kind == NodeKind::FuncDecl;
            break;
        }
        case NodeKind::EnumDecl:
        case NodeKind::ConceptDecl: {
            // The parse tree can't reliably split declaration from
            // definition here (`enum class E : int;` vs an empty enum),
            // so only exact duplicates dedup, and a mismatch never
            // diagnoses.
            e.bucket = Entity::Bucket::Opaque;
            e.key = path;
            e.key += "opaque:";
            e.key += spell(top);
            break;
        }
        default:
            break;
    }
    if (e.bucket == Entity::Bucket::KeyedDef && e.name.empty()) {
        e.name = "?";
    }
    return e;
}

// #2879 — the type name a namespace-scope node `top` (classified as `e`)
// declares, for `ProgramMerger::tu_type_names_`: a plain alias records
// its target's `linkage_cv_bits` (an alias of an alias through
// `alias_cv`); an alias template, a class, an enumeration, a
// using-declaration or anything else that declares the name records 0,
// because it HIDES an outer alias of that name. A using-directive sets
// `*directive` (its names cannot be placed by this walk). `name` stays
// empty when nothing is recorded.
void tu_type_name_of(const Node& top, const Entity& e,
                     const ast_helpers::AliasCvFn& alias_cv,
                     std::string& name, unsigned& bits, bool& directive) {
    const Node* n = &top;
    while (n->kind == NodeKind::DeclModifierList && !n->children.empty()
           && n->children.back()) {
        n = n->children.back().get();
    }
    bits = 0;
    if (n->kind == NodeKind::UsingDirective) {
        directive = true;
        return;
    }
    if (e.alias_node && e.alias_node == n && !e.name.empty()) {
        name = e.name;
        bits = ast_helpers::linkage_cv_bits(
            ast_helpers::alias_target_of(*e.alias_node), &alias_cv);
    } else if (n->kind == NodeKind::EnumDecl || n->kind == NodeKind::UsingDecl) {
        if (const Node* nm = child_at(*n, 0)) {
            if (nm->kind == NodeKind::NameRef
                || nm->kind == NodeKind::QualifiedName) {
                name = std::string(last_name_ref(*nm));
            }
        }
    } else if (!e.name.empty() && e.name != "?") {
        name = e.name;
    }
}

// A named namespace's body scope, or null (anonymous namespaces are
// TU-local: their contents must never merge across TUs).
Node* named_namespace_body(Node& n, std::string_view& name_out) {
    if (n.kind != NodeKind::NamespaceDecl) return nullptr;
    const Node* name = child_at(n, 0);
    if (!name || name->kind != NodeKind::NameRef || name->text.empty()) {
        return nullptr;
    }
    for (const NodePtr& c : n.children) {
        if (c && c->kind == NodeKind::NamespaceBody) {
            name_out = name->text;
            return c.get();
        }
    }
    return nullptr;
}

}  // namespace

void ProgramMerger::walk_scope(Node& scope, const std::string& path,
                               Mode mode) {
    const bool merging = mode == Mode::Merge;
    ChildList kept;
    if (merging) kept.reserve(scope.children.size());
    for (NodePtr& child : scope.children) {
        if (!child) {
            if (merging) kept.push_back(std::move(child));
            continue;
        }
        std::string_view ns_name;
        if (Node* body = named_namespace_body(*child, ns_name)) {
            std::string inner_path = path;
            inner_path += ns_name;
            inner_path += "::";
            walk_scope(*body, inner_path, mode);
            if (merging) kept.push_back(std::move(child));
            continue;
        }
        // #2879 — a bare type name in a variable's declared type is the
        // alias THIS TU declared under that name so far, if any.
        const ast_helpers::AliasCvFn alias_cv =
            [this, &path](const Node& n) { return alias_cv_at(path, n.text); };
        Entity e = classify(*child, path, /*want_spelling=*/!merging,
                            &alias_cv);
        {
            std::string tname;
            unsigned bits = 0;
            tu_type_name_of(*child, e, alias_cv, tname, bits,
                            tu_saw_using_directive_);
            if (!tname.empty()) tu_type_names_[path + tname] = bits;
        }
        bool drop = false;
        switch (e.bucket) {
            case Entity::Bucket::Passthrough:
                break;
            case Entity::Bucket::KeyedDef: {
                if (merging) {
                    // Drop what an EARLIER TU already contributed under
                    // this key; a TU never dedups against itself, so a
                    // key this TU is the first to hold stays put (that
                    // includes several differing definitions of one key
                    // within this one TU).
                    auto it = defs_.find(e.key);
                    drop = it != defs_.end()
                           && it->second.occurrences.front().tu < cur_tu_;
                    if (drop) note_drop(it->second.first_node, path, e.name);
                    break;
                }
                KeyRecord& rec = defs_[std::move(e.key)];
                if (rec.occurrences.empty()) rec.first_node = child.get();
                std::uint32_t idx = 0;
                while (idx < rec.spellings.size()
                       && !same_definition(rec.spellings[idx], e.spelling)) {
                    ++idx;
                }
                if (idx == rec.spellings.size()) {
                    rec.spellings.push_back(std::move(e.spelling));
                }
                if (rec.occurrences.empty()) rec.name = std::move(e.name);
                Occurrence occ;
                occ.tu = cur_tu_;
                occ.spelling = idx;
                DiagnosticLocation loc = loc_of(*e.diag_node);
                occ.line = loc.line;
                occ.column = loc.column;
                rec.occurrences.push_back(occ);
                break;
            }
            case Entity::Bucket::Opaque: {
                if (e.alias_node) {
                    // D7 — one predicate for both dedups.
                    auto it = opaque_alias_.find(e.key);
                    const AliasRec* same = nullptr;
                    if (it != opaque_alias_.end()) {
                        for (const AliasRec& r : it->second) {
                            if (r.decl
                                && alias_decls_equivalent(*r.decl,
                                                          *e.alias_node)) {
                                same = &r;
                                break;
                            }
                        }
                    }
                    if (merging) {
                        drop = same && same->tu < cur_tu_;
                        if (drop) note_drop(same->first_node, path, e.name);
                        break;
                    }
                    if (!same) {
                        opaque_alias_[std::move(e.key)].push_back(
                            AliasRec{cur_tu_, e.alias_node, child.get()});
                    }
                    break;
                }
                if (merging) {
                    auto it = opaque_.find(e.key);
                    drop = it != opaque_.end() && it->second.tu < cur_tu_ 
                           && !(e.declares_function && used_before(e.name));
                    if (drop) note_drop(it->second.first_node, path, e.name);
                    break;
                }
                opaque_.emplace(std::move(e.key),
                                OpaqueRec{cur_tu_, child.get()});
                break;
            }
        }
        if (merging && !drop) {
            unread_.push_back(child.get());
            kept.push_back(std::move(child));
        }
    }
    if (merging) scope.children = std::move(kept);
}

namespace {
// The nodes a Declaration may be registered from: the entity node, its
// modifier / template wrappers, its declarator and name, an enum's
// enumerators. Bodies are skipped — what they declare is not at
// namespace scope.
void mark_declaring_nodes(const Node* n, int depth, std::uint32_t group,
                          SharedNodeTus& out) {
    if (!n) return;
    out.group.emplace(n, group);
    if (depth == 0) return;
    for (const NodePtr& c : n->children) {
        if (!c || c->kind == NodeKind::ClassBody || c->kind == NodeKind::Block
            || c->kind == NodeKind::NamespaceBody) {
            continue;
        }
        mark_declaring_nodes(c.get(), depth - 1, group, out);
    }
}
}  // namespace

// `int f(int); int g() { return f(1L); } int f(long);`: where the function is declared counts in this unit, and that is
// lost with the declaration. (What was dropped in front of it needs no look: its names mean what they mean in the unit
// that it is kept from.)
bool ProgramMerger::used_before(std::string_view name) {
    const auto read = [this](auto&& self, const Node& n) -> void {
        if (n.kind == NodeKind::NameRef) used_names_.insert(n.text);
        for (const auto& c : n.children)
            if (c) self(self, *c);
    };
    for (const Node* n : unread_) read(read, *n);
    unread_.clear();
    return used_names_.count(name) != 0;
}

// #1779 / #1759 — TU `cur_tu_` defined this entity too; its copy is being
// dropped in favour of `kept`, so the declarations `kept` registers are
// this TU's as well — and ONLY this TU's and the TUs that held `kept` or
// another dropped copy: a TU whose source never contained the entity
// does not declare its names.
void ProgramMerger::note_drop(const Node* kept, const std::string& path,
                              std::string_view name) {
    const std::uint32_t tu = cur_tu_ + 1;  // `stamp_tu_index` is 1-based
    if (kept) {
        auto it = shared_nodes.group.find(kept);
        std::uint32_t group = 0;
        if (it == shared_nodes.group.end()) {
            group = static_cast<std::uint32_t>(shared_nodes.dropped.size());
            shared_nodes.dropped.emplace_back();
            mark_declaring_nodes(kept, 3, group, shared_nodes);
        } else {
            group = it->second;
        }
        std::vector<std::uint32_t>& g = shared_nodes.dropped[group];
        // TUs merge in ascending order, so a repeat is always the last.
        if (g.empty() || g.back() != tu) g.push_back(tu);
    }
    if (name.empty() || name == "?") return;
    std::vector<std::uint32_t>& tus = dropped_names[path + std::string(name)];
    if (std::find(tus.begin(), tus.end(), tu) == tus.end()) tus.push_back(tu);
}

// #2879 — [basic.link]/3.2 with a `const` that arrives through a
// typedef-name: the `ast_helpers::linkage_cv_bits` of the alias a bare
// type name `name` used at namespace `path` denotes, looked up in THIS
// TU's namespace-scope declarations seen so far, innermost namespace
// first. A nearer declaration of the name that is no alias hides an
// outer alias and answers 0 (`tu_type_name_of`); every name answers 0
// once the TU has a using-directive, whose names this walk cannot place.
// 0 is the shape test's own answer: external linkage, as before.
unsigned ProgramMerger::alias_cv_at(const std::string& path,
                                    std::string_view name) const {
    if (name.empty() || tu_saw_using_directive_) return 0;
    std::string scope = path;
    while (true) {
        auto it = tu_type_names_.find(scope + std::string(name));
        if (it != tu_type_names_.end()) return it->second;
        if (scope.size() < 2) return 0;
        scope.resize(scope.size() - 2);   // the trailing "::"
        const std::size_t cut = scope.rfind("::");
        scope.resize(cut == std::string::npos ? 0 : cut + 2);
    }
}

void ProgramMerger::observe(Node& tu_root, std::string_view tu_path) {
    cur_tu_ = static_cast<std::uint32_t>(tu_paths_.size());
    tu_type_names_.clear();
    tu_saw_using_directive_ = false;
    tu_paths_.emplace_back(tu_path);
    walk_scope(tu_root, "", Mode::Observe);
}

// One key is consistent when every TU that defines it defines the SAME
// SET of spellings — which is the header-shared case, and the only shape
// that can be an accident of which headers a TU happens to include. A
// spelling missing from some participant's set is a real disagreement
// about the entity, and is diagnosed ONCE for the key regardless of argv
// order (#800: the old walk judged each TU against the first TU's set as
// it merged, so the same conflict re-fired per remaining TU and vanished
// entirely when the TU with the larger set happened to come first).
void ProgramMerger::diagnose_conflicts() {
    struct Report {
        std::uint32_t tu = 0;
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        const std::string* name = nullptr;
    };
    std::vector<Report> reports;
    for (const auto& kv : defs_) {
        const KeyRecord& rec = kv.second;
        // One spelling for every TU: everybody agrees. This is the
        // overwhelming majority of keys, so it is the fast path.
        if (rec.spellings.size() < 2) continue;
        // How many distinct TUs hold each spelling, and how many
        // participate at all (occurrences are TU-ascending).
        std::vector<std::uint32_t> tus_with(rec.spellings.size(), 0);
        std::vector<std::uint32_t> last_tu(rec.spellings.size(), 0);
        std::vector<bool> seen(rec.spellings.size(), false);
        std::uint32_t participants = 0;
        std::uint32_t prev_tu = 0;
        bool first = true;
        for (const Occurrence& o : rec.occurrences) {
            if (first || o.tu != prev_tu) {
                ++participants;
                prev_tu = o.tu;
                first = false;
            }
            if (!seen[o.spelling] || last_tu[o.spelling] != o.tu) {
                seen[o.spelling] = true;
                last_tu[o.spelling] = o.tu;
                ++tus_with[o.spelling];
            }
        }
        // A spelling not present in EVERY participant is the divergence.
        // Report where a divergent spelling is INTRODUCED — the first
        // such introduction outside the key's own first TU, which is
        // "the redefinition is the later one" (the shape #481's
        // `--diag-paths` attribution pins), and the first TU itself when
        // every divergent spelling was already introduced there.
        const std::uint32_t first_tu = rec.occurrences.front().tu;
        std::vector<bool> introduced(rec.spellings.size(), false);
        const Occurrence* fallback = nullptr;
        const Occurrence* later = nullptr;
        for (const Occurrence& o : rec.occurrences) {
            if (introduced[o.spelling]) continue;
            introduced[o.spelling] = true;
            if (tus_with[o.spelling] == participants) continue;
            if (fallback == nullptr) fallback = &o;
            if (o.tu != first_tu) {
                later = &o;
                break;
            }
        }
        const Occurrence* pick = later != nullptr ? later : fallback;
        if (pick == nullptr) continue;  // every spelling is universal
        reports.push_back(Report{pick->tu, pick->line, pick->column,
                                 &rec.name});
    }
    // `defs_` is unordered; the emitted order must not be.
    std::sort(reports.begin(), reports.end(),
              [](const Report& a, const Report& b) {
                  if (a.tu != b.tu) return a.tu < b.tu;
                  if (a.line != b.line) return a.line < b.line;
                  if (a.column != b.column) return a.column < b.column;
                  return *a.name < *b.name;
              });
    for (const Report& r : reports) {
        DiagnosticLocation loc;
        loc.line = r.line;
        loc.column = r.column;
        // Empty unless --diag-paths, which keeps the `<unknown>`
        // rendering ~50 goldens pin (#481).
        if (diag_.paths_enabled()) loc.file = tu_paths_[r.tu];
        diag_.error(std::move(loc), "redefinition of '" + *r.name + "'");
    }
}

void ProgramMerger::merge_into(Node& program_root, Node& tu_root) {
    cur_tu_ = next_merge_tu_++;
    unread_.clear();
    used_names_.clear();
    tu_type_names_.clear();
    tu_saw_using_directive_ = false;
    walk_scope(tu_root, "", Mode::Merge);
    for (NodePtr& child : tu_root.children) {
        program_root.children.push_back(std::move(child));
    }
    tu_root.children.clear();
}

}  // namespace semantics
