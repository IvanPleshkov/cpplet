// First TU of diag_paths_odr_names_tu (--program + --diag-paths, #481):
// defines a class a LATER aux TU redefines with a different body. The
// ODR diagnostic must name that later TU's file, not this one's.
class Gap {
 public:
    long wide;
};
