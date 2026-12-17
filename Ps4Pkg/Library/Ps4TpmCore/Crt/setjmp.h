/* Ps4TpmCore: setjmp/longjmp on BaseLib's SetJump/LongJump */
#ifndef PS4_TPM_SETJMP_H_
#define PS4_TPM_SETJMP_H_
#include <CrtLibSupport.h>
typedef BASE_LIBRARY_JUMP_BUFFER jmp_buf[1];
#define setjmp(b)      ((int)SetJump (&(b)[0]))
#define longjmp(b, v)  LongJump ((BASE_LIBRARY_JUMP_BUFFER *)(b), (v) ? (v) : 1)
#endif
