#pragma once
#include <optional>
struct Node{}; namespace target {enum class K {ok=42}; struct Info{};} namespace sem {std::optional<target::K> get(const Node&,const target::Info&); struct Result{int v;}; std::optional<Result> run(const Node&,const target::Info&);}
