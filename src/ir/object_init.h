#pragma once
// What initialises each part of a class object: the decisions the executor
// and the LIR builder must take alike (docs/design/codegen.md §4.1). Which
// member is initialised by what is decided here; how a store is made is the
// consumer's.

#include <cstddef>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ir/ir.h"

namespace ir {

// Who applies the default member initialisers of an object whose storage is
// being set up.
enum class NsdmiMode {
    Eager,        // the storage build: no constructor follows
    CtorOwned,    // the constructor that runs next applies those it owns
    None,         // nobody: what follows writes the whole object
};

// The mode of a `VarDecl` that has no initialiser.
NsdmiMode declared_storage_mode(const IrNode& var_decl);

// The default initialisation of field `i` of an object of class `c`, whose
// bytes are set already (indeterminate or zero).
struct MemberDefault {
    enum Kind {
        Nothing,        // left as it is, or to the constructor
        Initialiser,    // its default member initialiser
        Zero,           // zeroed, then its type's own defaults (`T w{};`)
        Type,           // its type's own defaults
    } kind = Nothing;
    NsdmiMode mode = NsdmiMode::Eager;   // for the type's own defaults
    bool as_base = false;                // a base subobject: its virtual
                                         // bases are not its own to initialise
};
MemberDefault member_default(const Class* c, std::size_t i, NsdmiMode mode);

// The parts of an aggregate `Construct` of a class, in the order they are
// initialised ([dcl.init.aggr]/5).
struct AggregatePart {
    enum Kind {
        Child,          // the `child`-th non-null child
        Initialiser,    // the default member initialiser of `field`
        ValueInit,      // no initialiser: from `{}`
        BaseValueInit,  // the same, a base subobject: only its members
    } kind = ValueInit;
    std::size_t field = 0;   // the member written (of a union: the one the
                             // initialiser names)
    std::size_t child = 0;
};
std::vector<AggregatePart> aggregate_parts(const IrNode& construct);

// Does the initialisation of a `t` from `{}` run a default member initialiser,
// its own or one of a subobject's?
bool runs_member_initialisers(TypePtr t);
bool runs_member_initialisers(const Class* c);

// #3354 — an array `New` whose constructor has parameters: `var_ref` is a
// pointer variable, and this is the statement (the last child) that
// constructs the element it points to, `Block{ callee(var_ref, the default
// arguments…); cleanup: their temporaries }`. A backend runs it once per
// element `callee` constructs ([dcl.fct.default]/9: the arguments are
// evaluated each time; [class.temporary]/5: their temporaries die before the
// next element is constructed). Null: the call takes `this` alone.
const IrNode* new_array_element_ctor(const IrNode& array_new);

// The object a scope's cleanup statement destroys (null: not a variable).
Variable* cleanup_target(const IrNode* statement);

// Positions, in source order, of the labels of a Block and of the
// declarations of what its cleanup destroys: a backward goto destroys the
// objects declared after its label ([stmt.jump]/2).
struct BlockOrder {
    std::unordered_map<std::string_view, std::uint32_t> labels;
    std::unordered_map<const Variable*, std::uint32_t> decls;
};
BlockOrder block_order(const IrNode& block);
// Is the second of the two operands of `n` evaluated first ([expr.ass]/1)?
bool evaluates_right_first(const IrNode& n);

// The variables built within `n`, an initializer: its temporaries and the
// arrays of its lists, each with its rank in the reverse of the order in which
// they are made (0: the last). An array that is whole counts from its last
// element, one that an exception leaves in parts from its beginning.
struct MadeAt {
    std::uint32_t begun = 0;
    std::uint32_t whole = 0;
};
std::unordered_map<const Variable*, MadeAt> objects_made_in(const IrNode& n);
// The place of each variable that the statements from `first` to `last` build in the reverse of the
// order in which they complete it (0: the last): a storage filled part by part is complete where it
// is named last.
std::unordered_map<const Variable*, std::uint32_t> reverse_order_of_completion(IrNode* const* first,
                                                                               IrNode* const* last);
// Is the mark `index` of `array` one of those that say it is whole
// (`IrNode::ctor_progress_whole`)?
bool marks_whole_array(const Variable& array, int index);

// [class.dtor]/8: destroying an object of `c` does nothing.
bool class_trivially_destructible(const Class* c);

}  // namespace ir
