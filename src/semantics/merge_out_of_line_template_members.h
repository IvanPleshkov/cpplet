#pragma once

struct Node;

namespace semantics {

// An out-of-line definition of a member function of a CLASS TEMPLATE
//
//     template <class T> struct Box { T get() const; };
//     template <class T> T Box<T>::get() const { return v; }
//
// never bound its body to the member: the definition's name is a
// `QualifiedName` whose qualifier is a `TemplateId`, and every consumer
// of that shape (scope_builder's out-of-line path, the IR's
// `class_for_qualifier`) only understands a plain `NameRef` qualifier.
// The class template instantiated fine, its `get` stayed a bodiless
// declaration, and calling it died with `function 'get' has no body`.
//
// Binding one at the semantic layer would mean teaching scope_builder,
// instantiate and the IR collector each about a template-id qualifier.
// The definition is equivalent to an in-class one, so this pass does
// the equivalence instead: BEFORE build_scopes, it moves the FuncDef
// into the primary template's ClassBody, replacing the matching
// bodiless FuncDecl, and drops the now-empty out-of-line TemplateDecl.
// Everything downstream then sees an ordinary in-class member of a
// class template — a path that already works.
//
// Deliberately conservative; the merge only fires when the definition
// unambiguously restates the primary declaration:
//   * the qualifier is `C<P1, …, Pn>` where the Pi are exactly the
//     definition's own template parameter names, in order (so partial
//     specialisations and explicit specialisations never match),
//   * the primary template `C` lives in the same declaration list and
//     spells its parameters with those same names (otherwise the body
//     would reference names the class's substitution doesn't rewrite),
//   * the ClassBody holds exactly one bodiless FuncDecl of that name
//     and parameter count.
// Anything else is left untouched and keeps the old behaviour.
// Constructors/destructors are out of scope: their out-of-line form
// parses to CtorDef/OutOfLineDtorDef, not FuncDef.
void merge_out_of_line_template_members(Node& root);

}  // namespace semantics
