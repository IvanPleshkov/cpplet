#pragma once

struct Node;
class Diagnostics;
class InstanceRegistry;
class SymbolTable;

// A type written `C::m` where the class `C` has no member `m`, or one that is no type
// ([class.qual], [temp.res.general]/4), was accepted as long as nothing needed the type.
//
// Asked once the instances are made, by the owner of the question, `member_named`
// (constraint.h), and one-sided as it is: only a class that is read whole answers No. Read
// are the declarations and the function bodies outside of templates, and the members that a
// class template's instance declares ([temp.inst]/3), where such code needs the instance to
// be complete. No body of an instance is read: cpplet makes more of them than are used.
void validate_member_types(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag, const Node& root);
