/* The P2IO's two Dallas 1-wire dongles (black = the game's, white = the I/O's [guess: slot 0 black]). Ours
   (Unlicense). An image is 40 bytes from the player's own file, in either order: serial first (8 bytes: family,
   6 serial bytes, CRC-8 of the 7) or payload first (32 bytes with its check byte at 31, then the serial; MAME's
   order). The two are told apart by their check bytes. With no image configured, a present blank dongle: our own
   made-up serial and an all-zero payload, both with correct check bytes (nothing of Konami's). */
#include <stdio.h>
#include <string.h>
#include "kernel.h"
#include "p2.h"

/* x^8 + x^5 + x^4 + 1, bit-reversed (0x8C), the 1-wire ROM CRC */
u8 dallas_crc8(u8 crc, const u8 *p, u32 n) {
    for (u32 i = 0; i < n; i++) {
        u8 b = p[i];
        for (int k = 0; k < 8; k++) { const u8 mix = (crc ^ b) & 1; crc >>= 1; if (mix) crc ^= 0x8C; b >>= 1; }
    }
    return crc;
}
int dallas_serial_ok(const u8 s[8]) { return dallas_crc8(0, s, 7) == s[7]; }
/* the payload's check byte: the CRC-8 seeded 0xFF over bytes 0..30, inverted [guess: python2/DESIGN.md] */
int dallas_payload_ok(const u8 p[32]) { return (u8)~dallas_crc8(0xFF, p, 31) == p[31]; }

int dallas_from_bytes(P2Dongle *d, const u8 *img, u32 n) {
    memset(d, 0, sizeof *d);
    if (n != 40) return -1;
    if (dallas_serial_ok(img) && dallas_payload_ok(img + 8)) memcpy(d->b, img, 40);
    else if (dallas_payload_ok(img) && dallas_serial_ok(img + 32)) { memcpy(d->b, img + 32, 8); memcpy(d->b + 8, img, 32); }
    else return -1;
    d->loaded = 1;
    return 0;
}

int dallas_load(P2Dongle *d, const char *path) {
    memset(d, 0, sizeof *d);
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("p2io: dongle %s can't be read: an empty slot", path); return -1; }
    u8 img[41];
    const u32 n = (u32)fread(img, 1, sizeof img, f);
    fclose(f);
    if (dallas_from_bytes(d, img, n) != 0) { LOG("p2io: dongle %s is not a 40-byte image with good check bytes: an empty slot", path); return -1; }
    return 0;
}

void dallas_blank(P2Dongle *d, int slot) {
    memset(d, 0, sizeof *d);
    /* family 0x14 [guess: a 1-wire EEPROM's family code], then "ANTS" and the slot */
    const u8 serial[7] = { 0x14, 'A', 'N', 'T', 'S', (u8)slot, 0x00 };
    memcpy(d->b, serial, 7);
    d->b[7] = dallas_crc8(0, d->b, 7);
    d->b[8 + 31] = (u8)~dallas_crc8(0xFF, d->b + 8, 31);
    d->loaded = 1;
}
