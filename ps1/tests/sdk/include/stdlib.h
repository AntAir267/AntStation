#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void *malloc(size_t);
void free(void *);
void exit(int);
int rand(void);
void srand(unsigned int seed);
int abs(int v);
#define RAND_MAX 0x7fff
#ifdef __cplusplus
}
#endif
