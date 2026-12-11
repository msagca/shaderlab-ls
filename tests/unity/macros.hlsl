// Macros that macros.shader includes, to check that #if sees macros defined in an included file.
#ifndef SLS_MACROS_INCLUDED
#define SLS_MACROS_INCLUDED
#define SLS_INCLUDED_LEVEL 3
#define SLS_ABOVE(x) ((x) > SLS_INCLUDED_LEVEL)
#define SLS_INCLUDED_PICK(a, b) b
#include "macros_nested.hlsl"
#endif
