/* Double-precision helpers shared by gs_draw.comp and gs_selftest.comp (gs_vk.c).
   ddiv: a / b correctly rounded, as the CPU's divsd gives it. A GPU's double divide needn't round
   correctly, and a GPU's fma() needn't be fused either [verified 2026-12-21: RADV, Mesa 26.2.4, on
   an RDNA 3.5 GPU and an R7 200: 177 of 8192 fma() results off by an ulp, which made the old fma-based ddiv
   wrong in 910 cases and moved a texel in TXR0's VBLANK 633 text]. So only plain, unfused (precise)
   multiplies and adds are used: Newton steps from a float reciprocal get within a couple of ulps;
   the exact remainder a - b*q comes from Dekker's product (Veltkamp splitting); one correction
   step, then of q and its neighbours the one with the smallest exact remainder wins. Every
   intermediate is precise so the compiler can't fuse or reorder (NIR may rewrite inexact maths).
   Valid for the GS's magnitudes (|values| well under 2^996, no subnormal quotients). */

/* exact b*q - p for p = b*q rounded (Dekker / Veltkamp) */
double prod_err(double b, double q, double p) {
    precise double cb = 134217729.0LF * b;
    precise double bh = cb - (cb - b);
    precise double bl = b - bh;
    precise double cq = 134217729.0LF * q;
    precise double qh = cq - (cq - q);
    precise double ql = q - qh;
    precise double e = ((bh * qh - p) + bh * ql + bl * qh) + bl * ql;
    return e;
}
/* a - b*q exactly (representable when q is within a few ulps of a/b) */
double rem_exact(double a, double b, double q) {
    precise double p = b * q;
    precise double e = prod_err(b, q, p);
    precise double r = (a - p) - e;
    return r;
}

double ddiv(double a, double b) {
    if (a == 0.0LF) return a / b;
    /* past 2^+-120 a float can't hold b or its reciprocal (Q interpolated from tiny ones gets there): scale both by the
       power of two that brings b into 1..2, exact */
    if (b != 0.0LF && (abs(b) >= 1.329227995784916e36LF || abs(b) <= 7.52316384526264e-37LF)) {
        int64_t be = (doubleBitsToInt64(b) >> 52) & 0x7ffl;
        double k = int64BitsToDouble((2046l - be) << 52);
        a = a * k; b = b * k;
    }
    precise double y = double(1.0f / float(b));
    for (int i = 0; i < 3; i++) {
        precise double e = 1.0LF - b * y;
        precise double y2 = y + y * e;
        y = y2;
    }
    precise double q = a * y;
    precise double r = rem_exact(a, b, q);
    precise double q2 = q + r * y;
    q = q2;
    int64_t bits = doubleBitsToInt64(q);
    double best = q, bestr = abs(rem_exact(a, b, q));
    for (int k = -2; k <= 2; k++) {
        if (k == 0) continue;
        double c = int64BitsToDouble(bits + int64_t(k));
        double rc = abs(rem_exact(a, b, c));
        if (rc < bestr || (rc == bestr && (doubleBitsToInt64(c) & 1l) == 0l)) { best = c; bestr = rc; }
    }
    return best;
}
