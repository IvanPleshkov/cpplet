#pragma once
// #1192 round 2 — shared by the two TUs of function_named_param_two_tu.
#include <functional>
#include <string_view>
struct Callbacks { std::function<void(std::string_view message)> report; };
void run(Callbacks& c);
