#include "ir/dump.h"

#include "ir/ir.h"
#include "target/target.h"

#include "ir/callable_select.h"

#include <cstdlib>
#include <ostream>
#include <unordered_set>

namespace ir {

namespace {

// #1938 — the functions some IR node of the module being dumped names as
// its `callee` (a `Call`, `VirtualCall`, `Construct`, `New`, `FuncAddr`):
// set by `dump_module` for the duration of one dump, null otherwise (a
// bare `dump_function` has no module to walk, so it prints the uncalled
// spelling of the token).
const std::unordered_set<const Function*>* g_callees = nullptr;

void collect_callees(const IrNode& n,
                     std::unordered_set<const Function*>& out) {
    if (n.callee) out.insert(n.callee);
    for (const auto& c : n.children) if (c) collect_callees(*c, out);
    for (const auto& c : n.cleanup)  if (c) collect_callees(*c, out);
}

// #1938 — a Function the lowering left WITHOUT a body although nothing
// says it legitimately has none. The legitimate body-less shapes are the
// ones the interpreter serves (or refuses by design) without a body: an
// intrinsic stub (hidden from the dump anyway), a deleted function, an
// explicitly defaulted special member (the interpreter's memberwise /
// trivial route), a pure virtual, and a `consteval` reflection primitive
// (`try_dispatch_meta`, interp_ops.cpp). Everything else — a function
// declared and never defined, or an out-of-line definition the binder
// DROPPED (#1922 / #1874) — traps "function 'X' has no body" the moment
// it is entered, and before this token no instrument saw it.
bool unexpectedly_bodyless(const Function& f) {
    if (f.body || f.is_intrinsic_stub || f.is_consteval) return false;
    if (detail::callable_select::is_deleted_function(&f)) return false;
    if (detail::callable_select::is_explicitly_defaulted(&f)) return false;
    if (f.ast_back && f.ast_back->is_pure_virtual) return false;
    if (detail::callable_select::is_executor_served_allocation_fn(f)) return false;
    return true;
}

void indent_to(std::ostream& out, int indent) {
    for (int i = 0; i < indent; ++i) out.put(' ');
}

const char* bin_op_name(BinOp op) {
    switch (op) {
        case BinOp::Add:        return "Add";
        case BinOp::Sub:        return "Sub";
        case BinOp::Mul:        return "Mul";
        case BinOp::Div:        return "Div";
        case BinOp::Mod:        return "Mod";
        case BinOp::Lt:         return "Lt";
        case BinOp::Le:         return "Le";
        case BinOp::Gt:         return "Gt";
        case BinOp::Ge:         return "Ge";
        case BinOp::Eq:         return "Eq";
        case BinOp::Ne:         return "Ne";
        case BinOp::LogicalAnd: return "LogicalAnd";
        case BinOp::LogicalOr:  return "LogicalOr";
        case BinOp::BitAnd:     return "BitAnd";
        case BinOp::BitOr:      return "BitOr";
        case BinOp::BitXor:     return "BitXor";
        case BinOp::BitShl:     return "BitShl";
        case BinOp::BitShr:     return "BitShr";
    }
    return "?";
}

const char* un_op_name(UnOp op) {
    switch (op) {
        case UnOp::Neg:        return "Neg";
        case UnOp::BitNot:     return "BitNot";
        case UnOp::LogicalNot: return "LogicalNot";
        case UnOp::AddrOf:     return "AddrOf";
        case UnOp::Deref:      return "Deref";
        case UnOp::PreInc:     return "PreInc";
        case UnOp::PreDec:     return "PreDec";
        case UnOp::PostInc:    return "PostInc";
        case UnOp::PostDec:    return "PostDec";
    }
    return "?";
}

}  // namespace

const char* ir_kind_name(IrKind k) {
    switch (k) {
        case IrKind::IntConst:       return "IntConst";
        case IrKind::MemberOffsetConst: return "MemberOffsetConst";
        case IrKind::FloatConst:     return "FloatConst";
        case IrKind::BoolConst:      return "BoolConst";
        case IrKind::IsConstantEvaluated: return "IsConstantEvaluated";
        case IrKind::NullPtrConst:   return "NullPtrConst";
        case IrKind::StringConst:    return "StringConst";
        case IrKind::VarRef:         return "VarRef";
        case IrKind::GlobalRef:      return "GlobalRef";
        case IrKind::FieldAccess:    return "FieldAccess";
        case IrKind::Subscript:      return "Subscript";
        case IrKind::MemberPtrAccess: return "MemberPtrAccess";
        case IrKind::Call:           return "Call";
        case IrKind::VirtualCall:    return "VirtualCall";
        case IrKind::FuncAddr:       return "FuncAddr";
        case IrKind::Construct:      return "Construct";
        case IrKind::New:            return "New";
        case IrKind::Delete:         return "Delete";
        case IrKind::Convert:        return "Convert";
        case IrKind::DynCast:        return "DynCast";
        case IrKind::TypeId:         return "TypeId";
        case IrKind::Materialize:    return "Materialize";
        case IrKind::LValueToRValue: return "LValueToRValue";
        case IrKind::BinaryOp:       return "BinaryOp";
        case IrKind::UnaryOp:        return "UnaryOp";
        case IrKind::Assign:         return "Assign";
        case IrKind::Ternary:        return "Ternary";
        case IrKind::ExprBlock:      return "ExprBlock";
        case IrKind::Block:          return "Block";
        case IrKind::If:             return "If";
        case IrKind::While:          return "While";
        case IrKind::DoWhile:        return "DoWhile";
        case IrKind::For:            return "For";
        case IrKind::Return:         return "Return";
        case IrKind::Break:          return "Break";
        case IrKind::Continue:       return "Continue";
        case IrKind::Goto:           return "Goto";
        case IrKind::Label:          return "Label";
        case IrKind::Throw:          return "Throw";
        case IrKind::Try:            return "Try";
        case IrKind::Catch:          return "Catch";
        case IrKind::ExprStmt:       return "ExprStmt";
        case IrKind::VarDecl:        return "VarDecl";
        case IrKind::ContractCheck:  return "ContractCheck";
        case IrKind::NsdmiInit:      return "NsdmiInit";
        case IrKind::ZeroFill:       return "ZeroFill";
        case IrKind::InitVPtrs:      return "InitVPtrs";
        case IrKind::Placeholder:    return "Placeholder";
    }
    return "?";
}

void dump_type(std::ostream& out, const Type& t) {
    switch (t.kind) {
        case TypeKind::Void:
            out << "(Void)";
            return;
        case TypeKind::Bool:
            out << "(Bool)";
            return;
        // #2300 T3 — a scalar type prints its KIND, the IR's identity
        // (`(Int long)`, `(Float long double)`), never a width: the dump
        // reads the same for every target. A bit-field type adds its
        // width (`(Int unsigned int : 3)`), an unfixed enumeration its
        // [conv.prom]/3 promotion (`(Int unsigned int promotes int)`).
        case TypeKind::Int:
            // #2291 — a pointer to data member: its class and member type
            // (the carrier kind is the executor's, not part of the type).
            if (t.member_of) {
                out << "(MemberPointer " << t.member_of->name << ' ';
                if (t.member_type) dump_type(out, *t.member_type);
                else               out << "?";
                out << ')';
                return;
            }
            out << "(Int " << ::target::spelling(t.int_.kind);
            if (t.int_.field_bits)
                out << " : " << static_cast<int>(t.int_.field_bits);
            if (t.int_.has_enum_promotion)
                out << " promotes " << ::target::spelling(t.int_.enum_promotion);
            out << ')';
            return;
        case TypeKind::Float:
            out << "(Float " << ::target::float_spelling(t.float_.kind) << ')';
            return;
        case TypeKind::Pointer:
            // #2291 — a pointer to member function: its class and the
            // member's function type (`this` first).
            if (t.member_of) out << "(MemberPointer " << t.member_of->name << ' ';
            // #2511 — the exception-object `std::nullptr_t` record.
            else if (t.is_nullptr_t) out << "(NullptrT ";
            else             out << "(Pointer ";
            if (t.pointee) dump_type(out, *t.pointee);
            else           out << "?";
            out << ')';
            return;
        case TypeKind::Reference:
            // Two spellings, one kind: `RvalueReference` is the `T&&`
            // form. Keeping `Reference` for `T&` means only genuinely
            // rvalue-referenced goldens move.
            out << (t.ref_is_rvalue ? "(RvalueReference " : "(Reference ");
            if (t.pointee) dump_type(out, *t.pointee);
            else           out << "?";
            out << ')';
            return;
        case TypeKind::Array:
            out << "(Array ";
            if (t.array.elem) dump_type(out, *t.array.elem);
            else              out << "?";
            out << ' ' << t.array.size << ')';
            return;
        case TypeKind::Struct:
            out << "(Struct ";
            if (t.class_def) out << t.class_def->name;
            else             out << "?";
            out << ')';
            return;
        case TypeKind::Function:
            out << "(Function ";
            if (t.return_type) dump_type(out, *t.return_type);
            else               out << "?";
            for (TypePtr p : t.param_types) {
                out << ' ';
                if (p) dump_type(out, *p);
                else   out << "?";
            }
            // #1983 — a member function type's qualifiers.
            if (t.fn_quals & kFnQualConst) out << " const";
            if (t.fn_quals & kFnQualLRef) out << " &";
            if (t.fn_quals & kFnQualRRef) out << " &&";
            out << ')';
            return;
    }
    out << "(?)";
}

void dump_node(std::ostream& out, const IrNode& n, int indent,
               const Module* m) {
    indent_to(out, indent);
    out << '(' << ir_kind_name(n.kind);

    // Per-kind inline payload (single-line additions before children).
    switch (n.kind) {
        case IrKind::IntConst:
        case IrKind::MemberOffsetConst:
            out << ' ' << n.int_value;
            break;
        case IrKind::Catch:
            if (n.int_value == kUnwindCleanupCatch) out << " cleanup";
            if (n.callee) out << ' ' << n.callee->name;
            break;
        case IrKind::FloatConst:
            out << ' ' << n.float_value;
            break;
        case IrKind::BoolConst:
            out << ' ' << (n.bool_value ? "true" : "false");
            break;
        case IrKind::NullPtrConst:
            out << " null";
            break;
        case IrKind::StringConst:
            // Print the raw text in quotes; escapes already resolved at
            // lex time, so any embedded `\0` would render literally.
            // Length-prefix to keep the dump unambiguous when the text
            // itself contains quotes / newlines.
            out << ' ' << '"';
            for (char c : n.text) {
                if (c == '"')       out << "\\\"";
                else if (c == '\\') out << "\\\\";
                else if (c == '\n') out << "\\n";
                else if (c == '\t') out << "\\t";
                else                out << c;
            }
            out << '"';
            break;
        case IrKind::Convert:
            // #2300 T7c — a derived <-> base adjustment (base_adjust.cpp).
            if (n.int_value == 2) out << " +" << n.field_index;
            else if (n.int_value == 3) out << " -" << n.field_index;
            else if (n.int_value == 6) out << " virtual";
            break;
        case IrKind::VarRef:
            if (n.var_ref) out << ' ' << n.var_ref->name;
            else           out << " ?";
            break;
        case IrKind::GlobalRef:
            if (n.global_ref) out << ' ' << n.global_ref->name;
            else              out << " ?";
            break;
        case IrKind::NsdmiInit:
            // Same `ClassName.fieldName` rendering as FieldAccess —
            // the node names the member whose default member
            // initializer the ctor prologue applies here (#787).
        case IrKind::FieldAccess:
            // Render as `FieldAccess ClassName.fieldName`. Falls back
            // to bare index if either side is missing.
            out << ' ';
            if (n.class_ref) {
                out << n.class_ref->name;
                if (n.field_index < n.class_ref->fields.size()) {
                    out << '.' << n.class_ref->fields[n.field_index].name;
                } else {
                    out << ".#" << n.field_index;
                }
            } else {
                out << '#' << n.field_index;
            }
            // #2300 T7d-3 — a virtual base reached at the complete
            // object's static offset.
            if (n.bool_value) out << " complete";
            break;
        case IrKind::MemberPtrAccess:
            // `MemberPtrAccess ClassName` — the index is a child
            // expression, so there is no member name to print.
            out << ' ' << (n.class_ref ? n.class_ref->name : "?");
            break;
        case IrKind::Call:
            if (n.callee) out << ' ' << n.callee->name;
            else          out << " ?";
            if (n.ctor_delegating_call) out << " delegating";
            break;
        case IrKind::VirtualCall:
            if (n.callee) out << ' ' << n.callee->name;
            else          out << " ?";
            out << " @slot=" << n.field_index;
            break;
        case IrKind::Delete:
            if (n.bool_value) out << " storage";
            if (n.int_value == 2) out << " exception";
            if (n.field_index == 1) out << " global";
            break;
        case IrKind::ZeroFill:
            // #2300 T7d-3 — a base subobject's zero step (its non-virtual
            // part), or a delegating constructor's `*this`.
            if (n.int_value == 1) out << " base";
            else if (n.int_value == 2) out << " delegating-this";
            break;
        case IrKind::Construct:
        case IrKind::InitVPtrs:
            if (n.class_ref) out << ' ' << n.class_ref->name;
            else             out << " ?";
            break;
        case IrKind::BinaryOp:
            out << ' ' << bin_op_name(n.bin_op);
            break;
        case IrKind::UnaryOp:
            out << ' ' << un_op_name(n.un_op);
            break;
        case IrKind::VarDecl:
            if (n.var_ref) out << ' ' << n.var_ref->name;
            else           out << " ?";
            break;
        case IrKind::Goto:
        case IrKind::Label:
            if (!n.label_name.empty()) out << ' ' << n.label_name;
            else                       out << " ?";
            break;
        case IrKind::Placeholder:
            // Reason quoted to survive whitespace; AST back-pointer's
            // source location appears as `@line:col`.
            out << " \"" << n.placeholder_reason << '"';
            if (n.ast_back) {
                // #951 — `@file:line:col` under `--program`, `@line:col`
                // for a single TU (`tu_index == 0`), so the ~1400-site
                // placeholder census the ladder greps out of this dump
                // says WHICH of the inputs each site is in.
                out << " @" << format_ir_loc(n, m);
            }
            break;
        default:
            break;
    }
    // CPPLET_DUMP_IR_TYPES=1 — every node's static type, `: (T)` (a
    // debugging aid: off by default, so no golden moves).
    static const bool with_types = std::getenv("CPPLET_DUMP_IR_TYPES") != nullptr;
    if (with_types && n.type) {
        out << " : ";
        dump_type(out, *n.type);
    }

    if (n.children.empty() && n.cleanup.empty()) {
        out << ')';
        return;
    }
    out << '\n';
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (n.children[i]) {
            dump_node(out, *n.children[i], indent + 2, m);
        } else {
            indent_to(out, indent + 2);
            out << "(null)";
        }
        if (i + 1 < n.children.size() || !n.cleanup.empty()) out << '\n';
    }
    if (!n.cleanup.empty()) {
        indent_to(out, indent + 2);
        out << "(Cleanup\n";
        for (std::size_t i = 0; i < n.cleanup.size(); ++i) {
            if (n.cleanup[i]) {
                dump_node(out, *n.cleanup[i], indent + 4, m);
            } else {
                indent_to(out, indent + 4);
                out << "(null)";
            }
            if (i + 1 < n.cleanup.size()) out << '\n';
        }
        out << ')';
    }
    out << ')';
}

namespace {

void dump_variable(std::ostream& out, const Variable& v, int indent,
                    const char* leading_kind) {
    indent_to(out, indent);
    out << '(' << leading_kind << ' ' << v.name << ' ';
    if (v.type) dump_type(out, *v.type);
    else        out << "?";
    out << ')';
}

void dump_field(std::ostream& out, const Field& f, int indent) {
    indent_to(out, indent);
    out << "(Field " << f.name << ' ';
    if (f.type) dump_type(out, *f.type);
    else        out << "?";
    out << ')';
}

}  // namespace

void dump_class(std::ostream& out, const Class& c, int indent) {
    indent_to(out, indent);
    out << "(Class " << c.name;
    const bool has_body = !c.fields.empty() || !c.methods.empty()
                       || !c.virtual_subobjects.empty();
    if (!has_body) {
        out << ')';
        return;
    }
    out << '\n';
    bool first = true;
    // Virtual base subobjects, when present. Listed in the order they
    // appear at the front of `fields` so the layout is reconstructable
    // from the dump.
    if (!c.virtual_subobjects.empty()) {
        first = false;
        indent_to(out, indent + 2);
        out << "(VBases";
        for (const Class* v : c.virtual_subobjects) {
            if (v) out << ' ' << v->name;
        }
        out << ')';
    }
    for (const Field& f : c.fields) {
        if (!first) out << '\n';
        first = false;
        dump_field(out, f, indent + 2);
    }
    // Methods: print just the names — full bodies live under
    // Module::functions and are dumped there.
    if (!c.methods.empty()) {
        if (!first) out << '\n';
        first = false;
        indent_to(out, indent + 2);
        out << "(Methods";
        for (const Function* m : c.methods) {
            if (m) out << ' ' << m->name;
        }
        out << ')';
    }
    // Vtable, if any virtual methods. `OwningClass::method` shows
    // the per-slot binding so override paths are visible at a glance.
    if (!c.vtable.empty()) {
        if (!first) out << '\n';
        first = false;
        indent_to(out, indent + 2);
        out << "(Vtable";
        for (const Function* m : c.vtable) {
            out << ' ';
            if (!m) { out << '?'; continue; }
            if (m->owning_class) out << m->owning_class->name << "::";
            out << m->name;
        }
        out << ')';
    }
    out << ')';
}

void dump_function(std::ostream& out, const Function& f, int indent,
                   const Module* m) {
    indent_to(out, indent);
    out << "(Function ";
    // Print as `Class::method` when this is a method.
    //
    // #854 — unless the name already carries that prefix. A member
    // function TEMPLATE of a NON-template class registers its
    // instance under the class-qualified canonical
    // (`Sink::take<Wrap<int*>>`, instantiate_materialize.cpp's member-template
    // canonicalisation; the member-of-class-TEMPLATE path avoids it
    // by registering the bare canonical instead), so prepending here
    // printed `Sink::Sink::take<…>` — a spelling that reads like a
    // nested class and sent #854's first investigation to the wrong
    // module. Display only: the registry key, the class's `Methods`
    // list and every call site all use the single-prefixed name.
    if (f.owning_class) {
        const std::string_view cn = f.owning_class->name;
        const bool already_qualified =
            !cn.empty() && f.name.size() > cn.size() + 2
            && f.name.compare(0, cn.size(), cn) == 0
            && f.name.compare(cn.size(), 2, "::") == 0;
        if (!already_qualified) out << cn << "::";
    }
    out << f.name;
    if (f.is_constexpr) out << " constexpr";
    if (f.is_consteval) out << " consteval";
    if (f.is_inline)    out << " inline";
    if (f.is_virtual)   out << " virtual";
    // #1398 — measurement annotation, and a POSITIVE fact the dump alone
    // could not state before. A special member that is DELETED (a user
    // `= delete` on the AST node, or #1337's implicit deletion recorded on
    // the Function) is emitted body-less — but so is an `= default`ed one,
    // and a fully implicit one is not emitted at all, so the ABSENCE of a
    // `(Body` says nothing about copyability. tools/placeholder-census.sh
    // and tools/ladder-judge.py need exactly this fact to decide whether a
    // `no callable copy constructor` Placeholder sits in a body that
    // [temp.inst]/3 never instantiates (the class really has no copy) or is
    // real debt (cpplet mis-picked the copy of a copyable class), so they
    // read this token and refuse the bucket without it. One token is
    // enough for that predicate; the WHY (`implicit_deleted_reason`) is not
    // printed because nothing else in this dump prints it.
    if (detail::callable_select::is_deleted_function(&f)) out << " deleted";
    // #1938 — measurement annotation: a body-less Function nothing
    // explains (`unexpectedly_bodyless`). ` no-body-called` when some IR
    // node of this module names it as its callee — the shape that traps
    // "function 'X' has no body" at run time, counted as `nobody=N` by
    // tools/placeholder-census.sh --counts and judged as view 1n by
    // tools/ladder-judge.py (a gain is a landing REJECT like a gained
    // Placeholder); ` no-body` when nothing names it (`nobody_uncalled`).
    // A CALLED one splits once more, on whether its definition may
    // legitimately live in a TU this module does not contain: never in a
    // complete program (`--program` over several TUs, or any module with
    // a `main`), and never for an entity every TU that uses it must define
    // itself — an inline / constexpr function ([basic.def.odr]/11) or a
    // template instance, whose body only this lowering can produce. The
    // rest of a single TU without `main` (`tools/self-interp-tu.sh`) calls
    // functions defined in its sibling TUs by design: ` no-body-extern`,
    // `nobody_extern`, context for a per-function comparison only.
    if (unexpectedly_bodyless(f)) {
        if (!g_callees || !g_callees->count(&f)) {
            out << " no-body";
        } else {
            const bool complete_program =
                m && (m->tu_paths.size() > 1 || m->entry);
            const bool defined_only_here =
                f.is_inline || f.is_constexpr || f.is_template_instance
                || f.name.find('<') != std::string_view::npos;
            out << ((complete_program || defined_only_here)
                        ? " no-body-called" : " no-body-extern");
        }
    }
    // #1179 — measurement annotation: this body is an instance whose
    // registry KEY still contains a dependent argument (a decoy clang
    // never instantiates). tools/placeholder-census.sh and the two
    // ladder scripts split `total` into `concrete` / `dependent` on
    // this token; nothing else in the dump moves.

    // Single-line body if there's nothing past the signature
    // (declaration-only entries with no params).
    const bool has_body_section =
        f.return_type
        || !f.params.empty()
        || !f.locals.empty()
        || f.body;
    if (!has_body_section) {
        out << ')';
        return;
    }

    out << '\n';
    bool first = true;

    if (f.return_type) {
        if (!first) out << '\n';
        first = false;
        indent_to(out, indent + 2);
        out << "(Returns ";
        dump_type(out, *f.return_type);
        out << ')';
    }
    for (const auto& p : f.params) {
        if (!p) continue;
        if (!first) out << '\n';
        first = false;
        dump_variable(out, *p, indent + 2, "Param");
    }
    for (const auto& l : f.locals) {
        if (!l) continue;
        if (!first) out << '\n';
        first = false;
        dump_variable(out, *l, indent + 2, "Local");
    }
    if (f.body) {
        if (!first) out << '\n';
        first = false;
        indent_to(out, indent + 2);
        out << "(Body\n";
        dump_node(out, *f.body, indent + 4, m);
        out << ')';
    }
    out << ')';
}

void dump_global(std::ostream& out, const GlobalVar& g, int indent,
                 const Module* m) {
    indent_to(out, indent);
    out << "(GlobalVar " << g.name << ' ';
    if (g.type) dump_type(out, *g.type);
    else        out << "?";
    if (g.is_thread_local) out << " thread_local";
    if (g.init) {
        out << '\n';
        dump_node(out, *g.init, indent + 2, m);
    }
    if (g.init_cleanup) {
        out << '\n';
        indent_to(out, indent + 2);
        out << "(InitCleanup\n";
        dump_node(out, *g.init_cleanup, indent + 4, m);
        out << ')';
    }
    out << ')';
}

void dump_module(std::ostream& out, const Module& m) {
    out << "(Module";
    const bool empty = m.classes.empty()
                       && m.functions.empty()
                       && m.globals.empty()
                       && !m.entry;
    if (empty) {
        out << ")\n";
        return;
    }
    out << '\n';
    bool first = true;

    // #1938 — who is called, by pointer identity (the dump prints a
    // callee by its bare name, which cannot tell `O::F::g` from `P::g`).
    std::unordered_set<const Function*> callees;
    for (const auto& f : m.functions)
        if (f && f->body) collect_callees(*f->body, callees);
    for (const auto& g : m.globals)
        if (g && g->init) {
            collect_callees(*g->init, callees);
            if (g->init_cleanup) collect_callees(*g->init_cleanup, callees);
        }
    for (const auto& c : m.classes) {
        if (!c) continue;
        for (const auto& fi : c->field_init_ir)
            if (fi) collect_callees(*fi, callees);
        for (const auto& cl : c->field_init_cleanup)
            if (cl) collect_callees(*cl, callees);
        // A `VirtualCall`'s `callee` is the BASE's function; the override
        // that actually runs is reached through the vtable, so every
        // vtable entry counts as called — a body-less override in a slot
        // is a trap for any virtual call through the base (the w56
        // review's N1).
        for (Function* v : c->vtable)
            if (v) callees.insert(v);
    }
    struct CalleesScope {
        explicit CalleesScope(const std::unordered_set<const Function*>* s) {
            g_callees = s;
        }
        ~CalleesScope() { g_callees = nullptr; }
    } callees_scope(&callees);

    for (const auto& c : m.classes) {
        if (!c) continue;
        if (!first) out << '\n';
        first = false;
        dump_class(out, *c, 2);
    }
    for (const auto& f : m.functions) {
        if (!f) continue;
        // Hide synth coroutine intrinsic stubs (`__cpplet_coro_*`)
        // — they're scaffolding the interp executes itself, not
        // user-observable IR. `is_intrinsic_stub` covers every stub
        // `register_cpplet_intrinsic_stubs` made (the `__builtin_*`
        // ones too); the name test keeps hiding a std-declared
        // `extern "C" __cpplet_*` hook.
        if (f->is_intrinsic_stub) continue;
        if (f->name.size() >= 9
            && f->name.substr(0, 9) == "__cpplet_") continue;
        if (!first) out << '\n';
        first = false;
        dump_function(out, *f, 2, &m);
    }
    for (const auto& g : m.globals) {
        if (!g) continue;
        if (!first) out << '\n';
        first = false;
        dump_global(out, *g, 2, &m);
    }
    if (m.entry) {
        if (!first) out << '\n';
        first = false;
        out << "  (Entry " << m.entry->name << ')';
    }
    out << ")\n";
}

}  // namespace ir
