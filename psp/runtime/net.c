/* Network, wireless and Game Sharing: absent. A PSP with its wireless switch off (sceWlanGetSwitchState 0, sys.c)
   still starts the network libraries, but every attempt to connect, host, scan or open a socket fails, so a game
   greys out or cancels its online and wireless modes instead of waiting for a peer.
   Init and Term calls succeed; everything that would talk to another machine fails with the "wireless switch
   off" / "not connected" answers. The error values are [guess] (from the PSP SDK's error ranges, not seen from a
   real console): check what each game shows when its online menu is opened, and change a value here if a game
   waits instead of giving up.
   Burnout Legends needed these first (2026-11-18); the names were checked by hashing them to its import NIDs. */
#include "kernel.h"

enum {
    ERR_ADHOCCTL_WLAN_OFF = 0x80410b03u,   /* [guess] adhocctl: wireless switch off */
    ERR_ADHOC_WLAN_OFF    = 0x80410716u,   /* [guess] adhoc PDP/PTP: wireless off */
    ERR_APCTL_NOT_IN_BSS  = 0x80410a05u,   /* [guess] apctl: not connected to an access point */
    ERR_RESOLVER          = 0x80410408u,   /* [guess] resolver: no network */
    ERR_UTILITY_BUSY      = 0x80110001u,   /* [guess] utility dialog refused */
    INET_ENETDOWN         = 115,           /* [guess] errno the game reads after a failed socket call */
};
#define NONET(name, val) void hle_##name(CPU *c) { TRACE(#name ": no network"); V0 = (val); }

/* ---- sceNetInet (sockets) */
static u32 inet_errno;
void hle_sceNetInetInit(CPU *c) { V0 = 0; }
void hle_sceNetInetTerm(CPU *c) { V0 = 0; }
#define SOCKFAIL(name) void hle_##name(CPU *c) { TRACE(#name ": no network"); inet_errno = INET_ENETDOWN; V0 = (u32)-1; }
SOCKFAIL(sceNetInetSocket) SOCKFAIL(sceNetInetBind) SOCKFAIL(sceNetInetConnect) SOCKFAIL(sceNetInetListen)
SOCKFAIL(sceNetInetAccept) SOCKFAIL(sceNetInetSend) SOCKFAIL(sceNetInetSendto) SOCKFAIL(sceNetInetRecv)
SOCKFAIL(sceNetInetRecvfrom) SOCKFAIL(sceNetInetSetsockopt) SOCKFAIL(sceNetInetGetsockopt)
SOCKFAIL(sceNetInetShutdown) SOCKFAIL(sceNetInetPoll) SOCKFAIL(sceNetInetGetpeername) SOCKFAIL(sceNetInetGetsockname)
void hle_sceNetInetClose(CPU *c) { V0 = 0; }
void hle_sceNetInetGetErrno(CPU *c) { V0 = inet_errno; }

/* ---- sceNetResolver (name lookup) */
void hle_sceNetResolverInit(CPU *c) { V0 = 0; }
void hle_sceNetResolverTerm(CPU *c) { V0 = 0; }
NONET(sceNetResolverCreate, ERR_RESOLVER)
NONET(sceNetResolverStartNtoA, ERR_RESOLVER)
void hle_sceNetResolverStop(CPU *c) { V0 = 0; }

/* ---- sceNetApctl (access point): never connected; state 0 = disconnected */
void hle_sceNetApctlInit(CPU *c) { V0 = 0; }
void hle_sceNetApctlTerm(CPU *c) { V0 = 0; }
void hle_sceNetApctlAddHandler(CPU *c) { V0 = 1; }
void hle_sceNetApctlDelHandler(CPU *c) { V0 = 0; }
void hle_sceNetApctlGetState(CPU *c) { if (A0) WR32(A0, 0); V0 = 0; }
NONET(sceNetApctlConnect, ERR_APCTL_NOT_IN_BSS)
NONET(sceNetApctlGetInfo, ERR_APCTL_NOT_IN_BSS)
void hle_sceNetApctlDisconnect(CPU *c) { V0 = 0; }
void hle_sceNetApDialogDummyInit(CPU *c) { V0 = 0; }
void hle_sceNetApDialogDummyTerm(CPU *c) { V0 = 0; }
NONET(sceNetApDialogDummyConnect, ERR_APCTL_NOT_IN_BSS)
void hle_sceNetApDialogDummyGetState(CPU *c) { if (A0) WR32(A0, 0); V0 = 0; }

/* ---- ad hoc (Init/Term/AddHandler/DelHandler are in sys.c) */
NONET(sceNetAdhocctlCreate, ERR_ADHOCCTL_WLAN_OFF)
NONET(sceNetAdhocctlConnect, ERR_ADHOCCTL_WLAN_OFF)
NONET(sceNetAdhocctlJoin, ERR_ADHOCCTL_WLAN_OFF)
NONET(sceNetAdhocctlScan, ERR_ADHOCCTL_WLAN_OFF)
NONET(sceNetAdhocctlGetScanInfo, ERR_ADHOCCTL_WLAN_OFF)
NONET(sceNetAdhocctlGetParameter, ERR_ADHOCCTL_WLAN_OFF)
NONET(sceNetAdhocctlGetPeerList, ERR_ADHOCCTL_WLAN_OFF)
NONET(sceNetAdhocctlGetAdhocId, ERR_ADHOCCTL_WLAN_OFF)
void hle_sceNetAdhocctlDisconnect(CPU *c) { V0 = 0; }
void hle_sceNetAdhocctlGetState(CPU *c) { if (A0) WR32(A0, 0); V0 = 0; }     /* 0 = disconnected */
NONET(sceNetAdhocPdpCreate, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPdpSend, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPdpRecv, ERR_ADHOC_WLAN_OFF)
void hle_sceNetAdhocPdpDelete(CPU *c) { V0 = 0; }
NONET(sceNetAdhocPtpOpen, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPtpConnect, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPtpListen, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPtpAccept, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPtpSend, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPtpRecv, ERR_ADHOC_WLAN_OFF)
NONET(sceNetAdhocPtpFlush, ERR_ADHOC_WLAN_OFF)
void hle_sceNetAdhocPtpClose(CPU *c) { V0 = 0; }
void hle_sceNetAdhocGetPdpStat(CPU *c) { if (A0) WR32(A0, 0); V0 = 0; }      /* no sockets: size 0 */
void hle_sceNetAdhocGetPtpStat(CPU *c) { if (A0) WR32(A0, 0); V0 = 0; }
void hle_sceNetAdhocMatchingInit(CPU *c) { V0 = 0; }
void hle_sceNetAdhocMatchingTerm(CPU *c) { V0 = 0; }

/* ---- the network settings dialog: opens and closes at once, cancelled. The dialog's common header keeps the
   result at +28 (pspUtilityDialogCommon) [guess: 1 = cancelled, as for the other dialogs' "back"]. */
enum { NC_NONE, NC_INIT, NC_VISIBLE, NC_QUIT, NC_FINISHED };
static u32 nc_st, nc_param;
void hle_sceUtilityNetconfInitStart(CPU *c) { nc_param = A0; nc_st = NC_INIT; TRACE("Netconf dialog: no network, cancelled"); V0 = 0; }
void hle_sceUtilityNetconfUpdate(CPU *c) { if (nc_st == NC_VISIBLE) { if (nc_param) WR32(nc_param + 28, 1); nc_st = NC_QUIT; } V0 = 0; }
void hle_sceUtilityNetconfGetStatus(CPU *c) {
    u32 r = nc_st;
    if (nc_st == NC_INIT) nc_st = NC_VISIBLE; else if (nc_st == NC_FINISHED) nc_st = NC_NONE;
    V0 = r;
}
void hle_sceUtilityNetconfShutdownStart(CPU *c) { nc_st = NC_FINISHED; V0 = 0; }

/* ---- Game Sharing (send a demo to another PSP): refused, and the dialog never opens */
NONET(sceUtilityGameSharingInitStart, ERR_UTILITY_BUSY)
void hle_sceUtilityGameSharingShutdownStart(CPU *c) { V0 = 0; }
void hle_sceUtilityGameSharingUpdate(CPU *c) { V0 = 0; }
void hle_sceUtilityGameSharingGetStatus(CPU *c) { V0 = 0; }   /* no dialog */
/* sceDemoMod's two functions have no known names [verified: no candidate hashed to f1e6202f or 1763ef9a] */
NONET(f1e6202f, ERR_UTILITY_BUSY)
NONET(1763ef9a, ERR_UTILITY_BUSY)
