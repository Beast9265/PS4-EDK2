// SPDX-License-Identifier: MIT
/*
 * Force-included (/FI) in front of every translation unit of the upstream
 * driver when it is built with clang-cl.
 *
 * wdm.h first names struct _KBUGCHECK_REASON_CALLBACK_RECORD inside the
 * parameter list of the KBUGCHECK_REASON_CALLBACK_ROUTINE typedef.  In C a
 * tag first seen there has prototype scope, so the typedef's parameter is a
 * different type from the file-scope struct of the same name, and a function
 * declared through the typedef and then defined with the struct spelled out
 * (driver/kmd/hang.c, HangAddPages) has "conflicting types".  MSVC accepts
 * it.  Declaring the tag at file scope first makes both the same type.
 */
struct _KBUGCHECK_REASON_CALLBACK_RECORD;
