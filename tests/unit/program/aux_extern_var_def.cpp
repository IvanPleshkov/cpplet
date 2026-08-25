// TU 1 of the #956 cross-TU slice: it DEFINES the two entities that
// the other TU only sees through their `extern` declarations.
namespace ns { extern unsigned long counter; }
namespace ns { unsigned long counter = 0; }
extern int top;
int top = 100;
namespace ns { void bump() { ++counter; } }
