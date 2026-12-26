#pragma once

#include "diagnostics/diagnostics.h"
#include "semantics/constraint.h"

#include <optional>
#include <string>

struct Node;
struct Scope;
class InstanceRegistry;
class SymbolTable;

// The name `C::m` that `written` is or begins with: does the class `C`, read whole, have no
// member `m` (or not the one `wanted`)?
struct MissingMember {
    DiagnosticLocation at;   // of the first component that names nothing
    std::string message;
};
std::optional<MissingMember> missing_member(const Node& written, MemberWanted wanted, SymbolTable& st, const Scope* scope,
                                            const InstanceRegistry& registry);

// A type written `C::m` where the class `C` has no member `m`, or one that is no type
// ([class.qual], [temp.res.general]/4), was accepted as long as nothing needed the type.
//
// Asked once the instances are made, by the owner of the question, `member_named`
// (constraint.h), and one-sided as it is: only a class that is read whole answers No. Read
// are the declarations and the function bodies outside of templates, and the members that a
// class template's instance declares ([temp.inst]/3), where such code needs the instance to
// be complete. No body of an instance is read: cpplet makes more of them than are used.
void validate_member_types(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag, const Node& root);
