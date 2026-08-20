// Second TU of diag_paths_odr_names_tu (--program + --diag-paths, #481):
// redefines Gap with a DIFFERENT body than aux_diag_paths_odr_first.cpp.
// The redefinition diagnostic points here and must carry THIS file's path.
class Gap {
 public:
    int narrow;
};
