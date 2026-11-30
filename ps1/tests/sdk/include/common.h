#pragma once
/* ps1-tests' common.h for the SDK build: libc, and the GPU helpers its common/gpu.cpp gives (declared as its
   common/gpu.h does; gpu.cpp itself is compiled from work/ref). Our own code. */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <psxgpu.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct CPU2VRAM { unsigned int tag; unsigned char p0, p1, p2, code; unsigned short x0, y0, w, h; unsigned int data; } CPU2VRAM;
typedef struct VRAM2CPU { unsigned int tag; unsigned char p0, p1, p2, code; unsigned short x0, y0, w, h; } VRAM2CPU;
void initVideo(int w, int h);
void VSync(int n);
void clearScreen(void);
void fillRect(int x, int y, int w, int h, int r, int g, int b);
void clearScreenColor(uint8_t r, uint8_t g, uint8_t b);
void setMaskBitSetting(bool setBit, bool checkBit);
void gpuNop(void);
void writeGP0(uint8_t cmd, uint32_t value);
void writeGP1(uint8_t cmd, uint32_t data);
uint32_t readGPU(void);
void vramPut(int x, int y, uint16_t pixel);
uint32_t vramGet(int x, int y);
void vramWrite(int x, int y, int w, int h, uint16_t *ptr);
void vramToVramCopy(int srcX, int srcY, int dstX, int dstY, int w, int h);
#ifdef __cplusplus
}
#endif
