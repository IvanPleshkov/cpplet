// First TU of odr_duplicate_definition (--program, #711): defines the
// same strong foo() the .in TU also defines — an ODR violation the
// merged program must diagnose.
int foo() { return 1; }
