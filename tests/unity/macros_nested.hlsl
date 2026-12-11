// Included by macros.hlsl, to check that #if sees the macros of a file included by an included file. Its include
// guard has a name of the kind Unity might define, which is still not defined before the file is first read.
#ifndef UNITY_SLS_NESTED_INCLUDED
#define UNITY_SLS_NESTED_INCLUDED
#define SLS_NESTED 2
#endif
