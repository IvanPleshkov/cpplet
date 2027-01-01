#include "semantics/ast_layout.h"

#include <cstdint>
#include <memory>
#include <algorithm>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "parser/layout_attributes.h"
#include "semantics/adl.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"
#include "target/cxx_abi.h"

// #2300 T4 — see ast_layout.h. The description built here must be the one
// lower_type.cpp's `class_layout` builds from IR types for the same class
// (same bases in declaration order, same members, same anonymous member
// records, the same declaration facts (`class_decl_facts`) and the same
// dynamic-class rule), so the two callers of the engine agree.
namespace semantics {

// One class (or anonymous member record) as the engine sees it, with what
// `__builtin_offsetof` needs to walk a designator through it.
struct AstRecord {
    target::RecordShape shape;
    target::RecordLayout layout;
    struct Member {
        std::string_view name;          // empty: an anonymous member
        const Node* type = nullptr;     // the declared type node
        const Scope* scope = nullptr;   // where its names are looked up
        const AstRecord* anon = nullptr;
        bool is_bit_field = false;
    };
    std::vector<Member> members;                // parallel to shape.fields
    std::vector<const AstRecord*> base_records; // parallel to shape.bases
    std::vector<std::unique_ptr<AstRecord>> anon;
};

class AstLayoutCache {
public:
    std::unordered_map<const Declaration*, std::unique_ptr<AstRecord>> done;
    std::unordered_set<const Declaration*> active;
};

}  // namespace semantics

semantics::AstLayoutCache& SymbolTable::ast_layout_cache() const {
    if (!ast_layout_cache_)
        ast_layout_cache_ = std::make_shared<semantics::AstLayoutCache>();
    return *ast_layout_cache_;
}

namespace semantics {

const Declaration* canonical_class_decl(const Declaration* d) {
    if (!d) return nullptr;
    if (d->introduced_scope) return d;
    if (!d->owning_scope) return d;
    if (const auto* bucket = d->owning_scope->find_direct(d->name)) {
        for (Declaration* other : *bucket) {
            if (other == d) continue;
            if (other->kind == d->kind && other->introduced_scope) {
                return other;
            }
        }
    }
    return d;
}

bool alignas_operand_names_type(const Node& a) {
    const Declaration* d = a.resolved_decl;
    if (!d && a.kind == NodeKind::QualifiedName && !a.children.empty()
        && a.children.back()) {
        d = a.children.back()->resolved_decl;
    }
    return a.kind == NodeKind::BuiltinType || a.kind == NodeKind::PointerType
           || a.kind == NodeKind::ArrayType || a.kind == NodeKind::QualifiedType
           || a.kind == NodeKind::ReferenceType
           || a.kind == NodeKind::MemberPointerType
           || a.kind == NodeKind::TemplateId
           || ((a.kind == NodeKind::NameRef || a.kind == NodeKind::QualifiedName)
               && d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias));
}

namespace {

constexpr int kMaxDepth = 24;

struct Ctx {
    SymbolTable& st;
    const target::TargetInfo& ti;
    const target::CXXABI& abi;
    AstLayoutCache& cache;
    // `ast_offsetof`: why the designator is ILL-FORMED (a bit-field, a
    // path through a reference member), left empty for "not known".
    std::string* ill_formed = nullptr;
    AstLayoutRefusal* refusal = nullptr;
};

struct SizeAlign {
    std::int64_t size = -1;
    std::int64_t align = -1;
    std::int64_t scalar_size = -1;   // of an arithmetic type or an enumeration, or of such an element
};

SizeAlign object_layout(const target::TypeShape& ts, Ctx& c);

const AstRecord* class_record(const Declaration* d, Ctx& c, int depth);

// A constant the description needs (an array bound, a bit-field width, an
// `alignas` argument), through the ONE folder; nullopt when it does not
// fold.
std::optional<std::int64_t> constant_of(const Node& e, const Scope* scope,
                                        Ctx& c) {
    if (e.kind == NodeKind::IntegerLit) return e.int_value;
    return nttp_value(e, c.ti, [&](const Node& query)
                                      -> std::optional<std::int64_t> {
        // These queries share the cache's active-record guard with the
        // surrounding description, so a recursive/incomplete layout is
        // still unknown rather than an invented zero-sized record.
        return ast_sizeof_query(query, c.st, scope);
    });
}

const Declaration* pinned_decl(const Node& t) {
    const Declaration* d = t.resolved_decl;
    if (!d && t.kind == NodeKind::QualifiedName && !t.children.empty()
        && t.children.back()) {
        d = t.children.back()->resolved_decl;
    }
    return d;
}

// The engine's description of a member's type. False when the AST does
// not say exactly what it is.
bool type_shape(const Node& t, const Scope* scope, Ctx& c, int depth,
                target::TypeShape& out, const AstRecord** rec_out = nullptr) {
    using K = target::TypeShape::Kind;
    if (depth > kMaxDepth) return false;
    switch (t.kind) {
        case NodeKind::QualifiedType:
            return !t.children.empty() && t.children[0]
                   && type_shape(*t.children[0], scope, c, depth + 1, out,
                                 rec_out);
        case NodeKind::ReferenceType:
            // A reference member occupies a data pointer.
            out = target::TypeShape{};
            out.kind = K::Pointer;
            out.space = target::AddressSpace::Data;
            return true;
        case NodeKind::PointerType: {
            out = target::TypeShape{};
            out.kind = K::Pointer;
            const Node* pe = t.children.empty() ? nullptr : t.children[0].get();
            out.space = pe && pe->kind == NodeKind::FunctionType
                            ? target::AddressSpace::Code
                            : target::AddressSpace::Data;
            return true;
        }
        case NodeKind::MemberPointerType: {
            if (t.children.empty() || !t.children[0]) return false;
            out = target::TypeShape{};
            out.kind = K::MemberPointer;
            out.member_kind = t.children[0]->kind == NodeKind::FunctionType
                                  ? target::MemberKind::Function
                                  : target::MemberKind::Data;
            return true;
        }
        case NodeKind::DecltypeExpr: {
            NodePtr denoted = infer_decltype_type(t, c.st, scope, c.st.instance_registry());
            return denoted && type_shape(*denoted, scope, c, depth + 1,
                                         out, rec_out);
        }
        case NodeKind::BuiltinType: {
            out = target::TypeShape{};
            if (const std::optional<target::IntKind> k = int_kind_of(t)) {
                out.kind = K::Int;
                out.int_kind = *k;
                return true;
            }
            if (const std::optional<target::FloatKind> f = float_kind_of(t, c.ti)) {
                out.kind = K::Float;
                out.float_kind = *f;
                return true;
            }
            if (t.keyword_id == KeywordId::Nullptr) {
                out.kind = K::Pointer;
                out.is_nullptr = true;
                return true;
            }
            return false;
        }
        case NodeKind::ArrayType: {
            if (t.children.size() < 2 || !t.children[0] || !t.children[1])
                return false;
            const std::optional<std::int64_t> n = constant_of(*t.children[1], scope, c);
            if (!n || *n < 0) return false;
            if (!type_shape(*t.children[0], scope, c, depth + 1, out, rec_out))
                return false;
            const std::uint64_t inner = out.is_array ? out.array_count : 1;
            out.is_array = true;
            out.array_count = inner * static_cast<std::uint64_t>(*n);
            return true;
        }
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId: {
            if (const Declaration* d = pinned_decl(t)) {
                if (d->kind == DeclKind::TemplateParam) return false;
                if (d->ast_node && !d->is_template) {
                    if (const Node* a = ast_helpers::alias_target_of(*d->ast_node))
                        return type_shape(*a,
                                          d->owning_scope ? d->owning_scope
                                                          : scope,
                                          c, depth + 1, out, rec_out);
                    if (d->ast_node->kind == NodeKind::EnumDecl) {
                        NodePtr storage;
                        const Node* u =
                            enum_underlying_type(*d->ast_node, storage, c.ti);
                        return u && type_shape(*u,
                                               d->owning_scope ? d->owning_scope
                                                               : scope,
                                               c, depth + 1, out, rec_out);
                    }
                }
            }
            // A specialization chosen while an argument has no value yet is a guess.
            const long guesses = undecided_alias_pick_count();
            NodePtr hold;
            if (const Node& denoted = reduced_alias_with_arguments(t, c.st, hold);
                hold && undecided_alias_pick_count() == guesses && !names_alias_with_arguments(denoted))
                return type_shape(denoted, scope, c, depth + 1, out, rec_out);
            const Declaration* cls = canonical_class_decl(
                class_decl_for_type(t, c.st, scope, /*registry=*/nullptr));
            const AstRecord* r = class_record(cls, c, depth + 1);
            if (!r && (!cls || cls->is_template))
                r = class_record(class_instance_for_layout(t, c.st), c, depth + 1);
            // Outside of the passes that make instances for a layout: one that exists.
            if (!r && !cls && c.st.instance_registry()) {
                cls = canonical_class_decl(class_decl_for_type(t, c.st, scope, c.st.instance_registry()));
                if (cls && !cls->is_template) r = class_record(cls, c, depth + 1);
            }
            if (!r) return false;
            out = target::TypeShape{};
            out.kind = K::Record;
            out.record = &r->shape;
            out.record_layout = &r->layout;
            if (rec_out) *rec_out = r;
            return true;
        }
        default:
            return false;
    }
}

// `alignas(…)`: the argument list is the node after the keyword (a
// member's DeclModifierList) or the keyword's child (a class head), read
// by the ONE reader (`read_alignas`, ast_layout.h) with this describer's
// answers for a type operand and a constant.
std::optional<std::int64_t> alignas_of(const Node& paren, const Scope* scope,
                                       Ctx& c, int depth) {
    (void)depth;
    return read_alignas(
        paren,
        [&](const Node& t) { return ast_alignof(t, c.st, scope); },
        [&](const Node& e) { return constant_of(e, scope, c); });
}

// One member of a class body, peeled of its DeclModifierList wrappers.
struct MemberDecl {
    const Node* decl = nullptr;
    bool is_static = false;
    bool is_virtual = false;      // a virtual function / destructor
    bool no_unique_address = false;
    bool alignas_unknown = false;
    bool packed = false;
    std::int64_t align_req = 0;
};

MemberDecl peel_member_decl(const Node* m, const Scope* scope, Ctx& c,
                            int depth) {
    MemberDecl out;
    while (m && m->kind == NodeKind::DeclModifierList) {
        for (std::size_t k = 0; k < m->children.size(); ++k) {
            const Node* mk = m->children[k].get();
            if (!mk) continue;
            if (mk->kind == NodeKind::TokenKw) {
                switch (mk->keyword_id) {
                    case KeywordId::Static: case KeywordId::ThreadLocal:
                    case KeywordId::Constexpr: case KeywordId::Inline:
                    case KeywordId::Friend: case KeywordId::Typedef:
                        out.is_static = true;
                        break;
                    case KeywordId::Virtual:
                        out.is_virtual = true;
                        break;
                    case KeywordId::Alignas: {
                        const Node* arg = k + 1 < m->children.size()
                                              ? m->children[k + 1].get()
                                              : nullptr;
                        const std::optional<std::int64_t> a =
                            arg ? alignas_of(*arg, scope, c, depth) : std::nullopt;
                        if (!a) out.alignas_unknown = true;
                        else if (*a > out.align_req) out.align_req = *a;
                        break;
                    }
                    default:
                        break;
                }
            } else if (mk->kind == NodeKind::AttributeList) {
                // One that the engine does not model gives no layout (review N1).
                LayoutAttributes attributes;
                read_layout_attributes(*mk, attributes);
                out.packed = out.packed || attributes.packed;
                out.alignas_unknown = out.alignas_unknown || attributes.unmodelled;
                for (const NodePtr& operand : attributes.aligned) {
                    const std::optional<std::int64_t> a = alignas_of(*operand, scope, c, depth);
                    if (!a) out.alignas_unknown = true;
                    else out.align_req = std::max(out.align_req, *a);
                }
                for (const auto& at : mk->children) {
                    if (at && at->kind == NodeKind::NameRef
                        && at->text == "no_unique_address") {
                        out.no_unique_address = true;
                    }
                }
            }
        }
        m = m->children.empty() ? nullptr : m->children.back().get();
    }
    out.decl = m;
    return out;
}

// `struct alignas(8) { … };`, an anonymous member record: not modelled.
bool has_own_alignment(const Node& record) { return record.has_alignment_spec || record.unmodelled_layout_attribute; }

bool is_anonymous_member(const Node& m) {
    return m.kind == NodeKind::ClassDecl && !m.children.empty()
           && m.children.front()
           && m.children.front()->kind == NodeKind::ClassBody;
}

// Describe a class body's members into `r` (the class itself, or one of
// its anonymous member records). False when a member cannot be described.
bool describe_members(const Node& body, AstRecord& r, const Scope* scope,
                      Ctx& c, int depth, bool& has_virtual) {
    for (const auto& child : body.children) {
        if (!child) continue;
        const MemberDecl md = peel_member_decl(child.get(), scope, c, depth);
        if (md.is_virtual) has_virtual = true;
        const Node* m = md.decl;
        if (!m) continue;
        // An empty member declaration carries no storage, including a
        // semicolon after an inline member-function definition.
        if (m->kind == NodeKind::TokenPunct
            && m->punct_id == PunctuatorId::Semicolon) continue;
        switch (m->kind) {
            case NodeKind::FuncDef: case NodeKind::FuncDecl:
            case NodeKind::CtorDecl: case NodeKind::CtorDef:
            case NodeKind::DtorDecl: case NodeKind::DtorDef:
            case NodeKind::UsingAliasDecl: case NodeKind::TypedefDecl:
            case NodeKind::AccessSpec: case NodeKind::StaticAssertDecl:
            case NodeKind::EnumDecl:
            // A member TEMPLATE occupies no storage (#1909): a member
            // function / class template, or a variable template, which
            // at class scope is `static` ([temp.pre]/2).
            case NodeKind::TemplateDecl:
                continue;
            default:
                break;
        }
        if (m->kind == NodeKind::ClassDecl) {
            if (!is_anonymous_member(*m)) continue;   // a nested class type
            // [class.union.anon] (and the anonymous struct): a member
            // record of its own, whose members are members of the class.
            if (md.alignas_unknown || md.align_req || md.packed || has_own_alignment(*m)) return false;
            auto a = std::make_unique<AstRecord>();
            a->shape.is_union = m->keyword_id == KeywordId::Union;
            a->shape.packed = m->gnu_packed;
            bool inner_virtual = false;
            if (!describe_members(*m->children.front(), *a, scope, c, depth + 1,
                                  inner_virtual)
                || inner_virtual)
                return false;
            // An ordinary member, never potentially-overlapping: only its
            // size, alignment and empty subobjects are read (the IR's
            // `class_layout` describes it the same way, as a POD).
            a->layout = c.abi.layout(a->shape);
            if (!a->layout.valid) return false;
            target::FieldShape fs;
            fs.type.kind = target::TypeShape::Kind::Record;
            fs.type.record = &a->shape;
            fs.type.record_layout = &a->layout;
            r.shape.fields.push_back(fs);
            AstRecord::Member mem;
            mem.anon = a.get();
            r.members.push_back(mem);
            r.anon.push_back(std::move(a));
            continue;
        }
        if (m->kind != NodeKind::VarDecl && m->kind != NodeKind::BitFieldDecl
            && m->kind != NodeKind::FieldDecl) {
            return false;                          // not understood
        }
        if (md.is_static) continue;
        if (md.alignas_unknown) {
            if (c.refusal) *c.refusal = {AstLayoutRefusal::Unsupported, "class layout is not modelled: member layout attribute or invalid alignas"};
            return false;
        }
        if (m->children.empty() || !m->children[0]) return false;
        target::FieldShape fs;
        AstRecord::Member mem;
        mem.type = m->children[0].get();
        mem.scope = scope;
        if (!type_shape(*m->children[0], scope, c, depth + 1, fs.type))
            return false;
        fs.no_unique_address = md.no_unique_address;
        fs.align_req = static_cast<std::uint64_t>(md.align_req);
        fs.packed = md.packed;
        // The type of the member is an alias with GNU's `aligned`, which may lower the alignment.
        const std::optional<std::int64_t> of_alias = alignment_of_alias(*m->children[0], [&](const Node& paren, const Scope* names) {
            return alignas_of(paren, names, c, depth); });
        if (!of_alias) return false;
        if (*of_alias > 0) {
            fs.packed = fs.packed || *of_alias < object_layout(fs.type, c).align;
            fs.align_req = std::max(fs.align_req, static_cast<std::uint64_t>(*of_alias));
        }
        if (m->kind == NodeKind::BitFieldDecl) {
            if (fs.align_req) return false;   // GNU's `aligned` on a bit-field
            // `[Type, Name, Width, Init?]`, or `[Type, Width]` unnamed —
            // whose width may be a NameRef (`int : N;`): the count tells.
            const bool named = m->children.size() >= 3 && m->children[1]
                               && m->children[1]->kind == NodeKind::NameRef;
            const Node* width = named ? (m->children.size() >= 3
                                             ? m->children[2].get() : nullptr)
                                      : (m->children.size() >= 2
                                             ? m->children[1].get() : nullptr);
            if (!width) return false;
            const std::optional<std::int64_t> w = constant_of(*width, scope, c);
            if (!w || *w < 0 || fs.type.is_array
                || fs.type.kind != target::TypeShape::Kind::Int)
                return false;
            fs.bit_width = static_cast<std::int32_t>(*w);
            fs.unnamed_bit_field = !named;
            if (named) mem.name = m->children[1]->text;
            mem.is_bit_field = true;
        } else {
            if (m->children.size() < 2 || !m->children[1]) return false;
            mem.name = m->children[1]->text;
        }
        r.shape.fields.push_back(fs);
        r.members.push_back(mem);
    }
    return true;
}

const AstRecord* class_record(const Declaration* d, Ctx& c, int depth) {
    if (!d || depth > kMaxDepth) return nullptr;
    auto it = c.cache.done.find(d);
    if (it != c.cache.done.end()) return it->second.get();
    if (d->kind != DeclKind::Type || d->is_template || !d->ast_node
        || d->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    if (c.cache.active.count(d)) return nullptr;   // contains itself
    const Node& cd = *d->ast_node;
    // A class-head GNU layout attribute the engine does not model
    // (`struct [[gnu::packed]] S`): no layout (review N1).
    if (cd.unmodelled_layout_attribute) {
        if (c.refusal) *c.refusal = {AstLayoutRefusal::Unsupported, "class layout is not modelled: layout attribute"};
        return nullptr;
    }
    const Node* body = nullptr;
    for (const auto& ch : cd.children) {
        if (ch && ch->kind == NodeKind::ClassBody) body = ch.get();
    }
    if (!body) {
        if (c.refusal) *c.refusal = {AstLayoutRefusal::Incomplete, "class layout is unavailable: incomplete class"};
        return nullptr;
    }
    // Members' own names are looked up from the class's scope (an
    // instance's members are spelled where it is filed).
    const Scope* mscope = d->introduced_scope ? d->introduced_scope
                                              : d->owning_scope;
    const Scope* bscope = d->owning_scope;
    c.cache.active.insert(d);
    auto r = std::make_unique<AstRecord>();
    bool ok = true;
    bool dynamic = false;
    r->shape.is_union = cd.keyword_id == KeywordId::Union;
    r->shape.packed = cd.gnu_packed;
    // The direct bases, in declaration order.
    auto add_base = [&](const Node& bs) {
        if (bs.children.empty() || !bs.children[0]) { ok = false; return; }
        target::TypeShape ts;
        const AstRecord* br = nullptr;
        if (!type_shape(*bs.children[0], bscope, c, depth + 1, ts, &br)
            || ts.kind != target::TypeShape::Kind::Record || ts.is_array || !br) {
            ok = false;
            return;
        }
        const bool virt = bs.int_value != 0;
        if (virt || br->shape.is_dynamic) dynamic = true;
        r->shape.bases.push_back(target::BaseShape{&br->shape, &br->layout, virt});
        r->base_records.push_back(br);
    };
    for (const auto& ch : cd.children) {
        if (!ok || !ch) continue;
        if (ch->kind == NodeKind::BaseSpec) {
            add_base(*ch);
        } else if (ch->kind == NodeKind::BaseSpecList) {
            for (const auto& bs : ch->children)
                if (ok && bs && bs->kind == NodeKind::BaseSpec) add_base(*bs);
        } else if (ch->kind == NodeKind::TokenKw
                   && ch->keyword_id == KeywordId::Alignas) {
            // The class-head `alignas(…)`: `(TokenKw alignas (paren))`.
            const std::optional<std::int64_t> a =
                ch->children.size() == 1 && ch->children[0]
                    ? alignas_of(*ch->children[0], bscope, c, depth)
                    : std::nullopt;
            if (!a) {
                if (c.refusal) *c.refusal = {AstLayoutRefusal::Unsupported, "class layout is unavailable: invalid or unevaluated alignas"};
                ok = false;
            }
            else if (static_cast<std::uint64_t>(*a) > r->shape.align_req)
                r->shape.align_req = static_cast<std::uint64_t>(*a);
        }
    }
    bool own_virtual = false;
    if (ok) ok = describe_members(*body, *r, mscope, c, depth, own_virtual);
    if (ok) {
        r->shape.is_dynamic = dynamic || own_virtual;
        // The declaration facts the ABI's "POD for the purpose of layout"
        // rule reads — the ONE statement of them the IR's
        // `Class::decl_facts` is stamped from too (review B1).
        r->shape.decl = class_decl_facts(d, c.st);
        r->layout = c.abi.layout(r->shape);
        ok = r->layout.valid;
        if (!ok && c.refusal) *c.refusal = {AstLayoutRefusal::Unsupported, "class layout is refused by the target ABI"};
    }
    c.cache.active.erase(d);
    if (!ok) return nullptr;
    const AstRecord* raw = r.get();
    c.cache.done.emplace(d, std::move(r));
    return raw;
}

// Peel the reference / cv wrappers [expr.sizeof]/2 and [expr.alignof]/3
// see through.
const Node* peel_ref_cv(const Node* t) {
    for (int hop = 0; t && hop < 8; ++hop) {
        if (t->kind != NodeKind::ReferenceType
            && t->kind != NodeKind::QualifiedType) break;
        t = t->children.empty() ? nullptr : t->children[0].get();
    }
    return t;
}

// sizeof / alignof of a complete object type described by `ts` (a scalar
// standalone: its own representation; a record: the engine's answer).
SizeAlign object_layout(const target::TypeShape& ts, Ctx& c) {
    using K = target::TypeShape::Kind;
    SizeAlign e;
    switch (ts.kind) {
        case K::Unknown: return {};
        case K::Int: {
            const target::ScalarRep r = c.ti.int_rep(ts.int_kind);
            if (!r.size) return {};
            e = {r.size, r.align, r.size};
            break;
        }
        case K::Float: {
            const target::ScalarRep r = c.ti.float_rep(ts.float_kind);
            if (!r.size) return {};
            e = {r.size, r.align, r.size};
            break;
        }
        case K::Pointer: {
            const target::ScalarRep r = c.ti.pointer_rep(ts.space);
            e = {r.size, r.align};
            break;
        }
        case K::MemberPointer: {
            const target::ScalarRep r = c.abi.member_pointer_rep(ts.member_kind);
            e = {r.size, r.align};
            break;
        }
        case K::Record:
            if (!ts.record_layout || !ts.record_layout->valid) return {};
            e = {ts.record_layout->size, ts.record_layout->align};
            break;
    }
    if (ts.is_array) e.size *= static_cast<std::int64_t>(ts.array_count);
    return e;
}

SizeAlign layout_of(const Node& type, SymbolTable& st, const Scope* scope, AstLayoutRefusal* refusal) {
    const Node* t = &type;
    NodePtr denoted;
    bool resolved = false;
    for (int hop = 0; t && hop < kMaxDepth; ++hop) {
        t = peel_ref_cv(t);
        if (!t) return {};
        const Node* alias = peel_type_alias_chain(t, st, scope, nullptr);
        if (alias != t) {
            t = alias;
            continue;
        }
        if (t->kind != NodeKind::DecltypeExpr) {
            resolved = true;
            break;
        }
        denoted = infer_decltype_type(*t, st, scope, st.instance_registry());
        t = denoted.get();
    }
    // sizeof/alignof ask for the referent, even through an alias or
    // decltype. A reference FIELD still occupies pointer storage in
    // type_shape; only this standalone type query peels the reference.
    if (!resolved) return {};
    Ctx c{st, st.target_info(), st.cxx_abi(), st.ast_layout_cache(), nullptr, refusal};
    target::TypeShape ts;
    if (!type_shape(*t, scope, c, 0, ts)) return {};
    // A pointer TYPE operand standing alone is a data or function pointer;
    // a reference was peeled above.
    return object_layout(ts, c);
}

// `sizeof(t.data)` with `FixedString<7> t;`: the type of a member shows with the class of its object.
// Answers whether one of the objects has a class with an instance.
bool make_classes_of_objects(const Node& n, SymbolTable& st, const Scope* scope) {
    bool made = false;
    for (const auto& c : n.children)
        if (c && make_classes_of_objects(*c, st, scope)) made = true;
    if (n.kind != NodeKind::MemberAccess || n.children.empty() || !n.children[0]) return made;
    const NodePtr type = infer_unevaluated_type(*n.children[0], st, scope);
    const Node* object = peel_ref_cv(type.get());
    if (object && object->kind == NodeKind::PointerType && n.punct_id == PunctuatorId::Arrow)
        object = object->children.empty() ? nullptr : peel_ref_cv(object->children[0].get());
    return (object && object->kind == NodeKind::TemplateId && class_instance_for_layout(*object, st)) || made;
}

}  // namespace

NodePtr sizeof_expression_type(const Node& operand, SymbolTable& st, const Scope* scope) {
    switch (operand.kind) {
    case NodeKind::CallExpr: case NodeKind::BinaryOp: case NodeKind::UnaryOp:
    case NodeKind::PostfixUnaryOp: case NodeKind::MemberAccess:
    case NodeKind::SubscriptExpr: case NodeKind::ParenExpr: case NodeKind::CastExpr:
    case NodeKind::TernaryExpr: case NodeKind::CommaExpr: case NodeKind::IntegerLit:
    case NodeKind::StringLit:
        break;
    default:
        return nullptr;
    }
    if (tree_has_dependent_name_ref(operand)) return nullptr;
    (void)request_qualifying_classes(operand, st);
    NodePtr type = infer_unevaluated_type(operand, st, scope);
    if (!type && make_classes_of_objects(operand, st, scope)) {
        const UnevaluatedOperandScope unevaluated(scope);
        type = infer_type(operand, st, scope, st.instance_registry());
    }
    if (!type && operand.kind == NodeKind::CallExpr) {   // `twice(1)` of a lambda or an object: `auto operator()(U) const`
        Node named;
        named.kind = NodeKind::DecltypeExpr;
        named.start_loc = operand.start_loc;
        named.children.push_back(deep_copy(operand));
        type = reduce_decltype_template_arg(named, st, scope);
        if (type && type->kind == NodeKind::DecltypeExpr) type = nullptr;
    }
    if (type && type->kind == NodeKind::ReferenceType && !type->children.empty())
        return std::move(type->children[0]);
    return type;
}

std::optional<std::int64_t> ast_sizeof_query(const Node& query, SymbolTable& st,
                                             const Scope* scope) {
    if ((query.kind != NodeKind::SizeofType && query.kind != NodeKind::SizeofExpr)
        || query.children.size() != 1 || !query.children[0])
        return std::nullopt;
    const Node* operand = query.children[0].get();
    NodePtr inferred;
    if (operand->kind == NodeKind::NameRef && operand->resolved_decl
        && operand->resolved_decl->kind == DeclKind::Variable) {
        inferred = infer_type(*operand, st, scope);
        if (!inferred) return std::nullopt;
        operand = inferred.get();
    } else if ((inferred = sizeof_expression_type(*operand, st, scope))) {
        operand = inferred.get();
    }
    if (query.keyword_id != KeywordId::Alignof) {
        const std::int64_t value = ast_sizeof(*operand, st, scope);
        return value < 0 ? std::nullopt : std::optional<std::int64_t>(value);
    }
    const std::int64_t natural = ast_alignof_asked(query, *operand, st, scope);
    if (natural < 0) return std::nullopt;
    return alignment_of_operand(*query.children[0], natural, st, scope, [&](const Node& paren, const Scope* names) {
        Ctx c{st, st.target_info(), st.cxx_abi(), st.ast_layout_cache()};
        return alignas_of(paren, names, c, 0);
    });
}

const Node* name_with_alignment(const Node& declaration) {
    const Node* name = declaration.kind == NodeKind::VarDecl ? ast_helpers::child_at(declaration, 1) : ast_helpers::alias_name_of(declaration);
    while (name && name->kind == NodeKind::QualifiedName) name = name->children.empty() ? nullptr : name->children.back().get();
    if (!name || name->kind != NodeKind::NameRef) return nullptr;
    const bool asks = std::any_of(name->children.begin(), name->children.end(), [](const NodePtr& c) {
        return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Alignas && !c->children.empty(); });
    return asks ? name : nullptr;
}

const Declaration* aligned_alias(const Node& type) {
    const Node* t = &type;
    for (int hop = 0; t && hop < kMaxDepth; ++hop) {
        if (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ArrayType || t->kind == NodeKind::ParenExpr
            || t->kind == NodeKind::SubscriptExpr) {   // `alignof(T[3])` may be read as a subscript
            t = ast_helpers::child_at(*t, 0);
            continue;
        }
        if (t->replaces_template_param) return nullptr;
        const Declaration* const d = pinned_decl(*t);
        const Node* const target = d && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!target) return nullptr;
        if (name_with_alignment(*d->ast_node)) return d;
        t = target;
    }
    return nullptr;
}

namespace {

// The strictest of the `alignas` that hang on `name`, 0 for none.
std::optional<std::int64_t> strictest_on(const Node* name, const Scope* scope, const ReadAlignas& read) {
    std::int64_t most = 0;
    if (!name) return most;
    for (const auto& c : name->children) {
        if (!c || c->kind != NodeKind::TokenKw || c->keyword_id != KeywordId::Alignas || c->children.empty() || !c->children[0]) continue;
        const std::optional<std::int64_t> a = read(*c->children[0], scope);
        if (!a || *a < 0) return std::nullopt;
        most = std::max(most, *a);
    }
    return most;
}

// The member declaration of `body` that declares `decl`, with its modifiers.
const Node* member_with_modifiers(const Node& body, const Node* decl) {
    for (const auto& child : body.children) {
        const Node* m = child.get();
        while (m && m != decl && m->kind == NodeKind::DeclModifierList) m = m->children.empty() ? nullptr : m->children.back().get();
        if (m == decl) return child.get();
        if (m && is_anonymous_member(*m))
            if (const Node* const inner = member_with_modifiers(*m->children.front(), decl)) return inner;
    }
    return nullptr;
}

}  // namespace

std::optional<std::int64_t> alignment_of_alias(const Node& type, const ReadAlignas& read) {
    const Declaration* const alias = aligned_alias(type);
    return alias ? strictest_on(name_with_alignment(*alias->ast_node), alias->owning_scope, read) : 0;
}

std::optional<std::int64_t> alignment_of_operand(const Node& operand, std::int64_t natural, SymbolTable& st, const Scope* scope,
                                                 const ReadAlignas& read) {
    const Node* const op = ast_helpers::peel_parens(&operand);
    const Declaration* const d = op->kind == NodeKind::MemberAccess ? member_access_field_decl(*op, st, scope, st.instance_registry())
                                                                    : pinned_decl(*op);
    const Node* const decl = d && d->kind == DeclKind::Variable ? d->ast_node.get() : nullptr;
    const bool has_type = decl && (decl->kind == NodeKind::VarDecl || decl->kind == NodeKind::ParamDecl || decl->kind == NodeKind::FieldDecl)
        && !decl->children.empty() && decl->children[0];
    const std::optional<std::int64_t> of_alias = alignment_of_alias(has_type ? *decl->children[0] : *op, read);
    if (!of_alias) return std::nullopt;
    if (*of_alias > 0) natural = *of_alias;
    if (!has_type) return natural;
    const Node* const cls = d->owning_scope && d->owning_scope->kind == ScopeKind::Class ? d->owning_scope->ast_node.get() : nullptr;
    const Node* body = cls && cls->kind == NodeKind::ClassBody ? cls : nullptr;
    if (cls && !body)
        for (const auto& c : cls->children)
            if (c && c->kind == NodeKind::ClassBody) body = c.get();
    if (!body) {
        const std::optional<std::int64_t> own = strictest_on(name_with_alignment(*decl), d->owning_scope, read);
        return own && *own == 0 ? natural : own;
    }
    const Node* const member = member_with_modifiers(*body, decl);
    if (!member) return natural;
    Ctx c{st, st.target_info(), st.cxx_abi(), st.ast_layout_cache()};
    const MemberDecl m = peel_member_decl(member, d->owning_scope, c, 0);
    if (m.alignas_unknown) return std::nullopt;
    if (!m.is_static && (m.packed || cls->gnu_packed)) natural = 1;
    return std::max(natural, m.align_req);
}

std::int64_t ast_sizeof(const Node& type, SymbolTable& st, const Scope* scope, AstLayoutRefusal* refusal) {
    return layout_of(type, st, scope, refusal).size;
}

std::int64_t ast_alignof(const Node& type, SymbolTable& st, const Scope* scope, AstLayoutRefusal* refusal) {
    return layout_of(type, st, scope, refusal).align;
}

std::int64_t asked_alignment(const Node& query, std::int64_t size, std::int64_t align) {
    return !query.text.empty() && size == 8 && align == 4 ? 8 : align;
}

std::int64_t ast_alignof_asked(const Node& query, const Node& type, SymbolTable& st, const Scope* scope,
                               AstLayoutRefusal* refusal) {
    const SizeAlign of_type = layout_of(type, st, scope, refusal);
    return of_type.scalar_size > 0 ? asked_alignment(query, of_type.scalar_size, of_type.align) : of_type.align;
}

namespace {

// How many bits of a record its value uses, laid end to end from its start:
// -1 when there is a gap, or a part whose own representation is not unique.
// Trailing padding is the caller's to see: the count then falls short of the
// size.
std::int64_t value_bits(const target::RecordShape& s, const target::RecordLayout& l, Ctx& c);

// The bits one element of a non-array type uses; -1 as above.
std::int64_t value_bits(const target::TypeShape& t, Ctx& c) {
    using K = target::TypeShape::Kind;
    if (t.kind == K::Unknown || t.kind == K::Float || t.is_nullptr) return -1;
    if (t.kind == K::Record) {
        if (!t.record || !t.record_layout) return -1;
        const std::int64_t bits = value_bits(*t.record, *t.record_layout, c);
        return bits == t.record_layout->size * 8 ? bits : -1;
    }
    target::TypeShape element = t;
    element.is_array = false;
    return object_layout(element, c).size * 8;
}

std::int64_t value_bits(const target::RecordShape& s, const target::RecordLayout& l, Ctx& c) {
    if (s.is_dynamic || !l.valid) return -1;
    // [start, start + bits) of every part, in address order.
    std::vector<std::pair<std::int64_t, std::int64_t>> parts;
    for (std::size_t i = 0; i < s.bases.size(); ++i) {
        const auto& b = s.bases[i];
        if (!b.record || !b.layout) return -1;
        if (b.layout->empty) continue;
        // A base's tail padding may hold what follows it.
        const std::int64_t bits = value_bits(*b.record, *b.layout, c);
        if (bits < 0) return -1;
        parts.emplace_back(l.base_offsets[i] * 8, bits);
    }
    for (std::size_t i = 0; i < s.fields.size(); ++i) {
        const auto& f = s.fields[i];
        if (f.bit_width >= 0) {
            // An unnamed bit-field is padding: what follows shows the gap.
            if (f.unnamed_bit_field) continue;
            const std::int64_t declared = value_bits(f.type, c);
            if (declared < 0 || f.bit_width > declared) return -1;
            parts.emplace_back(l.field_bit_offsets[i], f.bit_width);
            continue;
        }
        const bool record = f.type.kind == target::TypeShape::Kind::Record && f.type.record_layout;
        if (f.no_unique_address && record && f.type.record_layout->empty) continue;
        if (f.type.is_array && f.type.array_count == 0) continue;
        const std::int64_t bits = f.no_unique_address && record && f.type.record && !f.type.is_array
                                      ? value_bits(*f.type.record, *f.type.record_layout, c)
                                      : value_bits(f.type, c);
        if (bits < 0) return -1;
        const auto count = f.type.is_array ? static_cast<std::int64_t>(f.type.array_count) : 1;
        parts.emplace_back(l.field_offsets[i] * 8, bits * count);
    }
    if (s.is_union) {
        // Every member has to fill the union, whichever is active.
        for (const auto& p : parts)
            if (p.second != l.size * 8) return -1;
        return parts.empty() ? 0 : l.size * 8;
    }
    std::sort(parts.begin(), parts.end());
    std::int64_t end = 0;
    for (const auto& p : parts) {
        if (p.first != end) return -1;
        end += p.second;
    }
    return end;
}

}  // namespace

std::optional<bool> ast_has_no_padding_bits(const Node& type, SymbolTable& st,
                                            const Scope* scope) {
    const Node* t = &type;
    while (t && (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ArrayType)
           && !t->children.empty()) t = t->children[0].get();
    if (!t) return std::nullopt;
    if (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::FunctionType) return false;
    if (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Void) return false;
    Ctx c{st, st.target_info(), st.cxx_abi(), st.ast_layout_cache()};
    target::TypeShape shape;
    if (!type_shape(*t, scope, c, 0, shape)) return std::nullopt;
    return value_bits(shape, c) > 0;
}

std::optional<bool> ast_record_is_empty(const Node& type, SymbolTable& st,
                                        const Scope* scope) {
    const Node* t = peel_ref_cv(&type);
    if (!t) return std::nullopt;
    Ctx c{st, st.target_info(), st.cxx_abi(), st.ast_layout_cache()};
    target::TypeShape shape;
    if (!type_shape(*t, scope, c, 0, shape) || shape.is_array
        || shape.kind != target::TypeShape::Kind::Record
        || !shape.record_layout || !shape.record_layout->valid) return std::nullopt;
    return shape.record_layout->empty;
}

namespace {

// Find the non-static data member `name` of record `r` — its own, inside
// one of its anonymous members, or (one level at a time) in a
// non-virtual base. Returns false when absent, ambiguous, a bit-field, or
// in a virtual base.
bool find_member(const AstRecord& r, std::string_view name, std::int64_t& off,
                 const AstRecord::Member*& found, int depth,
                 std::string* ill_formed) {
    if (depth > kMaxDepth) return false;
    int hits = 0;
    std::int64_t hit_off = 0;
    const AstRecord::Member* hit = nullptr;
    for (std::size_t i = 0; i < r.members.size(); ++i) {
        const AstRecord::Member& m = r.members[i];
        if (m.anon) {
            std::int64_t sub = 0;
            const AstRecord::Member* f = nullptr;
            if (find_member(*m.anon, name, sub, f, depth + 1, ill_formed)) {
                ++hits;
                hit_off = r.layout.field_offsets[i] + sub;
                hit = f;
            }
            continue;
        }
        if (m.name == name) {
            if (m.is_bit_field) {
                // [support.types.layout]/1: the member designator shall
                // not name a bit-field.
                if (ill_formed)
                    *ill_formed = "cannot apply offsetof to the bit-field '"
                                  + std::string(name) + "'";
                return false;
            }
            ++hits;
            hit_off = r.layout.field_offsets[i];
            hit = &m;
        }
    }
    if (hits == 1) {
        off = hit_off;
        found = hit;
        return true;
    }
    if (hits > 1) return false;
    for (std::size_t k = 0; k < r.base_records.size(); ++k) {
        std::int64_t sub = 0;
        const AstRecord::Member* f = nullptr;
        if (!find_member(*r.base_records[k], name, sub, f, depth + 1,
                         ill_formed))
            continue;
        if (r.shape.bases[k].is_virtual) return false;
        ++hits;
        hit_off = r.layout.base_offsets[k] + sub;
        hit = f;
    }
    if (hits != 1) return false;
    off = hit_off;
    found = hit;
    return true;
}

// A designated member's declared type is a reference — through cv and
// pinned aliases (`using R = In&; R r;`).
bool designated_type_is_reference(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        if (t->kind == NodeKind::ReferenceType) return true;
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        const Declaration* d = pinned_decl(*t);
        if (!d || d->kind != DeclKind::Type || !d->ast_node || d->is_template)
            return false;
        t = ast_helpers::alias_target_of(*d->ast_node);
    }
    return false;
}

// The designator's offset from the start of the object whose type is
// `type` (looked up from `scope`); `elem` receives the designated member's
// type node and scope, for a following `.n` / `[i]`.
bool designate(const Node& type, const Scope* scope, const Node& des, Ctx& c,
               int depth, std::int64_t& off, const Node*& out_type,
               const Scope*& out_scope) {
    if (depth > kMaxDepth) return false;
    if (des.kind == NodeKind::NameRef) {
        target::TypeShape ts;
        const AstRecord* r = nullptr;
        const Node* t = peel_ref_cv(&type);
        if (!t || !type_shape(*t, scope, c, depth + 1, ts, &r)
            || ts.kind != target::TypeShape::Kind::Record || ts.is_array || !r)
            return false;
        const AstRecord::Member* m = nullptr;
        if (!find_member(*r, des.text, off, m, 0, c.ill_formed) || !m || !m->type)
            return false;
        out_type = m->type;
        out_scope = m->scope;
        return true;
    }
    if (des.kind == NodeKind::MemberAccess && des.punct_id == PunctuatorId::Dot
        && des.children.size() == 2 && des.children[0] && des.children[1]
        && des.children[1]->kind == NodeKind::NameRef) {
        std::int64_t lo = 0;
        const Node* lt = nullptr;
        const Scope* ls = nullptr;
        if (!designate(type, scope, *des.children[0], c, depth + 1, lo, lt, ls))
            return false;
        // The designated member's object is not part of the class when it
        // is a reference (review N2; g++: "cannot apply 'offsetof' to a
        // non constant address").
        if (designated_type_is_reference(lt)) {
            if (c.ill_formed)
                *c.ill_formed = "cannot apply offsetof through the reference "
                                "member before '." + std::string(des.children[1]->text)
                                + "'";
            return false;
        }
        std::int64_t ro = 0;
        if (!designate(*lt, ls, *des.children[1], c, depth + 1, ro, out_type,
                       out_scope))
            return false;
        off = lo + ro;
        return true;
    }
    if (des.kind == NodeKind::SubscriptExpr && des.children.size() == 2
        && des.children[0] && des.children[1]) {
        std::int64_t lo = 0;
        const Node* lt = nullptr;
        const Scope* ls = nullptr;
        if (!designate(type, scope, *des.children[0], c, depth + 1, lo, lt, ls))
            return false;
        if (designated_type_is_reference(lt)) {
            if (c.ill_formed)
                *c.ill_formed = "cannot apply offsetof through a reference "
                                "member before '[…]'";
            return false;
        }
        const Node* at = peel_ref_cv(lt);
        if (!at || at->kind != NodeKind::ArrayType || at->children.empty()
            || !at->children[0])
            return false;
        const std::optional<std::int64_t> idx = constant_of(*des.children[1], ls, c);
        if (!idx || *idx < 0) return false;
        target::TypeShape es;
        if (!type_shape(*at->children[0], ls, c, depth + 1, es)) return false;
        const SizeAlign e = object_layout(es, c);
        if (e.size < 0) return false;
        off = lo + *idx * e.size;
        out_type = at->children[0].get();
        out_scope = ls;
        return true;
    }
    return false;
}

}  // namespace

std::int64_t ast_offsetof(const Node& type, const Node& designator,
                          SymbolTable& st, const Scope* scope,
                          std::string* ill_formed) {
    Ctx c{st, st.target_info(), st.cxx_abi(), st.ast_layout_cache(), ill_formed};
    std::int64_t off = 0;
    const Node* mt = nullptr;
    const Scope* ms = nullptr;
    if (!designate(type, scope, designator, c, 0, off, mt, ms)) return -1;
    return off;
}

}  // namespace semantics
