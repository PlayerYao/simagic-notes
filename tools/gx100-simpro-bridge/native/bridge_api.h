#pragma once
#include <windows.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Status: initialized=1, authorized host=2, required main-module IAT hooks=4. */
DWORD WINAPI GXBridge_GetStatus(void);
/* Windows report length must be 17. On invalid report content: FALSE and safe
   neutral in the original mode; invalid pointer/length/mode: FALSE, untouched.
   *mode=0 H or 1 sequential. Nonzero valid input learns mode, neutral retains it.
   Bytes 0..2 become DS8X report, remaining bytes zero. Seq mapping is experimental. */
BOOL WINAPI GXBridge_TestTransform(BYTE* buffer, DWORD length, int* mode);
#ifdef __cplusplus
}
#endif
