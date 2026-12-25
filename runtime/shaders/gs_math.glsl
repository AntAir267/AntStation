/* Double-precision division shared by gs_draw.comp, gs_wave.comp and gs_selftest.comp (gs_vk.c).
   ddiv: a / b correctly rounded, as the CPU's divsd gives it. A GPU's own double divide needn't round
   correctly, and a GPU's fma() needn't be fused either [verified 2026-12-21: RADV, Mesa 26.2.4, on
   an RDNA 3.5 GPU and an R7 200: 177 of 8192 fma() results off by an ulp, which made the old fma-based ddiv
   wrong in 910 cases and moved a texel in TXR0's VBLANK 633 text]. So there are three versions, and gs_vk.c
   pick_divide takes the first that passes the self-test on this GPU, at every start:
     DIV_GPU     the GPU's own divide
     DIV_PROVEN  worked out here from plain, unfused (precise) multiplies and adds: Newton steps from a float reciprocal
                 get within a couple of ulps, and one correction step nearly always lands on the answer. The exact
                 remainder a - b*q, from Dekker's product (Veltkamp splitting), proves it: under half an ulp of q
                 times b. Where it doesn't, q's neighbours are tried, and the smallest exact remainder wins.
     DIV_SEARCH  the same without the proof: the neighbours are always tried
   Every intermediate is precise so the compiler can't fuse or reorder (NIR may rewrite inexact maths).
   Valid for the GS's magnitudes (|values| well under 2^996, no subnormal quotients). */
#define DIV_GPU 0u
#define DIV_PROVEN 1u
#define DIV_SEARCH 2u
layout(constant_id = 0) const uint DIV = DIV_SEARCH;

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
    if (DIV == DIV_GPU) { precise double n = a / b; return n; }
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
    if (DIV == DIV_PROVEN) {
        /* strictly under: a tie goes to the search, and so does a power of two, whose gap below is half as wide */
        double ulp = int64BitsToDouble((bits & 0x7ff0000000000000l) - (52l << 52));
        if ((bits & 0xfffffffffffffl) != 0l && bestr + bestr < ulp * abs(b)) return q;
    }
    for (int k = -2; k <= 2; k++) {
        if (k == 0) continue;
        double c = int64BitsToDouble(bits + int64_t(k));
        double rc = abs(rem_exact(a, b, c));
        if (rc < bestr || (rc == bestr && (doubleBitsToInt64(c) & 1l) == 0l)) { best = c; bestr = rc; }
    }
    return best;
}
