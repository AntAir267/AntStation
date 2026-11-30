/* Small system services: UMD, display, power, utility parameters, network (absent). */
#include "kernel.h"
void k_notify(u32 uid, u32 arg);
/* ---- UMD: always in and ready */
static u32 umd_cb;
void hle_sceUmdActivate(CPU *c) { V0 = 0; if (umd_cb) k_notify(umd_cb, 0x32); }
void hle_sceUmdGetDriveStat(CPU *c) { V0 = 0x32; }
void hle_sceUmdWaitDriveStat(CPU *c) { V0 = 0; }
void hle_sceUmdWaitDriveStatCB(CPU *c) { V0 = 0; }
void hle_sceUmdRegisterUMDCallBack(CPU *c) { umd_cb = A0; V0 = 0; }
void hle_sceUmdUnRegisterUMDCallBack(CPU *c) { umd_cb = 0; V0 = 0; }
/* ---- power */
void hle_scePowerRegisterCallback(CPU *c) { V0 = 0; }
void hle_scePowerSetClockFrequencyAlt(CPU *c) { V0 = 0; }
void hle_sceImposeSetLanguageMode(CPU *c) { V0 = 0; }
void hle_sceWlanGetSwitchState(CPU *c) { V0 = 0; }
/* ---- modules loaded through the utility: built in here */
void hle_sceUtilityLoadModule(CPU *c) { TRACE("UtilityLoadModule %#x", A0); V0 = 0; }
void hle_sceUtilityUnloadModule(CPU *c) { V0 = 0; }
void hle_sceUtilityGetSystemParamInt(CPU *c) {
    int v = 0;
    switch (A0) {
    case 8: v = 1; break;                  /* language: English */
    case 9: v = 1; break;                  /* confirm: cross */
    case 4: v = 0; break;                  /* date format */
    case 5: v = 0; break;                  /* time format */
    case 6: v = 0; break;                  /* timezone */
    case 7: v = 0; break;                  /* daylight */
    }
    WR32(A1, v); V0 = 0;
}
/* ---- ad hoc wireless: absent, so multiplayer can't start [guess: the game then just reports it] */
void hle_sceNetInit(CPU *c) { V0 = 0; }
void hle_sceNetTerm(CPU *c) { V0 = 0; }
void hle_sceNetGetLocalEtherAddr(CPU *c) { static const u8 m[6] = {0x00, 0x1d, 0xd9, 0x01, 0x02, 0x03}; memcpy(HP(A0), m, 6); V0 = 0; }
void hle_sceNetEtherNtostr(CPU *c) { const u8 *m = HP(A0); sprintf(HP(A1), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]); V0 = 0; }
void hle_sceNetEtherStrton(CPU *c) { unsigned m[6] = {0}; sscanf(HP(A0), "%x:%x:%x:%x:%x:%x", m, m + 1, m + 2, m + 3, m + 4, m + 5); u8 *o = HP(A1); for (int i = 0; i < 6; i++) o[i] = m[i]; V0 = 0; }
void hle_sceNetAdhocInit(CPU *c) { V0 = 0; }
void hle_sceNetAdhocTerm(CPU *c) { V0 = 0; }
void hle_sceNetAdhocctlInit(CPU *c) { V0 = 0; }
void hle_sceNetAdhocctlTerm(CPU *c) { V0 = 0; }
void hle_sceNetAdhocctlAddHandler(CPU *c) { V0 = 1; }
void hle_sceNetAdhocctlDelHandler(CPU *c) { V0 = 0; }
/* string parameters: 1 = the owner's nickname [guess: what a game shows in multiplayer and save names] */
void hle_sceUtilityGetSystemParamString(CPU *c) {
    const char *s = A0 == 1 ? "Player" : "";
    u32 n = A2; if (n) { strncpy(HP(A1), s, n); WR8(A1 + n - 1, 0); }
    V0 = A0 == 1 ? 0 : 0x80110103u;     /* [guess] unknown id */
}
