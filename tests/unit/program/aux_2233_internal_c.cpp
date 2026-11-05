namespace A{extern "C" {static int f(int){return 50;}}}int unused(){return A::f(0);}
