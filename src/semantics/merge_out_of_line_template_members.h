#pragma once

#include "parser/ast.h"

#include <functional>
#include <string>
#include <vector>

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
// (Stale since #1934's owner walk: partial / explicit specialisations,
// nested owners, constructors and destructors are merged too — see the
// .cpp.) The out-of-line DEFINITION of a static data member (`template
// <class T> int X<T*>::n = 2;`, `int X<long>::n = 3;`) goes through the
// same owner walk and replaces the in-class declaration, stamped
// `is_out_of_line_static_def` (parser/ast.h) — only when the owner is the
// class template itself, never a class nested in it (`O<T>::J::n`).
//
// The result: the definitions that stay where they are because their type is not that of the declaration in the class.
std::vector<const Node*> merge_out_of_line_template_members(Node& root);

// Is the member function (or constructor) `declared` provably another one than
// `def` defines outside of the class: another number of parameters, another
// cv- or ref-qualifier, or another built-in type of a parameter? False is "the
// same, or not known": a name may stand for any type.
bool declares_another_function(const Node& declared, const Node& def);

// Have two declarations of one variable provably different types, both of them
// built-in ones, pointers to them or references? (`constexpr` makes a variable `const` too: its own cv is not judged.)
bool built_in_types_differ(const Node* a, const Node* b);

// An explicit specialization of ONE member of a class template, with no
// explicit specialization of the class itself (#556):
//
//     template <class T> struct C { int f(); };
//     template <> int C<int>::f() { return 42; }
//
// has no ClassBody to splice into at merge time — `C<int>` only exists
// once the instantiator materialises it, and splicing into the primary
// would hand `C<char>::f` the specialized body too. So the merge pass
// only COLLECTS these definitions; the instantiator applies them to the
// substituted class tree of the matching instance, just before that
// tree is handed to the scope builder.
//
// `collect_member_specializations` gathers every namespace-scope
// `template <> … C<Args>::m(…) { … }` reachable from `root` (Root and
// nested NamespaceBody declaration lists only — a member specialization
// may not appear at block or class scope). Each entry pairs the
// qualifier `TemplateId` (`C<int>`, for canonical-name matching) with
// the definition itself.
// A specialized STATIC DATA MEMBER (`template <> int C<char>::n = 4;`,
// [temp.expl.spec]/14) and a specialized member class
// (`template <> struct C<int>::Inner { ... };`) use the same path.
struct MemberSpecialization {
    const Node* qualifier = nullptr;   // the `C<int>` TemplateId
    const Node* def = nullptr;         // the FuncDef / VarDecl / ClassDecl
    bool replaces_class = false;      // fully specialized nested class template
    // More `template <>` heads than template-ids in the qualifier: the
    // last head is the member's own, so `def` specialises a member
    // TEMPLATE and never the ordinary member of that name (#3337).
    bool member_template = false;
    bool variable_template = false;    // … a member VARIABLE template
};
void collect_member_specializations(const Node& root,
                                    std::vector<MemberSpecialization>& out);

// Replace the member `def` defines inside the already-substituted class
// tree `class_decl` (an instance's `ClassDecl`) with `def`'s body. The
// definition is copied, so one specialization can serve repeated
// materialisations of the same instance. Returns the spliced node (the
// instance's copy of `def`), or null — leaving `class_decl` untouched —
// when the class has no unique member matching the definition's name and
// parameter types.
// `member_template_only`: `MemberSpecialization::member_template`.
// `speller` spells the type a parameter has, aliases and all; it splits
// an overload set the specialisation spells another way (`g(Ch)` for
// `g(U)` with `U` = `char`).
using ParamTypeSpeller = std::function<bool(const Node& type, std::string& out)>;
Node* splice_member_specialization(Node& class_decl, const Node& def,
                                   bool member_template_only = false,
                                   const ParamTypeSpeller* speller = nullptr);

// The default argument `value` for the parameter `param` that has none, the `index`th of its head.
void take_template_argument_default(Node& param, NodePtr value, std::size_t index);

}  // namespace semantics
