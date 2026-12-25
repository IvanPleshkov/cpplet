#pragma once

#include "parser/ast.h"

#include <memory>
#include <vector>

class InstanceRegistry;

namespace target {
struct TargetInfo;
}

namespace ir {

struct Module;

// [temp.inst]/2: a specialization of a class template is instantiated, and its `static_assert`s
// are judged, where its completeness is needed: `Bx<char>* q;` only names it. The lowering makes
// every class that is named, so the question comes up when an assertion of one has failed.
//
// `written` are the trees of the program as they were parsed: the resolved tree has lost what
// was computed on the way (`sizeof(Bx<char>)` in a template argument).
class NamedOnly {
public:
    NamedOnly(const InstanceRegistry& registry, const Module& module, const target::TargetInfo& target,
              std::vector<::NodePtr> written);
    ~NamedOnly();
    // Is it proven that nothing needs the class `tree`, an instance? False for all that is not
    // understood.
    bool holds(const ::Node& tree);

    struct Program;   // named_only.cpp

private:
    std::unique_ptr<Program> program_;
};

}  // namespace ir
