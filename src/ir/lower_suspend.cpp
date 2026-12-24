// A full-expression that holds a coroutine suspension (#3305, #3306, #3308,
// #3309, #3310).
//
// `lower_coroutines` leaves a `co_await` where it is written: an
// `await_resume()` call with the suspend protocol attached (its third child).
// `lower_suspended_call` lowers the protocol in front of the call's object
// argument, so the lowered statement is an ordinary tree with statements —
// and the resume label the dispatcher jumps to — inside an expression. Neither
// a register nor a local survives the suspension, so `split_suspended_stmt`
// takes the statement apart at its suspensions:
//
//   * [intro.execution]/8, [expr.call]/8, [expr.ass]/1 — what is sequenced
//     before a suspension is evaluated before it, in its order, and kept in a
//     member of the frame: the value of a prvalue, the address of a glvalue,
//     a class prvalue as the object it is. `&&`, `||` and `?:` become jumps,
//     so that only the operands the program evaluates run.
//   * [class.temporary]/4, [expr.await]/5 — a temporary of the
//     full-expression is built in a member of the frame and destroyed where
//     the full-expression ends, in reverse order of construction, the
//     awaiters included. A flag for each says which are alive, for an
//     exception or a `destroy()` in the middle ("the end of `__temps_N`").
//
// What follows the last suspension stays an expression.
//
// The work is done here, on the Tree IR, because only here every conversion,
// chosen constructor and temporary of an operand is spelled out; both
// executors run the result as ordinary statements.

#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "ir/lower_internal.h"
#include "ir/object_init.h"
#include "ir/result_lend.h"

namespace ir {
namespace detail {

constexpr std::string_view kResumeLabel = "__coro_resume_";
constexpr std::string_view kTemporaries = "__temps_";
// The `Block` that says how an awaiter ends, in its protocol.
constexpr std::string_view kAwaiterEnd = "__awaiter_end";
// A `Block` around a statement of a protocol: its temporaries are its own.
// They are gone when the coroutine is suspended — which may destroy it, so
// nothing behind `await_suspend` may touch the frame.
constexpr std::string_view kOwnStatement = "__own_statement";
// A `Block` around a declaration that extends temporaries: its `cleanup` ends
// them, with the local instead of the full-expression.
constexpr std::string_view kExtended = "__extended";

bool has_prefix(std::string_view s, std::string_view prefix) {
    return s.substr(0, prefix.size()) == prefix;
}

bool holds_resume_label(const IrNode& n) {
    if (n.kind == IrKind::Label && has_prefix(n.label_name, kResumeLabel)) return true;
    for (const auto& c : n.children)
        if (c && holds_resume_label(*c)) return true;
    return false;
}

int frame_field_named(const Class& frame, std::string_view name) {
    for (std::size_t i = 0; i < frame.fields.size(); ++i)
        if (frame.fields[i].name == name) return static_cast<int>(i);
    return -1;
}

TypePtr referred(TypePtr t) {
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    return t;
}

bool is_class_object(TypePtr t) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    return t && t->kind == TypeKind::Struct && t->class_def;
}

// [expr.ass]/1, [over.match.oper]/2 — `a = b`, `a += b`: the right operand is
// sequenced before the left one, an overloaded operator's included; written
// as a call (`a.operator=(b)`) the object comes first, as in any call.
bool is_assignment_operator_call(const IrNode& n) {
    if ((n.kind != IrKind::Call && n.kind != IrKind::VirtualCall) || !n.callee
        || n.children.size() != 2 || !n.ast_back || n.ast_back->kind != NodeKind::BinaryOp)
        return false;
    const std::string_view name = n.callee->name;
    return has_prefix(name, "operator") && name.back() == '=' && name != "operator=="
           && name != "operator!=" && name != "operator<=" && name != "operator>=";
}

// The order in which the children of `n` are evaluated.
std::vector<std::size_t> evaluation_order(const IrNode& n) {
    std::vector<std::size_t> order;
    const std::size_t k = n.children.size();
    if (k == 2 && (n.kind == IrKind::Assign || is_assignment_operator_call(n))) {
        order.push_back(1);
        order.push_back(0);
        return order;
    }
    for (std::size_t i = 0; i < k; ++i) order.push_back(i);
    if (n.kind == IrKind::Subscript && n.bool_value) std::reverse(order.begin(), order.end());
    return order;
}

// Does child `i` of `n` name an object, rather than give a value? `place`:
// `n` itself does.
bool is_place_slot(const IrNode& n, std::size_t i, bool place) {
    if (place && ((n.kind == IrKind::Ternary && i > 0)
                  || (n.kind == IrKind::ExprBlock && i + 1 == n.children.size())))
        return true;
    if (i != 0 || n.children.empty() || !n.children[0]) return false;
    switch (n.kind) {
        case IrKind::LValueToRValue: case IrKind::FieldAccess: case IrKind::MemberPtrAccess:
        case IrKind::Assign: case IrKind::ZeroFill: case IrKind::ExprStmt:
            return true;
        case IrKind::Subscript: {
            TypePtr t = referred(n.children[0]->type);
            return t && t->kind == TypeKind::Array;
        }
        case IrKind::UnaryOp:
            return n.un_op == UnOp::AddrOf || n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec
                   || n.un_op == UnOp::PostInc || n.un_op == UnOp::PostDec;
        default:
            return false;
    }
}

// The type of the value `n` gives when no object is asked for. A node that
// reads one keeps the declared type of what it reads (`Lowerer::rvalue_type`):
// `(LValueToRValue (Call operator[]))` of type `int&` is an `int`.
TypePtr value_type(const IrNode& n) {
    switch (n.kind) {
        case IrKind::LValueToRValue: case IrKind::BinaryOp:
            return referred(n.type);
        case IrKind::UnaryOp:
            return n.un_op == UnOp::AddrOf || n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec
                       ? n.type : referred(n.type);
        case IrKind::ExprBlock:
            return !n.children.empty() && n.children.back() && n.type
                           && n.type->kind == TypeKind::Reference
                       ? value_type(*n.children.back()) : n.type;
        case IrKind::Ternary:
            return n.children.size() == 3 && n.children[1] && n.type
                           && n.type->kind == TypeKind::Reference
                       ? value_type(*n.children[1]) : n.type;
        default:
            return n.type;
    }
}

bool is_place_kind(const IrNode& n) {
    switch (n.kind) {
        case IrKind::VarRef: case IrKind::GlobalRef: case IrKind::FieldAccess:
        case IrKind::Subscript: case IrKind::MemberPtrAccess:
            return true;
        case IrKind::UnaryOp:
            return n.un_op == UnOp::Deref;
        default:
            return false;
    }
}

}  // namespace detail

using namespace detail;

struct Lowerer::SuspendSplitter {
    Lowerer& lw;
    const Node& src;
    Variable* frame_var;
    Class* frame;

    // A temporary of the statement, in the frame: its member (-1: not made
    // yet), or the object it is built as a part of.
    std::unordered_map<const Variable*, int> homes;
    std::unordered_map<const Variable*, size_t> built_as_part;
    std::vector<IrNodePtr> places;
    // Objects declared without a value whose construction no statement marks:
    // complete when the block that declares them yields, never at once.
    std::vector<const Variable*> bare_storage;
    std::map<std::pair<const Variable*, int>, int> flags;
    std::vector<int> all_flags;

    // The temporaries of one full-expression, each with the position where it
    // came to life. `unwind_only`: a part of an unfinished object.
    struct Ending {
        std::size_t position = 0;
        IrNodePtr stmt;
        bool unwind_only = false;
    };
    using Endings = std::vector<Ending>;
    std::vector<Endings*> open;
    Endings unwind;                    // in the order they run
    std::vector<IrNodePtr> extended;   // of the temporaries that go on living

    std::unordered_set<const IrNode*> suspended;   // nodes that hold a suspension
    std::unordered_map<const Variable*, std::size_t> born;
    // Of the array of a list that ends at two places: where it is declared,
    // the place of what an element that throws leaves of it.
    std::unordered_map<const Variable*, std::size_t> begun;
    std::unordered_map<const IrNode*, std::size_t> position_of;
    std::vector<IrNodePtr> out;
    std::string failure;

    SuspendSplitter(Lowerer& l, const Node& s, Variable* fv, Class* fc)
        : lw(l), src(s), frame_var(fv), frame(fc) {}

    // ----- Building blocks -------------------------------------------------

    IrNodePtr node(IrKind k) { return lw.make_node(k, src); }
    static IrNodePtr clone(const IrNode& n) {
        auto c = std::make_unique<IrNode>();
        copy_ir_payload(*c, n);
        for (const auto& k : n.children) c->children.push_back(k ? clone(*k) : nullptr);
        for (const auto& k : n.cleanup) c->cleanup.push_back(k ? clone(*k) : nullptr);
        return c;
    }
    // A node taken out of the tree stays allocated while the statement is
    // split: `suspended` and `position_of` know nodes by address.
    std::vector<IrNodePtr> retired;
    void replace(IrNodePtr& n, IrNodePtr by) {
        retired.push_back(std::move(n));
        n = std::move(by);
    }
    TypePtr int_type() { return lw.module_->types.int_t(::target::IntKind::Int); }

    IrNodePtr int_const(std::int64_t v) {
        auto n = node(IrKind::IntConst);
        n->int_value = v;
        n->type = int_type();
        return n;
    }
    IrNodePtr nothing() {
        auto n = int_const(0);
        n->type = lw.module_->types.void_t();
        return n;
    }
    IrNodePtr stmt(IrNodePtr e) {
        auto s = node(IrKind::ExprStmt);
        s->children.push_back(std::move(e));
        return s;
    }
    IrNodePtr load(IrNodePtr place, TypePtr t) {
        auto n = node(IrKind::LValueToRValue);
        n->type = t;
        n->children.push_back(std::move(place));
        return n;
    }
    IrNodePtr unary(UnOp op, TypePtr t, IrNodePtr e) {
        auto n = node(IrKind::UnaryOp);
        n->un_op = op;
        n->type = t;
        n->children.push_back(std::move(e));
        return n;
    }
    IrNodePtr store(IrNodePtr place, IrNodePtr value) {
        auto n = node(IrKind::Assign);
        n->type = place->type;
        n->children.push_back(std::move(place));
        n->children.push_back(std::move(value));
        return n;
    }
    IrNodePtr variable(Variable* v) {
        auto n = node(IrKind::VarRef);
        n->var_ref = v;
        n->type = v->type;
        return n;
    }
    IrNodePtr member(int field, TypePtr as = nullptr) {
        auto n = node(IrKind::FieldAccess);
        n->class_ref = frame;
        n->field_index = static_cast<std::uint32_t>(field);
        n->type = as ? as : frame->fields[static_cast<std::size_t>(field)].type;
        n->children.push_back(unary(UnOp::Deref, lw.module_->types.struct_of(frame),
                                    load(variable(frame_var), frame_var->type)));
        return n;
    }
    IrNodePtr set_flag(int field, int v) { return stmt(store(member(field), int_const(v))); }

    int new_field(TypePtr t, std::string_view what) {
        const int i = static_cast<int>(frame->fields.size());
        Field f;
        f.name = lw.st_.intern(std::string(what) + std::to_string(i));
        f.type = t;
        f.start_loc = src.start_loc;
        f.constructed_by_owner = true;
        frame->fields.push_back(f);
        frame->field_origin.push_back(frame);
        frame->field_init_ast.push_back(nullptr);
        if (!frame->field_init_ir.empty()) frame->field_init_ir.push_back(nullptr);
        if (!frame->field_init_empty.empty()) frame->field_init_empty.push_back(false);
        if (!frame->field_init_cleanup.empty()) frame->field_init_cleanup.push_back(nullptr);
        if (!frame->field_init_sibling.empty()) frame->field_init_sibling.push_back(false);
        if (!frame->field_union_rep.empty()) frame->field_union_rep.push_back(-1);
        return i;
    }
    int new_flag() {
        const int f = new_field(int_type(), "__due_");
        all_flags.push_back(f);
        return f;
    }
    int flag_of(const Variable* v, int index) {
        auto [it, fresh] = flags.insert({{v, index}, -1});
        if (fresh) it->second = new_flag();
        return it->second;
    }
    // `if (flag) { flag = 0; <s> }`
    IrNodePtr if_due(int flag, IrNodePtr s) {
        auto then = node(IrKind::Block);
        then->children.push_back(set_flag(flag, 0));
        then->children.push_back(std::move(s));
        auto n = node(IrKind::If);
        n->children.push_back(load(member(flag), int_type()));
        n->children.push_back(std::move(then));
        return n;
    }
    // `if (group) { <ends>; group = 0; }`
    IrNodePtr if_under_way(int group, std::vector<IrNodePtr> ends) {
        auto run = node(IrKind::Block);
        run->children = std::move(ends);
        run->children.push_back(set_flag(group, 0));
        auto gate = node(IrKind::If);
        gate->children.push_back(load(member(group), int_type()));
        gate->children.push_back(std::move(run));
        return gate;
    }
    IrNodePtr go_to(std::string_view label) {
        auto n = node(IrKind::Goto);
        n->label_name = label;
        return n;
    }
    void put_label(std::string_view name) {
        auto n = node(IrKind::Label);
        n->label_name = name;
        n->children.push_back(node(IrKind::Block));
        out.push_back(std::move(n));
    }
    std::string_view new_label(std::string_view what) {
        return lw.st_.intern(std::string(what) + std::to_string(++lw.suspend_labels_));
    }
    void fail(std::string why) {
        if (failure.empty()) failure = std::move(why);
    }

    bool is_built_here(const Variable* v) const {
        auto it = spans.find(v);
        return it != spans.end() && it->second.built;
    }

    // The members of the frame that hold the address of what a `new T{…}` or
    // `new T[n]{…}` under way initialises.
    std::unordered_set<std::uint32_t> new_storage;
    bool is_new_storage(const IrNode& p) const {
        if (p.kind != IrKind::LValueToRValue || p.children.empty() || !p.children[0]) return false;
        const IrNode& m = *p.children[0];
        return m.kind == IrKind::FieldAccess && m.class_ref == frame
               && new_storage.count(m.field_index) != 0 && is_stable_place(m);
    }

    // Is `n` an object of the frame, or one of static storage: a place whose
    // evaluation reads nothing that can change?
    bool is_stable_place(const IrNode& n) const {
        switch (n.kind) {
            case IrKind::GlobalRef:
                return true;
            case IrKind::VarRef:
                // (or the object a store under way builds: `built_value`)
                return n.var_ref && (n.var_ref->is_static || n.var_ref->is_thread_local
                                     || is_built_here(n.var_ref));
            case IrKind::FieldAccess:
                return !n.children.empty() && n.children[0] && is_stable_place(*n.children[0]);
            case IrKind::Subscript: {
                TypePtr t = n.children.size() == 2 && n.children[0] && n.children[1]
                                ? referred(n.children[0]->type) : nullptr;
                return t && n.children[1]->kind == IrKind::IntConst
                       && (t->kind == TypeKind::Array ? is_stable_place(*n.children[0])
                                                      : is_new_storage(*n.children[0]));
            }
            case IrKind::UnaryOp: {
                if (n.un_op != UnOp::Deref || n.children.empty() || !n.children[0]) return false;
                if (is_new_storage(*n.children[0])) return true;
                const IrNode* p = n.children[0].get();
                if (p->kind == IrKind::LValueToRValue && !p->children.empty())
                    p = p->children[0].get();
                return p && p->kind == IrKind::VarRef && p->var_ref == frame_var;
            }
            default:
                return false;
        }
    }

    // ----- Which temporaries cross a suspension ----------------------------

    // `split`: it is an aggregate with a suspension in its initializer.
    // `parts`: how many of its elements are marked as they are completed.
    struct Span {
        std::size_t first = 0, last = 0;
        bool built = false, cleaned = false, unwound = false, split = false;
        int parts = 0;
    };
    // The objects the landing cleanup of a split `try` destroys: it runs from
    // the frame.
    void note_unwound(const IrNode& n) {
        if (n.kind == IrKind::VarRef && n.var_ref) {
            auto it = spans.find(n.var_ref);
            if (it != spans.end()) it->second.unwound = true;
        }
        for (const auto& c : n.children)
            if (c) note_unwound(*c);
    }
    std::unordered_map<const Variable*, Span> spans;
    std::vector<std::size_t> suspensions;
    std::size_t clock = 0;

    void see(const Variable* v) {
        if (!v || v == frame_var || v->is_static || v->is_thread_local) return;
        auto it = spans.insert({v, Span{}}).first;
        ++clock;
        if (it->second.first == 0) it->second.first = clock;
        it->second.last = clock;
    }

    static bool is_own_statement(const IrNode& n) {
        return n.kind == IrKind::Block && n.label_name == kOwnStatement && !holds_resume_label(n);
    }

    // `v.T(args)`: the object is there once the call returns.
    static const Variable* constructed_object(const IrNode& n) {
        if (n.kind != IrKind::Call || !n.callee || !n.callee->is_constructor
            || n.children.empty() || !n.children[0])
            return nullptr;
        const IrNode& a = *n.children[0];
        return a.kind == IrKind::UnaryOp && a.un_op == UnOp::AddrOf && !a.children.empty()
                       && a.children[0] && a.children[0]->kind == IrKind::VarRef
                   ? a.children[0]->var_ref : nullptr;
    }
    static bool is_storage(const IrNode& n) {
        return n.kind == IrKind::VarDecl && (n.children.empty() || !n.children[0]);
    }

    bool scan(const IrNode& n) {
        if (is_own_statement(n)) return false;
        bool holds = false;
        if (n.kind == IrKind::Label && has_prefix(n.label_name, kResumeLabel)) {
            holds = true;
            suspensions.push_back(++clock);
        }
        if (n.kind == IrKind::Try || n.kind == IrKind::New || n.kind == IrKind::Throw) position_of[&n] = ++clock;
        const bool builds = n.var_ref && (n.kind == IrKind::VarDecl || n.kind == IrKind::Materialize
                                          || n.kind == IrKind::Construct);
        const bool list = (n.kind == IrKind::Construct && !n.callee) || n.new_array_init_block;
        const Variable* object = constructed_object(n);
        std::vector<std::size_t> order = evaluation_order(n);
        // An object built through a pointer: the pointer is known first
        // (`reach_elements`).
        if (n.kind == IrKind::Assign && order.size() == 2 && n.children[0] && n.children[1]
            && n.children[0]->kind == IrKind::UnaryOp && n.children[0]->un_op == UnOp::Deref
            && n.children[0]->type && n.children[0]->type->kind == TypeKind::Struct
            && !result_lend::is_assignment_store(n) && holds_resume_label(*n.children[1]))
            std::swap(order[0], order[1]);
        for (std::size_t i : order) {
            if (!n.children[i] || (object && i == 0)) continue;
            if (scan(*n.children[i])) holds = true;
            if (list) position_of[n.children[i].get()] = ++clock;   // the element is complete
        }
        // The declaration of a storage that is filled later is no use of it.
        if (n.var_ref && !is_storage(n)) see(n.var_ref);
        if (object) see(object);
        if (builds) {
            spans.insert({n.var_ref, Span{}});
            auto it = spans.find(n.var_ref);
            if (it != spans.end()) it->second.built = true;
            // An aggregate is initialised element by element around the
            // suspensions in it (`store_elements`).
            const IrNode* init = n.kind != IrKind::Construct && !n.children.empty()
                                     ? n.children[0].get() : nullptr;
            if (init && it != spans.end() && builds_elements(*init))
                it->second.split = true;
            born[n.var_ref] = clock;
        }
        if (n.ctor_progress_var && !n.ctor_progress_guard) {
            if (n.ctor_progress_index == 0) begun.insert({n.ctor_progress_var, born[n.ctor_progress_var]});
            born[n.ctor_progress_var] = ++clock;
            auto it = spans.find(n.ctor_progress_var);
            if (it != spans.end())
                it->second.parts = std::max({it->second.parts, n.ctor_progress_index + 1, 2 * n.ctor_progress_whole});
        }
        if (n.kind == IrKind::Block && n.label_name == kAwaiterEnd) position_of[&n] = ++clock;
        for (const auto& c : n.cleanup) {
            if (!c) continue;
            scan(*c);
            if (holds || n.label_name == kExtended)
                if (const Variable* v = cleanup_target(c.get())) {
                    auto it = spans.find(v);
                    if (it != spans.end()) it->second.cleaned = true;
                }
        }
        if (holds && n.kind == IrKind::Try && n.children.size() > 1 && n.children[1])
            note_unwound(*n.children[1]);
        if (holds) suspended.insert(&n);
        return holds;
    }

    bool holds(const IrNodePtr& n) const { return n && suspended.count(n.get()) != 0; }

    void choose_homes() {
        for (const auto& kv : spans) {
            const Span& s = kv.second;
            if (!s.built) continue;
            bool crosses = s.cleaned || s.unwound || s.split;
            // A temporary lives to the end of the full-expression, whoever
            // keeps its address; one handed over to its consumer
            // (`relocated_by_read`) to that read.
            for (std::size_t p : suspensions)
                if (s.first != 0 && s.first < p && (p < s.last || !kv.first->relocated_by_read)) crosses = true;
            for (const Variable* v : lw.extended_temps_.vars)
                if (v == kv.first) crosses = true;
            if (crosses) homes[kv.first] = -1;
        }
    }

    // The member of the frame `v` lives in, declared on first use.
    IrNodePtr home_place(const Variable* v, TypePtr as) {
        auto at = built_as_part.find(v);
        if (at != built_as_part.end()) {
            IrNodePtr p = clone(*places[at->second]);
            if (as) p->type = as;
            return p;
        }
        int& field = homes[v];
        if (field < 0) field = new_field(v->type, "__temp_");
        return member(field, as);
    }
    // The temporaries an initializer under way is built through: locals.
    std::unordered_set<const Variable*> through;
    bool is_homed(const Variable* v) const {
        return v && homes.count(v) != 0 && !through.count(v);
    }
    // Is `v` destroyed at the end of its full-expression?
    bool is_cleaned(const Variable* v) const {
        auto it = spans.find(v);
        return it != spans.end() && it->second.cleaned;
    }
    int marked_parts(const Variable* v) const {
        auto it = spans.find(v);
        return it != spans.end() ? it->second.parts : 0;
    }

    // ----- Temporaries become members of the frame --------------------------

    // `v` built by `build`, whose only read hands the object over: the store
    // builds it in its destination (result_lend.h).
    IrNodePtr built_value(Variable* v, IrNodePtr build) {
        v->relocated_by_read = true;
        auto eb = node(IrKind::ExprBlock);
        eb->type = v->type;
        eb->children.push_back(std::move(build));
        eb->children.push_back(load(variable(v), v->type));
        return eb;
    }

    static void forget_progress(IrNode& n, const Variable* v) {
        if (n.ctor_progress_var == v && !n.ctor_progress_guard) {
            n.ctor_progress_var = nullptr;
            n.ctor_progress_index = -1;
            n.ctor_progress_whole = 0;
        }
        for (auto& c : n.children)
            if (c) forget_progress(*c, v);
    }

    static bool names(const IrNode& n, const Variable* v) {
        if (n.var_ref == v) return true;
        for (const auto& c : n.children)
            if (c && names(*c, v)) return true;
        return false;
    }

    // The statement that builds the temporary `v` with the expression `e`
    // (a `Materialize` or a `Construct` that names it).
    IrNodePtr build_in_frame(IrNodePtr e, Variable* v) {
        forget_progress(*e, v);
        const bool held = holds(e);
        IrNodePtr value;
        const IrNode* init = e->kind == IrKind::Materialize && e->children.size() == 1
                                 ? e->children[0].get() : nullptr;
        if (init && (init->kind != IrKind::Ternary || builds_elements(*init)) && !names(*init, v)
            && (!is_class_object(v->type) || init->kind == IrKind::Call
                || init->kind == IrKind::VirtualCall
                || (init->kind == IrKind::Construct && !init->callee) || builds_elements(*init))) {
            value = std::move(e->children[0]);
            retired.push_back(std::move(e));
        } else if (is_class_object(v->type)) {
            value = built_value(v, stmt(std::move(e)));
            if (held) {
                suspended.insert(value.get());
                suspended.insert(value->children[0].get());
            }
        } else {
            value = std::move(e);   // reads back what it stores
        }
        IrNodePtr place = home_place(v, v->type);
        IrNodePtr s = stmt(store(std::move(place), std::move(value)));
        if (held) {
            suspended.insert(s.get());
            suspended.insert(s->children[0].get());
        }
        return s;
    }

    // The place of `v`, once `s` has built it.
    IrNodePtr built_place(IrNodePtr s, Variable* v) {
        const bool held = holds(s);
        auto eb = node(IrKind::ExprBlock);
        eb->type = lw.module_->types.reference_to(v->type, RefKind::LValue);
        eb->children.push_back(std::move(s));
        if (is_cleaned(v)) eb->children.push_back(set_flag(flag_of(v, 0), 1));
        eb->children.push_back(unary(UnOp::AddrOf, eb->type, home_place(v, v->type)));
        if (held) suspended.insert(eb.get());
        TypePtr t = v->type;
        IrNodePtr p = unary(UnOp::Deref, t, std::move(eb));
        if (held) suspended.insert(p.get());
        return p;
    }

    void normalize_children(IrNode& n, bool place = false) {
        const std::size_t outer = bare_storage.size();
        for (std::size_t i = 0; i < n.children.size(); ++i)
            if (n.children[i]) normalize(n.children[i], is_place_slot(n, i, place));
        if (n.kind != IrKind::ExprBlock || n.children.empty()) return;
        for (; bare_storage.size() > outer; bare_storage.pop_back())
            n.children.insert(n.children.end() - 1,
                              set_flag(flag_of(bare_storage.back(), 0), 1));
    }

    // `place` as the way out of the expression names it, from another
    // activation: in the frame, whatever it is built through.
    IrNodePtr settled(const IrNode& place) {
        IrNodePtr p = clone(place);
        std::unordered_set<const Variable*> outer;
        outer.swap(through);
        normalize(p, true);
        outer.swap(through);
        return p;
    }

    // Is `init` an aggregate with a class object up to its last suspension,
    // an object that can only be built where it stays?
    bool builds_elements(const IrNode& init) {
        if (!suspended.count(&init)) return false;
        if (init.kind == IrKind::ExprBlock)
            return !init.children.empty() && init.children.back()
                   && builds_elements(*init.children.back());
        if (init.kind == IrKind::Ternary)
            return init.children.size() == 3 && init.children[1] && init.children[2]
                   && (builds_elements(*init.children[1]) || builds_elements(*init.children[2]));
        if (init.kind != IrKind::Construct || init.callee) return false;
        std::size_t last = 0;
        for (std::size_t i = 0; i < init.children.size(); ++i)
            if (holds(init.children[i])) last = i;
        for (std::size_t i = 0; i <= last && i < init.children.size(); ++i)
            if (init.children[i] && is_class_object(init.children[i]->type)
                && must_stay_in_place(init.children[i]->type))
                return true;
        return false;
    }

    IrNodePtr held(IrNodePtr s) {
        suspended.insert(s.get());
        if (s->kind == IrKind::ExprStmt) suspended.insert(s->children[0].get());
        return s;
    }

    // `place = init` with such an `init`: brought to `T{…}` on a place of the
    // frame. Null when it is there.
    IrNodePtr reach_elements(IrNode& assign) {
        if (assign.kind != IrKind::Assign || assign.children.size() != 2 || !assign.children[0]
            || !assign.children[1] || result_lend::is_assignment_store(assign)
            || !builds_elements(*assign.children[1]))
            return nullptr;
        IrNodePtr& place = assign.children[0];
        IrNodePtr& init = assign.children[1];
        auto eb = node(IrKind::ExprBlock);
        eb->type = lw.module_->types.void_t();
        if (!is_stable_place(*place)) {
            // `*p = T{…}`: the object is where `p` points now.
            if (place->kind != IrKind::UnaryOp || place->un_op != UnOp::Deref || !place->type
                || place->type->kind != TypeKind::Struct || !place->children[0]
                || holds(place))
                return nullptr;
            TypePtr pt = lw.module_->types.pointer_to(place->type);
            const int f = new_field(pt, "__temp_");
            new_storage.insert(static_cast<std::uint32_t>(f));
            TypePtr t = place->type;
            IrNodePtr p = std::move(place->children[0]);
            if (value_type(*p)->kind == TypeKind::Reference || is_place_kind(*p)) return nullptr;
            eb->children.push_back(stmt(store(member(f), std::move(p))));
            eb->children.push_back(held(stmt(store(unary(UnOp::Deref, t, load(member(f), pt)),
                                                   std::move(init)))));
        } else if (init->kind == IrKind::Ternary) {
            auto n = node(IrKind::If);
            n->children.push_back(std::move(init->children[0]));
            for (std::size_t i = 1; i < 3; ++i) {
                const bool h = holds(init->children[i]);
                IrNodePtr s = stmt(store(clone(*place), std::move(init->children[i])));
                n->children.push_back(h ? held(std::move(s)) : std::move(s));
            }
            eb->children.push_back(held(std::move(n)));
        } else if (init->kind == IrKind::ExprBlock) {
            for (std::size_t i = 0; i + 1 < init->children.size(); ++i)
                if (init->children[i]) eb->children.push_back(std::move(init->children[i]));
            eb->children.push_back(
                held(stmt(store(std::move(place), std::move(init->children.back())))));
        } else {
            return nullptr;
        }
        eb->children.push_back(nothing());
        suspended.insert(eb.get());
        return eb;
    }

    // `place = {}` for what a list leaves out: zeros, then the default member
    // initializers of its class. False when that is not one store each.
    bool store_nothing_given(const IrNode& place, std::vector<IrNodePtr>& to) {
        TypePtr t = place.type;
        if (!t) return false;
        if (t->kind == TypeKind::Array) {
            for (std::size_t i = 0; i < t->array.size; ++i)
                if (!store_nothing_given(*subscript(clone(place), t->array.elem,
                                                    static_cast<std::int64_t>(i)), to))
                    return false;
            return true;
        }
        IrNodePtr value;
        if (t->kind == TypeKind::Struct) {
            value = node(IrKind::Construct);
            value->class_ref = t->class_def;
            value->type = t;
            value->bool_value = true;
        } else {
            value = lw.zero_init_const(t, src);
        }
        if (!value) return false;
        to.push_back(stmt(store(clone(place), std::move(value))));
        return true;
    }

    // The default member initializer of member `i`, on the object at `place`.
    void store_default(const IrNode& place, std::size_t i, std::vector<IrNodePtr>& to) {
        TypePtr pt = lw.module_->types.pointer_to(place.type);
        Variable* object = lw.mint_temp(pt, src, SlotPolicy::ConsumerOwns,
                                        TempSpec{"__aggr_nsdmi_this_", true, false});
        to.push_back(stmt(store(variable(object), unary(UnOp::AddrOf, pt, clone(place)))));
        auto n = node(IrKind::NsdmiInit);
        n->class_ref = place.type->class_def;
        n->field_index = static_cast<std::uint32_t>(i);
        n->var_ref = object;
        n->bool_value = true;
        to.push_back(std::move(n));
    }

    // `place = T{e1, …, eN}` with a class object up to its last suspension:
    // the elements are initialised where they are, one after the other
    // ([dcl.init.list]/4, [dcl.init.aggr]/7), those the list leaves out
    // included. Null when the store may stay as it is.
    IrNodePtr store_elements(IrNode& assign) {
        if (assign.kind != IrKind::Assign || assign.children.size() != 2
            || result_lend::is_assignment_store(assign) || !holds(assign.children[1])
            || !assign.children[0] || !is_stable_place(*assign.children[0]))
            return nullptr;
        IrNode& list = *assign.children[1];
        const IrNode& place = *assign.children[0];
        TypePtr t = referred(place.type);
        if (list.kind != IrKind::Construct || list.callee || !t || list.type != t) return nullptr;
        if (!builds_elements(list)) return nullptr;

        // The parts in their order, each with the statements that build it.
        struct Part {
            IrNodePtr place;
            IrNodePtr* child = nullptr;
            std::vector<IrNodePtr> stmts;
            bool in_union = false;   // nobody ends it
        };
        std::vector<Part> parts;
        if (t->kind == TypeKind::Struct) {
            const Class* cls = t->class_def;
            std::vector<IrNodePtr*> given;
            for (auto& c : list.children)
                if (c) given.push_back(&c);
            for (const AggregatePart& ap : aggregate_parts(list)) {
                if (ap.kind == AggregatePart::BaseValueInit) return nullptr;
                Part p;
                p.in_union = ap.field < cls->field_union_rep.size()
                             && cls->field_union_rep[ap.field] >= 0;
                p.place = node(IrKind::FieldAccess);
                p.place->class_ref = t->class_def;
                p.place->field_index = static_cast<std::uint32_t>(ap.field);
                p.place->type = cls->fields[ap.field].type;
                p.place->children.push_back(clone(place));
                p.place->children[0]->type = t;
                if (ap.kind == AggregatePart::Child) {
                    p.child = given[ap.child];
                } else if (ap.field < cls->field_init_ast.size() && cls->field_init_ast[ap.field]) {
                    // (its lowered form is made after the function bodies)
                    store_default(*p.place->children[0], ap.field, p.stmts);
                } else if (!store_nothing_given(*p.place, p.stmts)) {
                    return nullptr;
                }
                parts.push_back(std::move(p));
            }
        } else if (t->kind == TypeKind::Array) {
            for (std::size_t i = 0; i < t->array.size; ++i) {
                Part p;
                p.place = subscript(clone(place), t->array.elem, static_cast<std::int64_t>(i));
                if (i < list.children.size() && list.children[i])
                    p.child = &list.children[i];
                else if (!store_nothing_given(*p.place, p.stmts))
                    return nullptr;
                parts.push_back(std::move(p));
            }
        } else {
            return nullptr;
        }

        auto eb = node(IrKind::ExprBlock);
        eb->type = lw.module_->types.void_t();
        std::vector<int> partial;
        std::size_t at = 0;
        for (Part& p : parts) {
            IrNodePtr end = p.in_union ? nullptr : destruction_of(*settled(*p.place));
            if (p.child) {
                const bool held = holds(*p.child);
                at = position_of[p.child->get()];
                IrNodePtr s = stmt(store(std::move(p.place), std::move(*p.child)));
                if (held) {
                    suspended.insert(s.get());
                    suspended.insert(s->children[0].get());
                }
                eb->children.push_back(std::move(s));
            }
            for (auto& s : p.stmts) eb->children.push_back(std::move(s));
            if (end) partial.push_back(ends_early(*eb, at, std::move(end)));
        }
        for (int f : partial) eb->children.push_back(set_flag(f, 0));
        eb->children.push_back(nothing());
        suspended.insert(eb.get());
        return eb;
    }

    // `new T{e1, …}` of an aggregate, with a suspension among its elements:
    // the storage first, then the object where it is; on the way out of it
    // the storage goes ([expr.new]/26).
    IrNodePtr split_new_aggregate(IrNode& n) {
        if ((n.int_value != 2 && n.int_value != 5) || n.children.size() != 1 || !holds(n.children[0]) || !n.type
            || n.type->kind != TypeKind::Pointer || !n.type->pointee
            || n.type->pointee->kind != TypeKind::Struct
            || n.children[0]->kind != IrKind::Construct || n.children[0]->callee
            || n.children[0]->type != n.type->pointee)
            return nullptr;
        const int f = new_field(n.type, "__temp_");
        new_storage.insert(static_cast<std::uint32_t>(f));
        const int due = new_flag();
        auto storage = node(IrKind::New);
        copy_ir_payload(*storage, n);
        storage->int_value = 0;
        storage->new_array_init_count = 1;   // its elements are stored below

        auto eb = node(IrKind::ExprBlock);
        eb->type = n.type;
        eb->children.push_back(stmt(store(member(f), std::move(storage))));
        eb->children.push_back(set_flag(due, 1));
        auto release = node(IrKind::Delete);
        release->type = lw.module_->types.void_t();
        release->bool_value = true;
        release->children.push_back(load(member(f), n.type));
        Ending e;
        e.position = position_of[&n];
        e.stmt = if_due(due, stmt(std::move(release)));
        e.unwind_only = true;
        open.back()->push_back(std::move(e));

        IrNodePtr s = stmt(store(unary(UnOp::Deref, n.type->pointee, load(member(f), n.type)),
                                 std::move(n.children[0])));
        suspended.insert(s.get());
        suspended.insert(s->children[0].get());
        eb->children.push_back(std::move(s));
        eb->children.push_back(set_flag(due, 0));
        eb->children.push_back(load(member(f), n.type));
        suspended.insert(eb.get());
        return eb;
    }

    // `throw T{e1, …}` with a class object up to its last suspension: the
    // exception object's storage first, then the object where it is. False
    // when the operand may stay as it is.
    bool split_throw(IrNode& n) {
        if (n.int_value != 0 || n.children.size() != 1 || !holds(n.children[0])
            || !builds_elements(*n.children[0]))
            return false;
        TypePtr t = n.children[0]->type;
        if (!t || t->kind != TypeKind::Struct) return false;
        TypePtr pt = lw.module_->types.pointer_to(t);
        const int f = new_field(pt, "__temp_");
        new_storage.insert(static_cast<std::uint32_t>(f));
        const int due = new_flag();
        auto storage = node(IrKind::New);
        storage->type = pt;
        storage->int_value = 7;
        auto eb = node(IrKind::ExprBlock);
        eb->type = pt;
        eb->children.push_back(stmt(store(member(f), std::move(storage))));
        eb->children.push_back(set_flag(due, 1));
        auto release = node(IrKind::Delete);
        release->type = lw.module_->types.void_t();
        release->int_value = 2;
        release->children.push_back(load(member(f), pt));
        Ending e;
        e.position = position_of[&n];
        e.stmt = if_due(due, stmt(std::move(release)));
        e.unwind_only = true;
        open.back()->push_back(std::move(e));
        eb->children.push_back(held(stmt(store(unary(UnOp::Deref, t, load(member(f), pt)),
                                               std::move(n.children[0])))));
        eb->children.push_back(set_flag(due, 0));
        eb->children.push_back(load(member(f), pt));
        suspended.insert(eb.get());
        n.children[0] = std::move(eb);
        n.int_value = 1;
        return true;
    }

    IrNodePtr subscript(IrNodePtr base, TypePtr elem, std::int64_t i) {
        auto n = node(IrKind::Subscript);
        n->type = elem;
        n->children.push_back(std::move(base));
        n->children.push_back(int_const(i));
        return n;
    }

    // The end of the object at `place`, an array's elements last first; null
    // when it takes nothing.
    IrNodePtr destruction_of(const IrNode& place) {
        TypePtr t = place.type;
        if (!t || !is_class_object(t)) return nullptr;
        if (t->kind == TypeKind::Array) {
            auto all = node(IrKind::Block);
            for (std::size_t i = t->array.size; i-- > 0;) {
                IrNodePtr e = destruction_of(
                    *subscript(clone(place), t->array.elem, static_cast<std::int64_t>(i)));
                if (!e) return nullptr;
                all->children.push_back(std::move(e));
            }
            return all;
        }
        Function* dtor = lw.find_dtor(t->class_def);
        if (!dtor) return nullptr;
        return lw.build_complete_destruction(t->class_def, t, dtor,
                                             [&]() { return clone(place); }, src);
    }

    // From here on in `list`, `end` is due if the expression is left early.
    // The flag that says so.
    int ends_early(IrNode& list, std::size_t at, IrNodePtr end) {
        const int f = new_flag();
        list.children.push_back(set_flag(f, 1));
        Ending e;
        e.position = at;
        e.stmt = if_due(f, std::move(end));
        e.unwind_only = true;
        open.back()->push_back(std::move(e));
        return f;
    }

    // `new T[n]{e1, …, ek}` with a suspension in an element. Both executors
    // run the block as one: the allocation, the stores, the elements the list
    // leaves out, and on an exception the end of what is built and of the
    // storage ([expr.new]/24, /26). Taken apart, each step is spelled out.
    // Null when the block may stay as it is.
    IrNodePtr split_new_array(IrNode& n) {
        bool inside = false;
        for (std::size_t i = 1; i < n.children.size(); ++i)
            if (holds(n.children[i])) inside = true;
        if (!inside) return nullptr;
        IrNode* nw = n.children[0].get();
        while (nw && (nw->kind == IrKind::ExprStmt || nw->kind == IrKind::Materialize)
               && !nw->children.empty())
            nw = nw->children[0].get();
        if (!nw || nw->kind != IrKind::New || !nw->type || !nw->type->pointee
            || nw->children.empty() || !nw->children[0] || !is_homed(n.var_ref)) {
            fail("`new` with a brace list of this shape");
            return nullptr;
        }
        const TypePtr elem = nw->type->pointee;
        const bool placement = nw->int_value == 6;
        const std::int64_t listed = nw->new_array_init_count;
        IrNode& count = *nw->children[0];
        IrNodePtr tail;
        if (is_class_object(elem)
            && !(count.kind == IrKind::IntConst && count.int_value <= listed)) {
            // The others are built behind the last of the list: as a
            // placement `new` of their own.
            const TypePtr ct = value_type(count);
            const int f = new_field(ct, "__kept_");
            tail = node(IrKind::New);
            copy_ir_payload(*tail, *nw);
            tail->int_value = 6;
            tail->new_array_init_count = 0;
            auto left = node(IrKind::BinaryOp);
            left->bin_op = BinOp::Sub;
            left->type = ct;
            left->children.push_back(load(member(f), ct));
            left->children.push_back(int_const(listed));
            left->children[1]->type = ct;
            tail->children.push_back(std::move(left));
            tail->children.push_back(
                unary(UnOp::AddrOf, nw->type,
                      subscript(load(variable(n.var_ref), nw->type), elem, listed)));
            for (std::size_t i = placement ? 2 : 1; i < nw->children.size(); ++i)
                tail->children.push_back(nw->children[i] ? clone(*nw->children[i]) : nullptr);
            const bool held = holds(nw->children[0]);
            auto kept = node(IrKind::ExprBlock);
            kept->type = ct;
            kept->children.push_back(stmt(store(member(f), std::move(nw->children[0]))));
            if (held) {
                suspended.insert(kept.get());
                suspended.insert(kept->children[0].get());
                suspended.insert(kept->children[0]->children[0].get());
            }
            kept->children.push_back(load(member(f), ct));
            nw->children[0] = std::move(kept);
        }
        // The allocation builds no element.
        if (is_class_object(elem)) nw->new_array_init_count = 0xFFFFFFFFu;

        auto eb = node(IrKind::ExprBlock);
        eb->type = n.type;
        eb->children.push_back(std::move(n.children[0]));
        normalize(eb->children[0], false);
        IrNodePtr array = load(home_place(n.var_ref, nullptr), n.var_ref->type);
        new_storage.insert(array->children[0]->field_index);

        // A non-throwing allocation function that failed: null, and nothing
        // is initialised ([expr.new]/20).
        auto built = node(IrKind::Block);
        std::vector<int> partial;
        if (!placement) {
            auto release = node(IrKind::Delete);
            release->type = lw.module_->types.void_t();
            release->int_value = 1;
            release->bool_value = true;
            release->children.push_back(clone(*array));
            partial.push_back(ends_early(*built, position_of[eb->children[0].get()], stmt(std::move(release))));
        }
        for (std::size_t i = 1; i + 1 < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            const std::size_t at = position_of[n.children[i].get()];
            IrNodePtr end;
            IrNode* s = n.children[i].get();
            if (s->kind == IrKind::ExprStmt && s->children[0]
                && s->children[0]->kind == IrKind::Assign && s->children[0]->children[0]) {
                normalize(s->children[0]->children[0], true);
                end = destruction_of(*settled(*s->children[0]->children[0]));
            }
            built->children.push_back(std::move(n.children[i]));
            normalize(built->children.back(), false);
            if (end) partial.push_back(ends_early(*built, at, std::move(end)));
        }
        if (tail) {
            built->children.push_back(stmt(std::move(tail)));
            normalize(built->children.back(), false);
        }
        for (int f : partial) built->children.push_back(set_flag(f, 0));
        suspended.insert(built.get());
        auto some = node(IrKind::BinaryOp);
        some->bin_op = BinOp::Ne;
        some->type = lw.module_->types.bool_t();
        some->children.push_back(clone(*array));
        auto null = node(IrKind::NullPtrConst);
        null->type = array->type;
        some->children.push_back(std::move(null));
        auto gate = node(IrKind::If);
        gate->children.push_back(std::move(some));
        gate->children.push_back(std::move(built));
        suspended.insert(gate.get());
        eb->children.push_back(std::move(gate));
        eb->children.push_back(std::move(array));
        suspended.insert(eb.get());
        return eb;
    }

    void normalize(IrNodePtr& n, bool place) {
        if (n->kind == IrKind::Block && n->label_name == kOwnStatement) {
            n->label_name = {};
            if (!holds(n)) return;
        }
        // A temporary that is handed over to its consumer by the one read
        // behind the statements that build it: built in the destination.
        if (n->kind == IrKind::Assign && n->children.size() == 2 && n->children[0]
            && n->children[1] && n->children[1]->kind == IrKind::ExprBlock) {
            IrNode& eb = *n->children[1];
            const IrNode* tail = eb.children.empty() ? nullptr : eb.children.back().get();
            const IrNode* read = tail && tail->kind == IrKind::LValueToRValue
                                         && !tail->children.empty() ? tail->children[0].get()
                                                                    : nullptr;
            if (read && read->kind == IrKind::VarRef && is_homed(read->var_ref)
                && read->var_ref->relocated_by_read && is_stable_place(*n->children[0])) {
                IrNodePtr built_at = clone(*n->children[0]);
                built_at->type = read->var_ref->type;
                built_as_part[read->var_ref] = places.size();
                places.push_back(std::move(built_at));
                replace(eb.children.back(), nothing());
                eb.type = lw.module_->types.void_t();
                IrNodePtr body = std::move(n->children[1]);
                replace(n, std::move(body));
                normalize_children(*n);
                return;
            }
        }
        if (n->new_array_init_block && holds(n)) {
            if (IrNodePtr steps = split_new_array(*n)) {
                replace(n, std::move(steps));
                return;
            }
            if (!failure.empty()) return;
        }
        if (n->kind == IrKind::New)
            if (IrNodePtr steps = split_new_aggregate(*n)) {
                replace(n, std::move(steps));
                normalize_children(*n);
                return;
            }
        if (n->kind == IrKind::Throw && split_throw(*n)) return normalize_children(*n);
        if (IrNodePtr nearer = reach_elements(*n)) {
            replace(n, std::move(nearer));
            normalize_children(*n);
            return;
        }
        if (IrNodePtr elements = store_elements(*n)) {
            replace(n, std::move(elements));
            normalize_children(*n);
            return;
        }
        if (n->kind == IrKind::Block && n->label_name == kAwaiterEnd) {
            Ending e;
            e.position = position_of[n.get()];
            e.stmt = n->children.empty() ? nullptr : std::move(n->children[0]);
            if (e.stmt) open.back()->push_back(std::move(e));
            replace(n, node(IrKind::Block));
            return;
        }
        if (n->kind == IrKind::Block && n->label_name == kExtended) return split_extended(n);
        if (n->kind == IrKind::Try && holds(n)) return flatten_try(n);
        if (n->kind == IrKind::Block && !n->cleanup.empty() && holds(n)) return flatten_scope(n);

        Variable* v = n->var_ref;
        if ((n->kind == IrKind::Materialize || (n->kind == IrKind::Construct && n->callee))
            && is_homed(v)) {
            IrNodePtr s = build_in_frame(std::move(n), v);
            normalize_build(*s, v);
            n = built_place(std::move(s), v);
            if (!place) {
                const bool held = holds(n);
                n = load(std::move(n), v->type);
                if (held) suspended.insert(n.get());
            }
            return;
        }
        if (n->kind == IrKind::VarDecl && is_homed(v)) {
            const bool held = holds(n);
            IrNodePtr s;
            const bool plain = n->children.empty() || !n->children[0];
            const bool list = !plain && builds_elements(*n->children[0]);
            if (!list && (is_class_object(v->type) || v->type->kind == TypeKind::Array)) {
                IrNodePtr value = built_value(v, std::move(n));
                if (held) {
                    suspended.insert(value.get());
                    suspended.insert(value->children[0].get());
                }
                s = stmt(store(home_place(v, v->type), std::move(value)));
            } else if (!plain) {
                s = stmt(store(home_place(v, v->type), std::move(n->children[0])));
                retired.push_back(std::move(n));
            } else {
                replace(n, node(IrKind::Block));
                return;
            }
            if (held) {
                suspended.insert(s.get());
                suspended.insert(s->children[0].get());
            }
            normalize_build(*s, v);
            if (plain || !is_cleaned(v) || marked_parts(v)) {
                if (plain && is_cleaned(v) && !marked_parts(v)) bare_storage.push_back(v);
                n = std::move(s);
                return;
            }
            auto b = node(IrKind::Block);
            b->children.push_back(std::move(s));
            b->children.push_back(set_flag(flag_of(v, 0), 1));
            if (held) suspended.insert(b.get());
            n = std::move(b);
            return;
        }
        if (n->kind == IrKind::VarRef && is_homed(v)) {
            TypePtr t = n->type;
            replace(n, home_place(v, t));
            if (!place && v->type->kind != TypeKind::Reference
                && v->type->kind != TypeKind::Array && !is_class_object(v->type))
                n = load(std::move(n), v->type);
            return;
        }
        // The element or object `n` builds is complete behind it.
        Variable* owner = n->ctor_progress_guard ? nullptr : n->ctor_progress_var;
        const int index = n->ctor_progress_index, whole = n->ctor_progress_whole;
        if (owner && is_homed(owner)) {
            n->ctor_progress_var = nullptr;
            n->ctor_progress_index = -1;
            n->ctor_progress_whole = 0;
        } else {
            owner = nullptr;
        }
        normalize_children(*n, place);
        if (owner) {
            const bool held = holds(n);
            auto b = node(IrKind::Block);
            b->children.push_back(std::move(n));
            if (!whole) b->children.push_back(set_flag(flag_of(owner, index), 1));
            for (int k = 0; k < whole; ++k) {
                if (k != index) b->children.push_back(set_flag(flag_of(owner, k), 0));
                b->children.push_back(set_flag(flag_of(owner, whole + k), 1));
            }
            if (held) suspended.insert(b.get());
            n = std::move(b);
        }
    }

    // The initializer of a store built above; the local it is built through
    // stays one.
    void normalize_build(IrNode& s, const Variable* local) {
        const bool added = through.insert(local).second;
        normalize(s.children[0], false);
        if (added) through.erase(local);
    }

    // The statement of a `cleanup` list, on the frame: each destruction it
    // guards with "was that constructed?" asks the flag.
    // An array built as a whole is one object.
    IrNodePtr ending_of(IrNodePtr c, const Variable* target) {
        bool guarded = false;
        end_parts(c, target, target && marked_parts(target) <= 1, guarded);
        if (!guarded && is_homed(target)) c = if_due(flag_of(target, 0), std::move(c));
        return c;
    }
    void end_parts(IrNodePtr& n, const Variable* target, bool whole, bool& guarded) {
        const Variable* owner = n->ctor_progress_guard ? n->ctor_progress_var : nullptr;
        const int index = n->ctor_progress_index;
        if (owner && is_homed(owner)) {
            n->ctor_progress_var = nullptr;
            n->ctor_progress_index = -1;
            n->ctor_progress_guard = false;
            normalize_children(*n);
            if (whole && owner == target) return;
            guarded = true;
            n = if_due(flag_of(owner, index), std::move(n));
            return;
        }
        if (n->kind == IrKind::Block) {
            for (auto& s : n->children)
                if (s) end_parts(s, target, whole, guarded);
            for (auto& s : n->cleanup) {
                if (!s) continue;
                end_parts(s, target, whole, guarded);
                n->children.push_back(std::move(s));
            }
            n->cleanup.clear();
            return;
        }
        normalize(n, false);
    }

    // Close the innermost full-expression: what ends at its end, appended to
    // `at_end`, and on the way out of it, to `unwind`.
    void close(Endings& endings, std::vector<IrNodePtr>& at_end) {
        // (of two at one position the later noted came to life later)
        std::reverse(endings.begin(), endings.end());
        std::stable_sort(endings.begin(), endings.end(), [](const Ending& a, const Ending& b) {
            return a.position > b.position;
        });
        for (Ending& e : endings) {
            if (!e.unwind_only) at_end.push_back(clone(*e.stmt));
            unwind.push_back(std::move(e));
        }
        open.pop_back();
    }

    // The temporaries the declaration in `n` extends end when its local does,
    // or on the way out of the full-expression, in their place among its own.
    void split_extended(IrNodePtr& n) {
        n->label_name = {};
        std::vector<IrNodePtr> cleanup = std::move(n->cleanup);
        n->cleanup.clear();
        normalize_children(*n);
        Endings mine;
        for (auto& c : cleanup) {
            const Variable* v = c ? cleanup_target(c.get()) : nullptr;
            if (!v || !is_homed(v)) continue;
            Ending e;
            auto b = born.find(v);
            e.position = b != born.end() ? b->second : 0;
            e.stmt = ending_of(std::move(c), v);
            extended.push_back(clone(*e.stmt));
            mine.push_back(std::move(e));
        }
        unwind.insert(unwind.begin(), std::make_move_iterator(mine.begin()),
                      std::make_move_iterator(mine.end()));
        std::stable_sort(unwind.begin(), unwind.end(), [](const Ending& a, const Ending& b) {
            return a.position > b.position;
        });
    }

    // `{ stmts; } cleanup { ~t… }`
    void flatten_scope(IrNodePtr& n) {
        Endings mine;
        open.push_back(&mine);
        std::vector<IrNodePtr> cleanup = std::move(n->cleanup);
        n->cleanup.clear();
        normalize_children(*n);
        std::unordered_set<const Variable*> ended;
        for (std::size_t i = 0; i < cleanup.size(); ++i) {
            if (!cleanup[i]) continue;
            const Variable* v = cleanup_target(cleanup[i].get());
            if (!v) fail("a cleanup that names no object");
            // Nothing in the statement builds it.
            if (!is_homed(v)) continue;
            Ending e;
            // (the array of a list a second time: what an element that
            // throws leaves of it, `emit_frame_temp_dtors`)
            const auto& at = ended.insert(v).second ? born : begun;
            auto b = at.find(v);
            e.position = b != at.end() ? b->second : 0;
            e.stmt = ending_of(std::move(cleanup[i]), v);
            mine.push_back(std::move(e));
        }
        close(mine, n->children);
    }

    // `try { S } <cleanup of what was built before S>`: the parts of an
    // object that is not complete yet.
    void flatten_try(IrNodePtr& n) {
        IrNode* landing = n->children.size() == 2 && n->children[0] && n->children[1]
                                  && n->children[1]->kind == IrKind::Catch
                                  && !n->children[1]->children.empty()
                              ? n->children[1].get() : nullptr;
        IrNode* body = landing ? landing->children[0].get() : nullptr;
        // `catch (...) { operator delete(p); throw; }`, the same written as a
        // handler ([expr.new]/26).
        const bool rethrows = body && landing->int_value != kUnwindCleanupCatch && !landing->type
                              && !landing->var_ref && body->kind == IrKind::Block
                              && !body->children.empty() && body->children.back()
                              && body->children.back()->kind == IrKind::Throw
                              && body->children.back()->children.empty();
        if (!body || (landing->int_value != kUnwindCleanupCatch && !rethrows)) {
            fail("a suspension inside a handler of the same expression");
            return;
        }
        if (rethrows) body->children.pop_back();
        Ending e;
        e.position = position_of[n.get()];
        e.unwind_only = true;
        const int f = new_flag();
        e.stmt = if_due(f, ending_of(std::move(n->children[1]->children[0]), nullptr));
        open.back()->push_back(std::move(e));
        auto b = node(IrKind::Block);
        b->children.push_back(set_flag(f, 1));
        b->children.push_back(std::move(n->children[0]));
        b->children.push_back(set_flag(f, 0));
        suspended.insert(b.get());
        replace(n, std::move(b));
        normalize_children(*n);
    }

    // ----- What precedes a suspension is evaluated before it ----------------

    bool must_stay_in_place(TypePtr t) {
        while (t->kind == TypeKind::Array) t = t->array.elem;
        return lw.class_passed_by_address(t->class_def);
    }

    // Evaluate `e` now; what is left reads the result from the frame.
    void save(IrNodePtr& e, bool place) {
        if (!e) return;
        switch (e->kind) {
            case IrKind::IntConst: case IrKind::BoolConst: case IrKind::FloatConst:
            case IrKind::NullPtrConst: case IrKind::StringConst: case IrKind::FuncAddr:
            case IrKind::MemberOffsetConst: case IrKind::Placeholder: case IrKind::TypeId:
            case IrKind::IsConstantEvaluated:
                return;
            default:
                break;
        }
        TypePtr t = e->type;
        if (!t) return fail("an operand before a suspension has no type");
        if (place) {
            if (is_stable_place(*e)) return;
            // A bit-field has no address: its object is kept.
            if (e->kind == IrKind::FieldAccess && e->class_ref
                && e->field_index < e->class_ref->fields.size()
                && e->class_ref->fields[e->field_index].bit_width >= 0)
                return save(e->children[0], true);
            TypePtr object = referred(t);
            TypePtr ref = lw.module_->types.reference_to(object, RefKind::LValue);
            const int f = new_field(ref, "__kept_");
            out.push_back(stmt(store(member(f), unary(UnOp::AddrOf, ref, std::move(e)))));
            e = member(f, t);
            return;
        }
        const TypePtr declared = t;
        t = value_type(*e);
        if (t->kind == TypeKind::Void) {
            out.push_back(stmt(std::move(e)));
            e = nothing();
            return;
        }
        if (t->kind == TypeKind::Reference) {
            if (e->kind == IrKind::UnaryOp && e->un_op == UnOp::AddrOf && e->children[0]
                && is_stable_place(*e->children[0]))
                return;
            const int f = new_field(t, "__kept_");
            out.push_back(stmt(store(member(f), std::move(e))));
            e = unary(UnOp::AddrOf, t, member(f, t->pointee));
            return;
        }
        if (e->kind == IrKind::UnaryOp && e->un_op == UnOp::AddrOf && e->children[0]
            && is_stable_place(*e->children[0]))
            return;
        // An object its consumer builds in place, in a place that is not known
        // yet, can neither be kept elsewhere nor moved: it is built with its
        // owner, after the suspension.
        if (is_class_object(t) && must_stay_in_place(t)) return;
        if (is_place_kind(*e)) e = load(std::move(e), t);
        const int f = new_field(t, "__kept_");
        out.push_back(stmt(store(member(f), std::move(e))));
        e = load(member(f), declared);
    }

    // `if (<flag>) {} else goto l;`, or `if (<flag>) goto l;`
    void jump(int flag, bool when, std::string_view l) {
        auto n = node(IrKind::If);
        n->children.push_back(
            load(member(flag), frame->fields[static_cast<std::size_t>(flag)].type));
        if (when) {
            n->children.push_back(go_to(l));
        } else {
            n->children.push_back(node(IrKind::Block));
            n->children.push_back(go_to(l));
        }
        out.push_back(std::move(n));
    }
    int keep_condition(IrNodePtr& c) {
        TypePtr t = value_type(*c);
        if (is_place_kind(*c)) t = referred(t);
        const int f = new_field(t, "__kept_");
        if (is_place_kind(*c)) c = load(std::move(c), t);
        out.push_back(stmt(store(member(f), std::move(c))));
        c = load(member(f), t);
        return f;
    }

    // The statements of `n` (its last child is the value of an `ExprBlock`)
    // up to its last suspension.
    void hoist_list(IrNodePtr& n) {
        std::size_t last = 0;
        for (std::size_t i = 0; i < n->children.size(); ++i)
            if (holds(n->children[i])) last = i;
        std::vector<IrNodePtr> rest;
        for (std::size_t i = 0; i < last; ++i) {
            if (!n->children[i]) continue;
            if (holds(n->children[i])) hoist(n->children[i]);
            if (!n->children[i]) continue;
            // The storage of a local that is filled behind the suspension.
            (is_storage(*n->children[i]) ? rest : out).push_back(std::move(n->children[i]));
        }
        hoist(n->children[last]);
        if (n->kind == IrKind::ExprBlock && last + 1 == n->children.size() && rest.empty()) {
            IrNodePtr value = std::move(n->children[last]);
            replace(n, std::move(value));
            return;
        }
        for (std::size_t i = last; i < n->children.size(); ++i)
            if (n->children[i]) rest.push_back(std::move(n->children[i]));
        n->children = std::move(rest);
    }

    // Emit `n` up to and with its last suspension. What is left of it — null
    // for a statement of which nothing is — runs after that.
    void hoist(IrNodePtr& n) {
        if (!holds(n)) return;
        switch (n->kind) {
            case IrKind::Label: {
                // `l: S`
                std::vector<IrNodePtr> body = std::move(n->children);
                n->children.clear();
                n->children.push_back(node(IrKind::Block));
                out.push_back(std::move(n));
                if (!body.empty() && body[0] && !(body[0]->kind == IrKind::Block
                                                  && body[0]->children.empty()))
                    out.push_back(std::move(body[0]));
                n = nullptr;
                return;
            }
            case IrKind::Block:
            case IrKind::ExprBlock:
                return hoist_list(n);
            case IrKind::BinaryOp:
                if ((n->bin_op == BinOp::LogicalAnd || n->bin_op == BinOp::LogicalOr)
                    && holds(n->children[1])) {
                    hoist(n->children[0]);
                    const int f = keep_condition(n->children[0]);
                    const std::string_view end = new_label("__sus_end_");
                    jump(f, n->bin_op == BinOp::LogicalOr, end);
                    hoist(n->children[1]);
                    put_label(end);
                    return;
                }
                break;
            case IrKind::Ternary:
            case IrKind::If:
                if (n->children.size() >= 2
                    && (holds(n->children[1])
                        || (n->children.size() > 2 && holds(n->children[2])))) {
                    hoist(n->children[0]);
                    const int f = keep_condition(n->children[0]);
                    const std::string_view otherwise = new_label("__sus_else_");
                    const std::string_view end = new_label("__sus_end_");
                    const bool statement = n->kind == IrKind::If;
                    jump(f, false, otherwise);
                    for (std::size_t i = 1; i < 3 && i < n->children.size(); ++i) {
                        if (i == 2) put_label(otherwise);
                        if (n->children[i]) {
                            hoist(n->children[i]);
                            if (statement && n->children[i])
                                out.push_back(std::move(n->children[i]));
                        }
                        if (i == 1) out.push_back(go_to(end));
                    }
                    if (n->children.size() < 3) put_label(otherwise);
                    put_label(end);
                    if (statement) replace(n, nullptr);
                    return;
                }
                break;
            case IrKind::While: case IrKind::DoWhile: case IrKind::For: case IrKind::Try:
                return fail("a suspension inside a loop of one expression");
            default:
                break;
        }
        const std::vector<std::size_t> order = evaluation_order(*n);
        if (order.empty()) return;
        std::size_t last = 0;
        for (std::size_t k = 0; k < order.size(); ++k)
            if (holds(n->children[order[k]])) last = k;
        for (std::size_t k = 0; k <= last; ++k) {
            IrNodePtr& c = n->children[order[k]];
            hoist(c);
            if (k < last) save(c, is_place_slot(*n, order[k], false));
        }
        // What is left is evaluated from left to right.
        if (is_assignment_operator_call(*n) && last == 0) save(n->children[1], false);
    }
};

IrNodePtr Lowerer::lower_suspended_call(const Node& n) {
    const Node& protocol = *n.children[2];
    std::vector<IrNodePtr> before;
    for (std::size_t i = 0; i < protocol.children.size(); ++i) {
        if (!protocol.children[i]) continue;
        const Node& s = *protocol.children[i];
        const bool stores_awaiter = s.kind == NodeKind::ExprStmt && s.children.size() == 1
                                    && s.children[0] && s.children[0]->is_init_assign;
        if (stores_awaiter) {
            // Its temporaries are the enclosing full-expression's.
            auto store = make_node(IrKind::ExprStmt, s);
            store->children.push_back(lower_expr(*s.children[0]));
            before.push_back(std::move(store));
            continue;
        }
        // A suspension in it (an awaiter evaluated more than once, whose type
        // is not known) is the enclosing statement's.
        unsplit_stmt_ = &s;
        IrNodePtr lowered = lower_stmt(s);
        if (i + 1 == protocol.children.size() && s.kind == NodeKind::IfStmt) {
            auto end = make_node(IrKind::Block, s);
            end->label_name = kAwaiterEnd;
            end->children.push_back(std::move(lowered));
            lowered = std::move(end);
        } else if (s.kind == NodeKind::IfStmt) {
            auto own = make_node(IrKind::Block, s);
            own->label_name = kOwnStatement;
            own->children.push_back(std::move(lowered));
            lowered = std::move(own);
        }
        before.push_back(std::move(lowered));
    }
    IrNodePtr call = lower_call_expr(n);
    suspend_group_ = protocol.text;
    if (!call) return call;
    // Ahead of the call's first operand, so that the call keeps the shape its
    // consumers know; ahead of the call itself when it has none (a static
    // `await_resume`).
    IrNode* at = call.get();
    while (at && at->kind != IrKind::Call && at->kind != IrKind::VirtualCall)
        at = at->children.empty() ? nullptr : at->children[0].get();
    IrNodePtr* slot = at && !at->children.empty() && at->children[0] ? &at->children[0] : &call;
    auto eb = make_node(IrKind::ExprBlock, n);
    eb->type = (*slot)->type;
    eb->children = std::move(before);
    eb->children.push_back(std::move(*slot));
    *slot = std::move(eb);
    return call;
}

IrNodePtr Lowerer::split_suspended_stmt(IrNodePtr stmt, std::string_view group, const Node& n) {
    ExtendedTemps& kept = extended_temps_;
    if (!stmt || (kept.group.empty() && !holds_resume_label(*stmt))) return stmt;
    // A dispatch on a value (`switch`): the value is the full-expression.
    if (n.kind == NodeKind::SwitchStmt && stmt->kind == IrKind::Block && stmt->cleanup.empty())
        for (auto& c : stmt->children)
            if (c && holds_resume_label(*c)) {
                c = split_suspended_stmt(std::move(c), group, *n.children[0]);
                return stmt;
            }
    Variable* frame_var = coroutine_frame_param();
    Class* frame = frame_var ? frame_var->type->pointee->class_def : nullptr;
    if (!frame) return placeholder(n, "a suspension outside a coroutine's resume function");

    if (!kept.group.empty()) {
        auto keeps = make_node(IrKind::Block, n);
        keeps->label_name = kExtended;
        keeps->children.push_back(std::move(stmt));
        keeps->cleanup = std::move(kept.ends);
        stmt = std::move(keeps);
    }
    SuspendSplitter sp(*this, n, frame_var, frame);
    sp.scan(*stmt);
    sp.choose_homes();
    SuspendSplitter::Endings endings;
    sp.open.push_back(&endings);
    sp.normalize(stmt, false);
    std::vector<IrNodePtr> at_end;
    sp.close(endings, at_end);
    sp.hoist(stmt);
    if (!sp.failure.empty()) {
        report_lowering_error(diag_loc(n), "cannot lower this suspension: " + sp.failure);
        return placeholder(n, sp.failure);
    }
    const int under_way = group.empty() ? -1 : frame_field_named(*frame, group);
    const int alive = kept.group.empty() ? -1 : frame_field_named(*frame, kept.group);

    auto whole = make_node(IrKind::Block, n);
    for (int f : sp.all_flags) whole->children.push_back(sp.set_flag(f, 0));
    // Neither is due before its flags are cleared.
    if (alive >= 0) whole->children.push_back(sp.set_flag(alive, 1));
    if (under_way >= 0) whole->children.push_back(sp.set_flag(under_way, 1));
    for (auto& s : sp.out) whole->children.push_back(std::move(s));
    if (stmt) whole->children.push_back(std::move(stmt));
    for (auto& s : at_end) whole->children.push_back(std::move(s));
    if (under_way >= 0) {
        whole->children.push_back(sp.set_flag(under_way, 0));
        std::vector<IrNodePtr> ends;
        for (auto& e : sp.unwind) ends.push_back(std::move(e.stmt));
        suspend_ends_[group] = sp.if_under_way(under_way, std::move(ends));
    }
    if (alive >= 0) suspend_ends_[kept.group] = sp.if_under_way(alive, std::move(sp.extended));
    return whole;
}

Variable* Lowerer::coroutine_frame_param() const {
    if (!current_fn_) return nullptr;
    for (const auto& p : current_fn_->params)
        if (p && p->name == "__frame" && p->type && p->type->kind == TypeKind::Pointer
            && p->type->pointee && p->type->pointee->class_def)
            return p.get();
    return nullptr;
}

std::string_view Lowerer::extended_temps_group(std::string_view member) {
    Variable* frame = coroutine_frame_param();
    if (!frame) return {};
    const std::string name = std::string(kTemporaries) + std::string(member);
    const int f = frame_field_named(*frame->type->pointee->class_def, name);
    return f < 0 ? std::string_view{}
                 : frame->type->pointee->class_def->fields[static_cast<std::size_t>(f)].name;
}

IrNodePtr Lowerer::lower_temporaries_end(std::string_view group, const Node& n) {
    auto b = make_node(IrKind::Block, n);
    b->label_name = group;
    suspend_marks_ = true;
    return b;
}

bool Lowerer::names_temporaries(std::string_view member) {
    return has_prefix(member, kTemporaries);
}

void Lowerer::finish_suspensions(IrNode& body) {
    if (!suspend_marks_) return;
    suspend_marks_ = false;
    std::unordered_set<std::string_view> labels;
    std::function<void(IrNode&)> collect = [&](IrNode& n) {
        if (n.kind == IrKind::Label) labels.insert(n.label_name);
        for (auto& c : n.children)
            if (c) collect(*c);
    };
    collect(body);
    std::function<void(IrNode&)> fill = [&](IrNode& n) {
        for (auto* list : {&n.children, &n.cleanup})
            for (auto& c : *list) {
                if (!c) continue;
                if (c->kind == IrKind::Block && names_temporaries(c->label_name)) {
                    auto it = suspend_ends_.find(c->label_name);
                    c->label_name = {};
                    if (it != suspend_ends_.end())
                        c->children.push_back(SuspendSplitter::clone(*it->second));
                    continue;
                }
                // A suspension the lowering dropped with the constant branch
                // it is in: nothing resumes there.
                if (c->kind == IrKind::Goto && has_prefix(c->label_name, kResumeLabel)
                    && !labels.count(c->label_name)) {
                    c = make_node(IrKind::Block, *c->ast_back);
                    continue;
                }
                fill(*c);
            }
    };
    fill(body);
    suspend_ends_.clear();
}

}  // namespace ir
