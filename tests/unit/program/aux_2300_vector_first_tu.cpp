// TU 1 of hash_string_view_after_vector_tu: includes <vector> and nothing
// that declares std::hash's specializations.
#include <vector>
int t7a_vector_tu() {
    std::vector<int> v;
    v.push_back(1);
    return static_cast<int>(v.size()) - 1;
}
