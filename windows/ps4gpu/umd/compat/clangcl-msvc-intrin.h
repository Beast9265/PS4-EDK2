/*
 * Force-included (/FI) into every C/C++ translation unit of the clang-cl cross build.
 *
 * Clang ships its own intrin0.h, which shadows MSVC's intrin0.h/intrin0.inl.h. The lower-case
 * "_interlocked*" intrinsics are declared only by MSVC's header (VS 2022), and clang does not
 * implement them as builtins, so Mesa's u_atomic.h (MSVC branch) fails to compile. Provide them
 * as inline wrappers over the documented _Interlocked* intrinsics that clang does implement.
 */
#if defined(__clang__) && defined(_MSC_VER) && !defined(RC_INVOKED) && !defined(__ASSEMBLER__) && !defined(PS4_CLANGCL_INTRIN_COMPAT)
#define PS4_CLANGCL_INTRIN_COMPAT 1
#include <intrin.h>
static __inline __int64 _interlockedexchange64(__int64 volatile *t, __int64 v) { return _InterlockedExchange64(t, v); }
static __inline __int64 _interlockedexchangeadd64(__int64 volatile *t, __int64 v) { return _InterlockedExchangeAdd64(t, v); }
static __inline __int64 _interlockedincrement64(__int64 volatile *t) { return _InterlockedIncrement64(t); }
static __inline __int64 _interlockeddecrement64(__int64 volatile *t) { return _InterlockedDecrement64(t); }
static __inline long _interlockedadd(long volatile *t, long v) { return _InterlockedExchangeAdd(t, v) + v; }
static __inline __int64 _interlockedadd64(__int64 volatile *t, __int64 v) { return _InterlockedExchangeAdd64(t, v) + v; }
#endif
