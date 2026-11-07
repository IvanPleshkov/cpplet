// #2305: definition positions must not be reported under the caller filename.

#define BIG_HEADER 9223372036854775807L
#define TOO_LARGE 9223372036854775808
#define WRAP_BIG(x) BIG_HEADER
#define PASTE_BIG 922337203685477 ## 5807L
#define ARG_ID(x) x
