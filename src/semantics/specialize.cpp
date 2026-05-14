#include "semantics/specialize.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/symbol_table.h"

namespace {

// Walk a primary template's TemplateParamList, recording the
// parameter-name order so we can map an indexed spec-arg-list back
// to a SubstitutionMap key. Returns false on shape mismatch.
bool primary_param_names(const Declaration& primary,
                          std::vector<std::string_view>& out) {
    if (!primary.template_decl_node) return false;
    const Node& td = *primary.template_decl_node;
    if (td.children.empty()) return false;
    const Node& params = *td.children[0];
    if (params.kind != NodeKind::TemplateParamList) return false;
    for (const auto& p : params.children) {
        const Node* name_node = nullptr;
        if (p->kind == NodeKind::TemplateTypeParam) {
            if (!p->children.empty()) name_node = p->children[0].get();
        } else if (p->kind == NodeKind::TemplateNonTypeParam) {
            if (p->children.size() >= 2) name_node = p->children[1].get();
        }
        if (!name_node || name_node->kind != NodeKind::NameRef) return false;
        out.push_back(name_node->text);
    }
    return true;
}

// Collect the spec's own template type-param names (deducible names
// in the spec's pattern). Empty for explicit specs.
std::unordered_set<std::string_view> spec_type_params(
    const Declaration& spec) {
    std::unordered_set<std::string_view> out;
    if (!spec.template_decl_node) return out;
    const Node& td = *spec.template_decl_node;
    if (td.children.empty()) return out;
    const Node& params = *td.children[0];
    if (params.kind != NodeKind::TemplateParamList) return out;
    for (const auto& p : params.children) {
        if (p->kind != NodeKind::TemplateTypeParam) continue;
        if (p->children.empty()) continue;
        if (p->children[0]->kind != NodeKind::NameRef) continue;
        out.insert(p->children[0]->text);
    }
    return out;
}

// Try to match a single spec against the requested mapping. On
// success populates `out.spec_mapping` (empty for explicit; deduced
// bindings for partial). Returns true on match.
bool try_match_spec(const Declaration& spec,
                    const std::vector<std::string_view>& primary_params,
                    const SubstitutionMap& mapping,
                    SpecMatch& out) {
    if (!spec.specialization_args) return false;
    const Node& spec_args = *spec.specialization_args;
    if (spec_args.kind != NodeKind::TemplateArgList) return false;
    if (spec_args.children.size() != primary_params.size()) return false;

    auto spec_tp = spec_type_params(spec);

    if (spec_tp.empty()) {
        // Explicit spec: literal type-equality on each position.
        for (std::size_t i = 0; i < primary_params.size(); ++i) {
            auto it = mapping.find(primary_params[i]);
            if (it == mapping.end() || !it->second) return false;
            if (!types_equal(*spec_args.children[i], *it->second)) {
                return false;
            }
        }
        return true;
    }

    // Partial spec: pattern-deduce each position. The deduce_pattern
    // helper accumulates bindings in `out.spec_mapping`; consistency
    // across positions is enforced inside deduce_pattern (a repeated
    // T must always match the same arg).
    for (std::size_t i = 0; i < primary_params.size(); ++i) {
        auto it = mapping.find(primary_params[i]);
        if (it == mapping.end() || !it->second) return false;
        if (!deduce_pattern_public(*spec_args.children[i],
                                    *it->second,
                                    spec_tp,
                                    out.spec_mapping,
                                    out.mapping_storage)) {
            return false;
        }
    }
    // Every spec param must end up bound for the match to be
    // usable downstream (substitute would otherwise leave NameRefs
    // dangling).
    for (std::string_view name : spec_tp) {
        if (!out.spec_mapping.count(name)) return false;
    }
    return true;
}

}  // namespace

SpecMatch select_specialization(const SymbolTable& st,
                                 const Declaration& primary,
                                 const SubstitutionMap& mapping) {
    SpecMatch none;
    const auto& specs = st.specializations_of(&primary);
    if (specs.empty()) return none;

    std::vector<std::string_view> param_names;
    if (!primary_param_names(primary, param_names)) return none;

    // Collect all matching specs.
    struct Candidate {
        Declaration* spec;
        SpecMatch match;
    };
    std::vector<Candidate> matches;
    for (Declaration* spec : specs) {
        Candidate cand;
        cand.spec = spec;
        if (try_match_spec(*spec, param_names, mapping, cand.match)) {
            matches.push_back(std::move(cand));
        }
    }
    if (matches.empty()) return none;
    if (matches.size() == 1) {
        SpecMatch out;
        out.spec = matches.front().spec;
        out.spec_mapping = std::move(matches.front().match.spec_mapping);
        out.mapping_storage = std::move(matches.front().match.mapping_storage);
        return out;
    }

    // Multiple matches → partial ordering tie-break. Pick the unique
    // spec that dominates every other matching spec. Specs are
    // dominated when another spec's pattern subsumes them under
    // `patterns_more_specialized`.
    std::vector<std::vector<const Node*>> spec_args_cache(matches.size());
    std::vector<std::unordered_set<std::string_view>> spec_tp_cache(matches.size());
    for (std::size_t i = 0; i < matches.size(); ++i) {
        const Node& sa = *matches[i].spec->specialization_args;
        for (const auto& c : sa.children) {
            spec_args_cache[i].push_back(c.get());
        }
        spec_tp_cache[i] = spec_type_params(*matches[i].spec);
    }

    std::size_t winner = SIZE_MAX;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        bool dominates_all = true;
        for (std::size_t j = 0; j < matches.size(); ++j) {
            if (i == j) continue;
            if (!patterns_more_specialized(spec_args_cache[i], spec_tp_cache[i],
                                            spec_args_cache[j], spec_tp_cache[j])) {
                dominates_all = false;
                break;
            }
        }
        if (dominates_all) {
            if (winner != SIZE_MAX) {
                return none;  // multiple dominators → truly ambiguous
            }
            winner = i;
        }
    }
    if (winner == SIZE_MAX) return none;
    SpecMatch out;
    out.spec = matches[winner].spec;
    out.spec_mapping = std::move(matches[winner].match.spec_mapping);
    out.mapping_storage = std::move(matches[winner].match.mapping_storage);
    return out;
}
