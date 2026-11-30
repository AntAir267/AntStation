/* PS1 layer: XA-ADPCM audio from CD sectors (psx-spx "CDROM XA Audio ADPCM Compression"). Our own code.

   A Mode 2 Form 2 audio sector holds 18 sound groups of 128 bytes after its 24-byte header; each group has 16
   header bytes (the 4 or 8 sound units' shift/filter bytes at 4..11) and 112 data bytes: 4-bit samples as 8 units
   of 28 (unit i's sample j is the nibble i&1 of byte 16 + j*4 + i/2), 8-bit as 4 units (byte 16 + j*4 + i).
   Stereo sectors alternate units left/right. Each sample: (nibble << 12, sign-extended) >> shift (a shift over
   12 counts as 9), plus (old * f0 + older * f1 + 32) >> 6 with the filter pairs (0,0) (60,0) (115,-52) (98,-55),
   clamped to 16 bits; every channel keeps its own two previous samples across sectors. The coding byte (subheader
   byte 3) gives mono/stereo, 37.8/18.9 kHz and 4/8 bits. Out: 44.1 kHz stereo through xa_out (cdrom.c: the CD
   volume matrix, then the SPU's CD input), resampled linearly [a deviation: the console's resampler is a 7-tap
   zigzag interpolation (psx-spx); its table isn't used here]. */
#include "ps1.h"

void xa_out(s16 l, s16 r);                  /* cdrom.c */
void (*xa_sink)(s16 l, s16 r);              /* tests: takes the samples instead */

static s32 old[2], older[2];
static double pos = 1.0;                     /* where the next output sample lies after `prev` (source samples) */
static double prev[2];
static u64 n_sectors, n_samples;
static int last_rate;

void xa_reset(void) { old[0] = old[1] = older[0] = older[1] = 0; prev[0] = prev[1] = 0; pos = 1.0; }

static void resample(double l, double r, int rate) {
    const double step = rate / 44100.0;
    while (pos <= 1.0) {
        const double ol = prev[0] + (l - prev[0]) * pos, orr = prev[1] + (r - prev[1]) * pos;
        const s16 a = (s16)(ol < -32768 ? -32768 : ol > 32767 ? 32767 : ol), b = (s16)(orr < -32768 ? -32768 : orr > 32767 ? 32767 : orr);
        if (xa_sink) xa_sink(a, b); else xa_out(a, b);
        n_samples++;
        pos += step;
    }
    pos -= 1.0;
    prev[0] = l; prev[1] = r;
}

static s16 adpcm(int t, int shift, int filter, int ch) {
    static const int f0[4] = { 0, 60, 115, 98 }, f1[4] = { 0, 0, -52, -55 };
    s32 s = t >> shift;
    s += (old[ch] * f0[filter] + older[ch] * f1[filter] + 32) >> 6;
    s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
    older[ch] = old[ch];
    old[ch] = s;
    return (s16)s;
}

/* one real-time audio sector (2352 bytes as read): decoded and sent on */
void xa_sector(const u8 *sec) {
    const u8 coding = sec[19];
    const int stereo = (coding & 3) == 1, rate = (coding >> 2) & 1 ? 18900 : 37800, bits8 = (coding >> 4) & 1;
    if (rate != last_rate) { last_rate = rate; }
    n_sectors++;
    const int units = bits8 ? 4 : 8;
    s16 buf[2][8 * 28 * 18 / 1];
    int nl = 0, nr = 0;
    for (int g = 0; g < 18; g++) {
        const u8 *grp = sec + 24 + g * 128;
        for (int u = 0; u < units; u++) {
            const u8 hdr = grp[4 + u];
            int shift = hdr & 15;
            if (shift > 12) shift = 9;
            const int filter = (hdr >> 4) & 3;
            const int ch = stereo ? (u & 1) : 0;
            for (int j = 0; j < 28; j++) {
                int t;
                if (bits8) t = (s16)(grp[16 + j * 4 + u] << 8);
                else t = (s16)(((grp[16 + j * 4 + u / 2] >> ((u & 1) * 4)) & 15) << 12);
                const s16 s = adpcm(t, shift, filter, ch);
                if (ch) buf[1][nr++] = s; else buf[0][nl++] = s;
            }
        }
    }
    /* 18.9 kHz: the samples as they are, at half the step */
    const int n = stereo ? (nl < nr ? nl : nr) : nl;
    for (int i = 0; i < n; i++) resample(buf[0][i], stereo ? buf[1][i] : buf[0][i], rate);
}

void xa_stats(FILE *f) {
    fprintf(f, "xa: %llu audio sectors decoded, %llu samples out at 44.1 kHz (last rate %d Hz)\n", (unsigned long long)n_sectors,
            (unsigned long long)n_samples, last_rate);
}
