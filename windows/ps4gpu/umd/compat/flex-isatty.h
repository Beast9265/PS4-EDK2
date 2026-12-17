/*
 * Force-included (/FI) into the C/C++ translation units of the OpenGL build (build-gl.sh).
 * The lexers flex generates on Linux call isatty() without a declaration (win_flex would include io.h).
 */
#if defined(_MSC_VER) && !defined(RC_INVOKED) && !defined(__ASSEMBLER__)
#include <io.h>
#endif
