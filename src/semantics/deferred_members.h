// The member functions of class template instances that nobody has instantiated yet: each names a class
// that no request was filed for (`kMemberFunctionDeferDepth`, instantiate_internal.h).
#pragma once
struct Node;
// `function` is the definition or the declaration in the class of the instance.
void set_member_function_deferred(const Node& function, bool deferred);
// What is lowered of such a function never runs.
bool member_function_is_deferred(const Node& function);
