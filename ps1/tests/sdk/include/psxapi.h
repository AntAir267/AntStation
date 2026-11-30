#pragma once
#ifdef __cplusplus
extern "C" {
#endif
int EnterCriticalSection(void);
void ExitCriticalSection(void);
void FlushCache(void);
#ifdef __cplusplus
}
#endif
