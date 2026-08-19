// First TU of odr_class_mismatch (--program, #711): defines a class the
// .in TU also defines — with a DIFFERENT body, so the link merge must
// report a real ODR redefinition instead of silently keeping either.
class Cfg {
 public:
    int a;
};
