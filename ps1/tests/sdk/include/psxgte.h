#pragma once
/* The two psn00bsdk libgte calls ps1-tests' gpu/lines uses (libgpu.c). Our own code. */
#ifdef __cplusplus
extern "C" {
#endif
void InitGeom(void);
int isin(int a);     /* sin of a (4096 = a full turn) x 4096 */
int icos(int a);
#ifdef __cplusplus
}
#endif
