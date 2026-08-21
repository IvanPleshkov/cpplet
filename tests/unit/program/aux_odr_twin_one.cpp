// #800 aux TU: holds only the first of aux_odr_twin_both.cpp's two
// `Twin` spellings, so the two TUs disagree about the entity.
struct Twin {
    int a;
};

int twin_one_probe() { return 2; }
