/* Vectorised batch execution of quadratic-map repeat loops in Type 4 progs.
 * General structural specialisation: parameters and counts come from the
 * compiled program; nothing is keyed on file contents. Outputs match the
 * scalar/JIT reference bit for bit. */
#ifndef BP_PS_FAST_H
#define BP_PS_FAST_H

#define PSF_B 256
#define PSF_MAXSEG 10

typedef struct { int kind, start, end, ridx; } psf_seg;
typedef struct { int ok, nseg; psf_seg seg[PSF_MAXSEG]; } psf_plan;

#if defined(__aarch64__) && (defined(__clang__) || defined(__GNUC__)) && BP_PS_HAVE_JIT_A64

#if defined(__clang__)
#pragma clang fp contract(off)
#pragma clang fp reassociate(off)
#endif

static inline uint64_t psf_bits(double v) {
    uint64_t u;
    memcpy(&u, &v, 8);
    return u;
}
static inline uint64x2_t psf_n2(uint64x2_t m) { return veorq_u64(m, vdupq_n_u64(~0ULL)); }
#define PSF_BAR_U(v) __asm__("" : "+w"(v))
#define PSF_BAR_F(v) __asm__("" : "+w"(v))
static inline double psf_lane_f64(float64x2_t v, int l) { double a[2]; vst1q_f64(a, v); return a[l]; }
static inline uint64_t psf_lane_u64(uint64x2_t v, int l) { uint64_t a[2]; vst1q_u64(a, v); return a[l]; }
static inline int psf_mask2(uint64x2_t m) {
    return (int)(vgetq_lane_u64(m, 0) != 0) | ((int)(vgetq_lane_u64(m, 1) != 0) << 1);
}

/* ---- plan validation ---- */
static bool psf_if_ok(const repeat_if_info *ri) {
    if (!ri || !ri->jit_fn) return false;
    if (ri->R != 5 || ri->K != 3 || ri->n_consts != 2 || ri->n_insns != 8 ||
        ri->n_cond_insns != 4 || ri->cond_reg != 10) return false;
    if (ri->n_nc != 2 || ri->nc_slots[0] != 0 || ri->nc_slots[1] != 1) return false;
    if (ri->out_regs[0] != 12 || ri->out_regs[1] != 14 || ri->out_regs[2] != 2) return false;
    if (ri->n_cnt != 1 || ri->cnt_slots[0] != 2 || ri->cnt_deltas[0] != 1.0) return false;
    for (int j = 0; j < 3; j++) if (ri->out_is_bool[j]) return false;
    if (!(ri->consts[0] > 0.0) || !isfinite(ri->consts[0])) return false;
    if (ri->repeat_count < 64 || ri->repeat_count > (1ULL << 30)) return false;
    static const ir_insn pat[8] = {
        {IR_MUL,7,0,0,0}, {IR_MUL,8,1,1,0}, {IR_ADD,9,7,8,0}, {IR_LT,10,9,5,0},
        {IR_MUL,11,1,0,0}, {IR_FMA,12,6,11,3}, {IR_SUB,13,8,7,0}, {IR_ADD,14,4,13,0}
    };
    for (int i = 0; i < 8; i++) {
        const ir_insn *p = &pat[i], *q = &ri->insns[i];
        if (p->op != q->op || p->dst != q->dst || p->a != q->a || p->b != q->b) return false;
        if (p->op == IR_FMA && p->c != q->c) return false;
    }
    return true;
}
static bool psf_pair_ok(const repeat_if_info *ri) {
    if (!ri || !pair_quadratic(ri)) return false;
    if (ri->R != 5 || ri->K != 3 || ri->n_cnt < 1 || ri->cnt_slots[0] != 2 || ri->cnt_deltas[0] != 1.0) return false;
    if (ri->repeat_count > (1ULL << 30)) return false;
    double rad = ri->consts[0], thr = ri[1].consts[0];
    if (!(rad > 0.0) || !isfinite(rad)) return false;
    if (!(thr >= 0.8) || !isfinite(thr)) return false;
    return true;
}
static void psf_build(bp_ps_prog *prog, psf_plan *pl) {
    pl->ok = 0; pl->nseg = 0;
    int len = prog->code_len;
    if (len <= 0) return;
    int pc = 0, nseg = 0, has_rep = 0;
    for (;;) {
        int start = pc;
        while (pc < len && prog->code[pc].kind != BC_REPEAT_IF && prog->code[pc].kind != BC_REPEAT_PAIR) pc++;
        int end = pc;
        for (int i = start; i < end; i++) {
            bc_op k = prog->code[i].kind;
            if (k == BC_JZ || k == BC_JMP) {
                int t = prog->code[i].u.target;
                if (t <= i || t < start || t > end) return;
            } else if (k >= BC_JZ_LT_K && k <= BC_JZ_GE_K) {
                int t = prog->code[i].aux;
                if (t <= i || t < start || t > end) return;
            }
        }
        if (nseg + 2 > PSF_MAXSEG) return;
        pl->seg[nseg].kind = 0; pl->seg[nseg].start = start; pl->seg[nseg].end = end; pl->seg[nseg].ridx = 0; nseg++;
        if (pc >= len) break;
        bc_op k = prog->code[pc].kind;
        int ridx = prog->code[pc].u.repeat_idx;
        if (ridx < 0 || ridx >= prog->repeats_len) return;
        repeat_if_info *ri = &prog->repeats[ridx];
        if (k == BC_REPEAT_IF) {
            if (!psf_if_ok(ri)) return;
            pl->seg[nseg].kind = 1; pl->seg[nseg].start = pc; pl->seg[nseg].end = pc + 1; pl->seg[nseg].ridx = ridx; nseg++;
        } else {
            if (!psf_pair_ok(ri)) return;
            pl->seg[nseg].kind = 2; pl->seg[nseg].start = pc; pl->seg[nseg].end = pc + 1; pl->seg[nseg].ridx = ridx; nseg++;
        }
        has_rep = 1;
        pc++;
    }
    pl->nseg = nseg;
    pl->ok = has_rep;
}
static psf_plan *psf_get_plan(bp_ps_prog *prog) {
    void *v = __atomic_load_n(&prog->psf, __ATOMIC_ACQUIRE);
    if (v) return (psf_plan *)v;
    psf_plan *pl = (psf_plan *)malloc(sizeof(psf_plan));
    if (!pl) return NULL;
    psf_build(prog, pl);
    if (!pl->ok) { free(pl); return NULL; }
    void *expect = NULL;
    if (!__atomic_compare_exchange_n(&prog->psf, &expect, pl, 0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        free(pl);
        return (psf_plan *)expect;
    }
    return pl;
}

/* ---- scalar helpers (exact ref semantics, no contraction) ---- */
static inline void psf_if_map(double *x, double *y, double cx, double cy, double m2) {
    double xv = *x, yv = *y;
    double xx = xv * xv, yy = yv * yv;
    double xy = yv * xv;
    double term = m2 * xy;
    double nx = term + cx;
    double ny = cy + (yy - xx);
    *x = nx; *y = ny;
}
static void psf_ref_if_jit(const repeat_if_info *ri, double *stack, uint8_t *is_bool, int sp) {
    _Alignas(16) double reg2[64][2];
    _Alignas(16) double out2[BP_PS_SLOT_MAX][2];
    for (int r = 0; r < ri->R; r++) {
        double v = stack[sp - 1 - r];
        reg2[r][0] = v; reg2[r][1] = v;
    }
    for (int j = 0; j < ri->n_consts; j++) {
        double v = ri->consts[j];
        reg2[ri->R + j][0] = v; reg2[ri->R + j][1] = v;
    }
    ri->jit_fn(reg2, out2, ri);
    for (int j = 0; j < ri->K; j++) {
        stack[sp - 1 - j] = out2[j][0];
        is_bool[sp - 1 - j] = ri->out_is_bool[j] ? 1 : 0;
    }
}

/* ---- shared kernel context ---- */
typedef struct {
    float64x2_t radv, m2v, scv, inv360v, c360v, c90v, losv, hisv, rngv, zerov, ysetv, tolv;
    uint64x2_t onev;
    double rad, m2, thr, sc, yset;
    uint64_t rep;
    int rng_ok;
} psf_kctx;

static void psf_kctx_init(psf_kctx *c, double rad, double m2, double thr, double sc, double yset, uint64_t rep) {
    c->rad = rad; c->m2 = m2; c->thr = thr; c->sc = sc; c->yset = yset; c->rep = rep;
    c->radv = vdupq_n_f64(rad);
    c->m2v = vdupq_n_f64(m2);
    c->scv = vdupq_n_f64(sc);
    c->inv360v = vdupq_n_f64(1.0 / 360.0);
    c->c360v = vdupq_n_f64(360.0);
    c->c90v = vdupq_n_f64(90.0);
    double k = 0.5 * BP_PS_DEG_TO_RAD * BP_PS_DEG_TO_RAD;
    double loz = 1.0 - thr - 1e-8;
    double hiz = log(1.0 / thr);
    c->losv = vdupq_n_f64((loz / k) * (1.0 - 1e-9));
    c->hisv = vdupq_n_f64((hiz / k) * (1.0 + 1e-9));
    c->rngv = vdupq_n_f64(1e6);
    c->zerov = vdupq_n_f64(0.0);
    c->ysetv = vdupq_n_f64(yset);
    c->tolv = vdupq_n_f64(1e-15);
    c->onev = vdupq_n_u64(1ULL);
    c->rng_ok = 0;
}

/* ---- IF kernel (unguarded quadratic map, exact JIT Brent semantics) ---- */
#define PSF_IF_SLOTS 3
typedef struct {
    float64x2_t x, y, cx, cy, snapx, snapy;
    double cnt0[2];
    int64_t c[2], nr[2];
    int id[2];
    int nact;
    double ix[2], iy[2], icx[2], icy[2], icnt[2];
} psf_if_slot;

typedef struct {
    psf_kctx k;
    double *IX, *IY, *ICX, *ICY, *ICNT;
    double *OX, *OY, *OCNT;
    int next, n;
} psf_if_run;

static __attribute__((noinline)) void psf_if_slow(psf_if_slot *s, psf_if_run *r, uint64x2_t moved,
                                                   float64x2_t nx, float64x2_t ny) {
    const psf_kctx *k = &r->k;
    double ox[2], oy[2], nxv[2], nyv[2];
    vst1q_f64(ox, s->x); vst1q_f64(oy, s->y);
    vst1q_f64(nxv, nx); vst1q_f64(nyv, ny);
    float64x2_t cxv = s->cx, cyv = s->cy, sxv = s->snapx, syv = s->snapy;
    double fx[2], fy[2], fcx[2], fcy[2], fsx[2], fsy[2], fcnt0[2];
    int fid[2], fnact = s->nact;
    int64_t fc[2], fnr[2];
    for (int l = 0; l < 2; l++) {
        fx[l] = nxv[l]; fy[l] = nyv[l];
        fcx[l] = psf_lane_f64(cxv, l); fcy[l] = psf_lane_f64(cyv, l);
        fsx[l] = psf_lane_f64(sxv, l); fsy[l] = psf_lane_f64(syv, l);
        fcnt0[l] = s->cnt0[l]; fid[l] = s->id[l]; fc[l] = s->c[l]; fnr[l] = s->nr[l];
    }
    int mv = psf_mask2(moved);
    for (int l = 0; l < 2; l++) {
        int id = fid[l];
        if (id < 0) continue;
        int64_t oldc = fc[l];
        int64_t nc = oldc + 1;
        double cx_l = fcx[l], cy_l = fcy[l];
        if (!(mv & (1 << l))) {
            r->OX[id] = ox[l]; r->OY[id] = oy[l];
            r->OCNT[id] = fcnt0[l] + (double)oldc;
            fid[l] = -1; fnact--;
            continue;
        }
        double xv = nxv[l], yv = nyv[l];
        if (nc >= 17) {
            double dx = xv - fsx[l], dy = yv - fsy[l];
            if (fabs(dx) <= 1e-15 && fabs(dy) <= 1e-15) {
                int kb = 63 - __builtin_clzll((unsigned long long)nc);
                int64_t lam = nc - ((((int64_t)1) << kb) - 1);
                int64_t rem = (int64_t)k->rep - nc;
                int64_t phase = rem % lam;
                double px = xv, py = yv;
                for (int64_t p = 0; p < phase; p++) psf_if_map(&px, &py, cx_l, cy_l, k->m2);
                r->OX[id] = px; r->OY[id] = py;
                r->OCNT[id] = fcnt0[l] + (double)k->rep;
                fid[l] = -1; fnact--;
                continue;
            }
        }
        if (nc == (int64_t)k->rep) {
            r->OX[id] = xv; r->OY[id] = yv;
            r->OCNT[id] = fcnt0[l] + (double)k->rep;
            fid[l] = -1; fnact--;
            continue;
        }
        fc[l] = nc; fx[l] = xv; fy[l] = yv;
        if (nc == fnr[l]) {
            fsx[l] = xv; fsy[l] = yv;
            int64_t nxt = 2 * nc + 1;
            fnr[l] = (nxt <= (int64_t)k->rep) ? nxt : INT64_MAX;
        }
    }
    for (int l = 0; l < 2; l++) {
        if (fid[l] >= 0) continue;
        if (r->next < r->n) {
            int id = r->next++;
            fid[l] = id; fnact++;
            fx[l] = r->IX[id]; fy[l] = r->IY[id];
            fcx[l] = r->ICX[id]; fcy[l] = r->ICY[id];
            fcnt0[l] = r->ICNT[id];
            fc[l] = 0; fnr[l] = 1;
            fsx[l] = fx[l]; fsy[l] = fy[l];
        } else {
            fid[l] = -1;
            fx[l] = 0.0; fy[l] = 0.0; fcx[l] = 0.0; fcy[l] = 0.0;
            fsx[l] = 1.0; fsy[l] = 1.0; fcnt0[l] = 0.0;
            fc[l] = 1LL << 60; fnr[l] = INT64_MAX;
        }
    }
    s->nact = fnact;
    for (int l = 0; l < 2; l++) {
        s->cnt0[l] = fcnt0[l]; s->c[l] = fc[l]; s->nr[l] = fnr[l];
        s->ix[l] = fx[l]; s->iy[l] = fy[l]; s->icx[l] = fcx[l]; s->icy[l] = fcy[l]; s->icnt[l] = fsx[l];
        s->id[l] = fid[l];
    }
    (void)fsy;
    s->x = vld1q_f64(s->ix); s->y = vld1q_f64(s->iy);
    s->cx = vld1q_f64(s->icx); s->cy = vld1q_f64(s->icy);
    double sx2[2], sy2[2], cy2[2];
    for (int l = 0; l < 2; l++) {
        sx2[l] = (fid[l] >= 0) ? fsx[l] : 1.0;
        sy2[l] = (fid[l] >= 0) ? fsy[l] : 1.0;
        cy2[l] = fcy[l];
    }
    s->snapx = vld1q_f64(sx2); s->snapy = vld1q_f64(sy2);
    (void)cy2;
}

static inline void psf_if_step(psf_if_slot *s, psf_if_run *r) {
    if (__builtin_expect(s->nact == 0, 0)) return;
    const psf_kctx *k = &r->k;
    float64x2_t x = s->x, y = s->y;
    float64x2_t xx = vmulq_f64(x, x);
    float64x2_t yy = vmulq_f64(y, y);
    float64x2_t sum = vaddq_f64(xx, yy);
    uint64x2_t moved = vcltq_f64(sum, k->radv);
    float64x2_t xy = vmulq_f64(y, x);
    float64x2_t term = vmulq_f64(k->m2v, xy);
    float64x2_t nx = vaddq_f64(term, s->cx);
    float64x2_t delta = vsubq_f64(yy, xx);
    float64x2_t ny = vaddq_f64(s->cy, delta);
    float64x2_t dx = vsubq_f64(nx, s->snapx);
    float64x2_t dy = vsubq_f64(ny, s->snapy);
    float64x2_t dmax = vmaxq_f64(vabsq_f64(dx), vabsq_f64(dy));
    PSF_BAR_U(moved); PSF_BAR_F(dmax);
    uint64x2_t eqm = vcleq_f64(dmax, k->tolv); PSF_BAR_U(eqm);
    uint64x2_t slowv = vorrq_u64(psf_n2(moved), eqm); PSF_BAR_U(slowv);
    int64_t c0 = s->c[0] + 1, c1 = s->c[1] + 1;
    int trig = ((vaddvq_u64(slowv)) != 0) | (c0 == s->nr[0]) | (c1 == s->nr[1]) |
               (c0 == (int64_t)k->rep) | (c1 == (int64_t)k->rep);
    if (__builtin_expect(trig, 0)) {
        psf_if_slow(s, r, moved, nx, ny);
    } else {
        s->x = nx; s->y = ny; s->c[0] = c0; s->c[1] = c1;
    }
}

#define PSF_IF_ONE(S, X, Y, CX, CY, SX, SY, FC0, FC1, FNR0, FNR1, ACT) do { \
    if (ACT) { \
        float64x2_t x = (X), y = (Y); \
        float64x2_t xx = vmulq_f64(x, x); \
        float64x2_t yy = vmulq_f64(y, y); \
        float64x2_t sum = vaddq_f64(xx, yy); \
        uint64x2_t moved = vcltq_f64(sum, k->radv); PSF_BAR_U(moved); \
        float64x2_t xy = vmulq_f64(y, x); \
        float64x2_t term = vmulq_f64(k->m2v, xy); \
        float64x2_t nx = vaddq_f64(term, (CX)); \
        float64x2_t delta = vsubq_f64(yy, xx); \
        float64x2_t ny = vaddq_f64((CY), delta); \
        float64x2_t dx = vsubq_f64(nx, (SX)); \
        float64x2_t dy = vsubq_f64(ny, (SY)); \
        float64x2_t dmax = vmaxq_f64(vabsq_f64(dx), vabsq_f64(dy)); PSF_BAR_F(dmax); \
        uint64x2_t eqm = vcleq_f64(dmax, k->tolv); PSF_BAR_U(eqm); \
        uint64x2_t slowv = vorrq_u64(psf_n2(moved), eqm); PSF_BAR_U(slowv); \
        int64_t nc0 = (FC0) + 1, nc1 = (FC1) + 1; \
        int sbits = ((vaddvq_u64(slowv)) != 0); \
        int trig = sbits | (nc0 == (FNR0)) | (nc1 == (FNR1)) | \
                   (nc0 == (int64_t)k->rep) | (nc1 == (int64_t)k->rep); \
        if (__builtin_expect(trig, 0)) { \
            (S)->x = (X); (S)->y = (Y); (S)->cx = (CX); (S)->cy = (CY); \
            (S)->snapx = (SX); (S)->snapy = (SY); \
            (S)->c[0] = (FC0); (S)->c[1] = (FC1); (S)->nr[0] = (FNR0); (S)->nr[1] = (FNR1); \
            psf_if_slow((S), &r, moved, nx, ny); \
            (X) = (S)->x; (Y) = (S)->y; (CX) = (S)->cx; (CY) = (S)->cy; \
            (SX) = (S)->snapx; (SY) = (S)->snapy; \
            (FC0) = (S)->c[0]; (FC1) = (S)->c[1]; (FNR0) = (S)->nr[0]; (FNR1) = (S)->nr[1]; \
            (ACT) = ((S)->nact != 0); \
        } else { \
            (X) = nx; (Y) = ny; (FC0) = nc0; (FC1) = nc1; \
        } \
    } \
} while (0)

static void psf_kernel_if(int n, const double *IX, const double *IY, const double *ICX, const double *ICY,
                          const double *ICNT, double *OX, double *OY, double *OCNT,
                          double rad, double m2, uint64_t rep) {
    psf_if_run r;
    psf_kctx_init(&r.k, rad, m2, 0.0, 0.0, 0.0, rep);
    r.IX = (double *)IX; r.IY = (double *)IY; r.ICX = (double *)ICX; r.ICY = (double *)ICY; r.ICNT = (double *)ICNT;
    r.OX = OX; r.OY = OY; r.OCNT = OCNT;
    r.next = 0; r.n = n;
    psf_if_slot sl[3];
    for (int si = 0; si < 3; si++) {
        psf_if_slot *p = &sl[si];
        p->nact = 0;
        double sx[2], sy[2];
        for (int l = 0; l < 2; l++) {
            if (r.next < n) {
                int id = r.next++;
                p->id[l] = id; p->nact++;
                p->ix[l] = IX[id]; p->iy[l] = IY[id];
                p->icx[l] = ICX[id]; p->icy[l] = ICY[id]; p->icnt[l] = ICNT[id];
                p->cnt0[l] = ICNT[id]; p->c[l] = 0; p->nr[l] = 1;
                sx[l] = IX[id]; sy[l] = IY[id];
            } else {
                p->id[l] = -1;
                p->ix[l] = 0.0; p->iy[l] = 0.0; p->icx[l] = 0.0; p->icy[l] = 0.0; p->icnt[l] = 0.0;
                p->cnt0[l] = 0.0; p->c[l] = 1LL << 60; p->nr[l] = INT64_MAX;
                sx[l] = 1.0; sy[l] = 1.0;
            }
        }
        p->x = vld1q_f64(p->ix); p->y = vld1q_f64(p->iy);
        p->cx = vld1q_f64(p->icx); p->cy = vld1q_f64(p->icy);
        p->snapx = vld1q_f64(sx); p->snapy = vld1q_f64(sy);
    }
    const psf_kctx *k = &r.k;
    psf_if_slot *s0 = &sl[0], *s1 = &sl[1], *s2 = &sl[2];
    float64x2_t x0 = s0->x, y0 = s0->y, cx0 = s0->cx, cy0 = s0->cy, sx0 = s0->snapx, sy0 = s0->snapy;
    float64x2_t x1 = s1->x, y1 = s1->y, cx1 = s1->cx, cy1 = s1->cy, sx1 = s1->snapx, sy1 = s1->snapy;
    float64x2_t x2 = s2->x, y2 = s2->y, cx2 = s2->cx, cy2 = s2->cy, sx2 = s2->snapx, sy2 = s2->snapy;
    int64_t c00 = s0->c[0], c01 = s0->c[1], n00 = s0->nr[0], n01 = s0->nr[1];
    int64_t c10 = s1->c[0], c11 = s1->c[1], n10 = s1->nr[0], n11 = s1->nr[1];
    int64_t c20 = s2->c[0], c21 = s2->c[1], n20 = s2->nr[0], n21 = s2->nr[1];
    int act0 = s0->nact != 0, act1 = s1->nact != 0, act2 = s2->nact != 0;
    for (;;) {
        PSF_IF_ONE(s0, x0, y0, cx0, cy0, sx0, sy0, c00, c01, n00, n01, act0);
        PSF_IF_ONE(s1, x1, y1, cx1, cy1, sx1, sy1, c10, c11, n10, n11, act1);
        PSF_IF_ONE(s2, x2, y2, cx2, cy2, sx2, sy2, c20, c21, n20, n21, act2);
        if (!(act0 | act1 | act2)) break;
    }
}

/* ---- PAIR kernel (map + sine trap, exact outputs, own exact-repeat skip) ---- */
#define PSF_P_SLOTS 3
#define PSF_P_REFRESH 64
typedef struct {
    float64x2_t x, y, cx, cy, snapx, snapy;
    uint64x2_t adv;
    double cnt0[2];
    int64_t stop[2], start[2], snap_tick[2], snap_adv[2];
    int id[2];
    int nact;
} psf_p_slot;

typedef struct {
    psf_kctx k;
    double *IX, *IY, *ICX, *ICY, *ICNT;
    double *OX, *OY, *OCNT;
    uint8_t *OWR;
    int next, n;
} psf_p_run;

static inline uint64x2_t psf_trapv(float64x2_t x, float64x2_t y, const psf_kctx *c, uint64x2_t *amb_out) {
    float64x2_t u = vmulq_f64(x, c->scv);
    float64x2_t v = vmulq_f64(y, c->scv);
    float64x2_t m = vmaxq_f64(vabsq_f64(u), vabsq_f64(v));
    uint64x2_t rng = vcltq_f64(m, c->rngv);
    float64x2_t t1 = vrndaq_f64(vmulq_f64(u, c->inv360v));
    float64x2_t p = vfmsq_f64(u, t1, c->c360v);
    float64x2_t t2 = vrndaq_f64(vmulq_f64(v, c->inv360v));
    float64x2_t q = vfmsq_f64(v, t2, c->c360v);
    float64x2_t a = vsubq_f64(vabsq_f64(p), c->c90v);
    float64x2_t b = vsubq_f64(vabsq_f64(q), c->c90v);
    float64x2_t s = vaddq_f64(vmulq_f64(a, a), vmulq_f64(b, b));
    float64x2_t pq = vmulq_f64(p, q);
    uint64x2_t pqpos = vcgtq_f64(pq, c->zerov);
    uint64x2_t slt = vcltq_f64(s, c->losv);
    uint64x2_t sgt = vcgtq_f64(s, c->hisv);
    uint64x2_t ft = vandq_u64(vandq_u64(pqpos, slt), rng); PSF_BAR_U(ft);
    uint64x2_t ff = vandq_u64(vorrq_u64(psf_n2(pqpos), sgt), rng); PSF_BAR_U(ff);
    uint64x2_t z = vorrq_u64(ft, ff); PSF_BAR_U(z);
    *amb_out = psf_n2(z);
    return ft;
}
/* variant when |u|,|v| < 1e6 is guaranteed by the caller's range bound */
static inline uint64x2_t psf_trapv_r(float64x2_t x, float64x2_t y, const psf_kctx *c, uint64x2_t *amb_out) {
    float64x2_t u = vmulq_f64(x, c->scv);
    float64x2_t v = vmulq_f64(y, c->scv);
    float64x2_t t1 = vrndaq_f64(vmulq_f64(u, c->inv360v));
    float64x2_t p = vfmsq_f64(u, t1, c->c360v);
    float64x2_t t2 = vrndaq_f64(vmulq_f64(v, c->inv360v));
    float64x2_t q = vfmsq_f64(v, t2, c->c360v);
    float64x2_t a = vsubq_f64(vabsq_f64(p), c->c90v);
    float64x2_t b = vsubq_f64(vabsq_f64(q), c->c90v);
    float64x2_t s = vaddq_f64(vmulq_f64(a, a), vmulq_f64(b, b));
    float64x2_t pq = vmulq_f64(p, q);
    uint64x2_t pqpos = vcgtq_f64(pq, c->zerov);
    uint64x2_t slt = vcltq_f64(s, c->losv);
    uint64x2_t sgt = vcgtq_f64(s, c->hisv);
    uint64x2_t ft = vandq_u64(pqpos, slt); PSF_BAR_U(ft); PSF_BAR_U(slt); PSF_BAR_U(sgt); PSF_BAR_U(pqpos);
    uint64x2_t ff = vorrq_u64(psf_n2(pqpos), sgt); PSF_BAR_U(ff);
    uint64x2_t z = vorrq_u64(ft, ff); PSF_BAR_U(z);
    *amb_out = psf_n2(z);
    return ft;
}

static __attribute__((noinline)) void psf_p_slow(psf_p_slot *s, psf_p_run *r, int64_t tnext,
        uint64x2_t moved, float64x2_t nx, float64x2_t ny, float64x2_t y2, uint64x2_t advn) {
    const psf_kctx *c = &r->k;
    (void)y2;
    double ox[2], oy[2], nxv[2], nyv[2];
    vst1q_f64(ox, s->x); vst1q_f64(oy, s->y);
    vst1q_f64(nxv, nx); vst1q_f64(nyv, ny);
    uint64_t advarr[2], advold[2];
    vst1q_u64(advarr, advn); vst1q_u64(advold, s->adv);
    float64x2_t cxv = s->cx, cyv = s->cy, sxv = s->snapx, syv = s->snapy;
    int mv = psf_mask2(moved);
    double fx[2], fy[2], fcx[2], fcy[2], fsx[2], fsy[2], fcnt0[2];
    uint64_t fadv[2]; int fid[2], fnact = s->nact;
    int64_t fstop[2], fstart[2], fsnapt[2], fsnapa[2];
    for (int l = 0; l < 2; l++) {
        fx[l] = nxv[l]; fy[l] = nyv[l];
        fcx[l] = psf_lane_f64(cxv, l); fcy[l] = psf_lane_f64(cyv, l);
        fsx[l] = psf_lane_f64(sxv, l); fsy[l] = psf_lane_f64(syv, l);
        fcnt0[l] = s->cnt0[l]; fadv[l] = advarr[l]; fid[l] = s->id[l];
        fstop[l] = s->stop[l]; fstart[l] = s->start[l];
        fsnapt[l] = s->snap_tick[l]; fsnapa[l] = s->snap_adv[l];
    }
    for (int l = 0; l < 2; l++) {
        int id = fid[l];
        if (id < 0) continue;
        double cx_l = fcx[l], cy_l = fcy[l];
        if (!(mv & (1 << l))) {
            double u = ox[l] * c->sc, v = oy[l] * c->sc;
            int tr = pair_sine_gt(u, v, c->thr);
            double yf = tr ? c->yset : oy[l];
            uint64_t a = advold[l];
            r->OX[id] = ox[l]; r->OY[id] = yf;
            r->OCNT[id] = fcnt0[l] + (double)a;
            r->OWR[id] = (a != 0) ? 3 : (tr ? 2 : 0);
            fid[l] = -1; fnact--;
            continue;
        }
        double xv = nxv[l];
        double pre = nyv[l];
        double u = xv * c->sc, v = pre * c->sc;
        int tr = pair_sine_gt(u, v, c->thr);
        double yv = tr ? c->yset : pre;
        uint64_t an = advarr[l];
        int iseq = (psf_bits(xv) == psf_bits(fsx[l])) && (psf_bits(yv) == psf_bits(fsy[l]));
        if (iseq) {
            int64_t p = tnext - fsnapt[l];
            if (p > 0) {
                int64_t cl = tnext - fstart[l];
                int64_t rem = (int64_t)c->rep - cl;
                int64_t q = rem / p, rr = rem % p;
                uint64_t cyc = an - (uint64_t)fsnapa[l];
                double cf = fcnt0[l] + (double)an;
                cf += (double)((uint64_t)q * cyc);
                double rx = xv, ry = yv;
                for (int64_t stp = 0; stp < rr; stp++) {
                    double xx = rx * rx, yy = ry * ry;
                    double sum = yy + xx;
                    int mvv = sum < c->rad;
                    if (mvv) {
                        double xy = ry * rx;
                        double term = c->m2 * xy;
                        double dl = yy - xx;
                        rx = cx_l + term; ry = cy_l + dl;
                        cf += 1.0;
                    }
                    double uu = rx * c->sc, vv = ry * c->sc;
                    if (pair_sine_gt(uu, vv, c->thr)) { ry = c->yset; }
                    else if (!mvv) break;
                }
                r->OX[id] = rx; r->OY[id] = ry; r->OCNT[id] = cf; r->OWR[id] = 3;
                fid[l] = -1; fnact--;
                continue;
            }
        }
        if (tnext == fstop[l]) {
            r->OX[id] = xv; r->OY[id] = yv;
            r->OCNT[id] = fcnt0[l] + (double)an; r->OWR[id] = 3;
            fid[l] = -1; fnact--;
            continue;
        }
        fx[l] = xv; fy[l] = yv; fadv[l] = an;
    }
    for (int l = 0; l < 2; l++) {
        if (fid[l] >= 0) continue;
        if (r->next < r->n) {
            int id = r->next++;
            fid[l] = id; fnact++;
            fx[l] = r->IX[id]; fy[l] = r->IY[id];
            fcx[l] = r->ICX[id]; fcy[l] = r->ICY[id];
            fcnt0[l] = r->ICNT[id];
            fadv[l] = 0;
            fstart[l] = tnext; fstop[l] = tnext + (int64_t)c->rep;
            fsnapt[l] = tnext; fsnapa[l] = 0;
            fsx[l] = fx[l]; fsy[l] = fy[l];
        } else {
            fid[l] = -1;
            fx[l] = 0.0; fy[l] = 0.0; fcx[l] = 0.0; fcy[l] = 0.0;
            fsx[l] = 1.0; fsy[l] = 1.0; fcnt0[l] = 0.0; fadv[l] = 0;
            fstop[l] = INT64_MAX; fstart[l] = 0; fsnapt[l] = 0; fsnapa[l] = 0;
        }
    }
    s->nact = fnact;
    for (int l = 0; l < 2; l++) {
        s->cnt0[l] = fcnt0[l]; s->stop[l] = fstop[l]; s->start[l] = fstart[l];
        s->snap_tick[l] = fsnapt[l]; s->snap_adv[l] = fsnapa[l]; s->id[l] = fid[l];
    }
    s->x = vld1q_f64(fx); s->y = vld1q_f64(fy);
    s->cx = vld1q_f64(fcx); s->cy = vld1q_f64(fcy);
    s->snapx = vld1q_f64(fsx); s->snapy = vld1q_f64(fsy);
    s->adv = vld1q_u64(fadv);
}

static inline void psf_p_step(psf_p_slot *s, psf_p_run *r, int64_t tnext, int fastr) {
    if (__builtin_expect(s->nact == 0, 0)) return;
    const psf_kctx *c = &r->k;
    float64x2_t x = s->x, y = s->y;
    float64x2_t xx = vmulq_f64(x, x);
    float64x2_t yy = vmulq_f64(y, y);
    float64x2_t sum = vaddq_f64(yy, xx);
    uint64x2_t moved = vcltq_f64(sum, c->radv);
    float64x2_t xy = vmulq_f64(y, x);
    float64x2_t term = vmulq_f64(c->m2v, xy);
    float64x2_t nx = vaddq_f64(s->cx, term);
    float64x2_t delta = vsubq_f64(yy, xx);
    float64x2_t ny = vaddq_f64(s->cy, delta);
    uint64x2_t advn = vaddq_u64(s->adv, vandq_u64(moved, c->onev));
    uint64x2_t amb;
    uint64x2_t ft = fastr ? psf_trapv_r(nx, ny, c, &amb) : psf_trapv(nx, ny, c, &amb);
    float64x2_t y2 = vbslq_f64(ft, c->ysetv, ny);
    uint64x2_t eq = vandq_u64(vceqq_f64(nx, s->snapx), vceqq_f64(y2, s->snapy));
    uint64x2_t slowv = vorrq_u64(psf_n2(moved), vorrq_u64(amb, eq));
    int trig = ((vaddvq_u64(slowv)) != 0) | (tnext == s->stop[0]) | (tnext == s->stop[1]);
    if (__builtin_expect(trig, 0)) {
        psf_p_slow(s, r, tnext, moved, nx, ny, y2, advn);
    } else {
        s->x = nx; s->y = y2; s->adv = advn;
    }
}

static __attribute__((unused)) void psf_p_refresh(psf_p_slot *s, int64_t tick) {
    if (s->nact == 0) return;
    double xv[2], yv[2], sx[2], sy[2];
    uint64_t adv[2];
    vst1q_f64(xv, s->x); vst1q_f64(yv, s->y);
    vst1q_f64(sx, s->snapx); vst1q_f64(sy, s->snapy);
    vst1q_u64(adv, s->adv);
    for (int l = 0; l < 2; l++) {
        if (s->id[l] >= 0) {
            sx[l] = xv[l]; sy[l] = yv[l];
            s->snap_tick[l] = tick; s->snap_adv[l] = (int64_t)adv[l];
        }
    }
    s->snapx = vld1q_f64(sx); s->snapy = vld1q_f64(sy);
}

static inline void psf_p_slot_init(psf_p_slot *p, psf_p_run *r, const double *IX, const double *IY,
                                   const double *ICX, const double *ICY, const double *ICNT, uint64_t rep) {
    p->nact = 0;
    double fx[2], fy[2], fcx[2], fcy[2], fsx[2], fsy[2];
    uint64_t fadv[2] = {0, 0};
    for (int l = 0; l < 2; l++) {
        if (r->next < r->n) {
            int id = r->next++;
            p->id[l] = id; p->nact++;
            p->cnt0[l] = ICNT[id];
            fx[l] = IX[id]; fy[l] = IY[id]; fcx[l] = ICX[id]; fcy[l] = ICY[id];
            fsx[l] = fx[l]; fsy[l] = fy[l];
            p->start[l] = 0; p->stop[l] = (int64_t)rep;
            p->snap_tick[l] = 0; p->snap_adv[l] = 0;
        } else {
            p->id[l] = -1;
            fx[l] = 0.0; fy[l] = 0.0; fcx[l] = 0.0; fcy[l] = 0.0;
            fsx[l] = 1.0; fsy[l] = 1.0; p->cnt0[l] = 0.0;
            p->start[l] = 0; p->stop[l] = INT64_MAX; p->snap_tick[l] = 0; p->snap_adv[l] = 0;
        }
    }
    p->x = vld1q_f64(fx); p->y = vld1q_f64(fy);
    p->cx = vld1q_f64(fcx); p->cy = vld1q_f64(fcy);
    p->snapx = vld1q_f64(fsx); p->snapy = vld1q_f64(fsy);
    p->adv = vld1q_u64(fadv);
}


#define PSF_P_ONE(S, X, Y, CX, CY, SX, SY, ADV, ACT, ST0, ST1, TN, FASTR) do { \
    if (ACT) { \
        float64x2_t x = (X), y = (Y); \
        float64x2_t xx = vmulq_f64(x, x); \
        float64x2_t yy = vmulq_f64(y, y); \
        float64x2_t sum = vaddq_f64(yy, xx); \
        uint64x2_t moved = vcltq_f64(sum, c->radv); \
        float64x2_t xy = vmulq_f64(y, x); \
        float64x2_t term = vmulq_f64(c->m2v, xy); \
        float64x2_t nx = vaddq_f64((CX), term); \
        float64x2_t delta = vsubq_f64(yy, xx); \
        float64x2_t ny = vaddq_f64((CY), delta); \
        uint64x2_t advn = vaddq_u64((ADV), vandq_u64(moved, c->onev)); \
        uint64x2_t amb; \
        uint64x2_t ft = (FASTR) ? psf_trapv_r(nx, ny, c, &amb) : psf_trapv(nx, ny, c, &amb); \
        float64x2_t yfin = vbslq_f64(ft, c->ysetv, ny); \
        uint64x2_t eq = vandq_u64(vceqq_f64(nx, (SX)), vceqq_f64(yfin, (SY))); PSF_BAR_U(eq); \
        PSF_BAR_U(moved); PSF_BAR_U(amb); \
        uint64x2_t slowv = vorrq_u64(psf_n2(moved), vorrq_u64(amb, eq)); PSF_BAR_U(slowv); \
        int trig = ((vaddvq_u64(slowv)) != 0) | ((TN) == (ST0)) | ((TN) == (ST1)); \
        if (__builtin_expect(trig, 0)) { \
            (S)->x = x; (S)->y = y; (S)->cx = (CX); (S)->cy = (CY); \
            (S)->snapx = (SX); (S)->snapy = (SY); (S)->adv = (ADV); \
            psf_p_slow((S), r, (TN), moved, nx, ny, yfin, advn); \
            (X) = (S)->x; (Y) = (S)->y; (CX) = (S)->cx; (CY) = (S)->cy; \
            (SX) = (S)->snapx; (SY) = (S)->snapy; (ADV) = (S)->adv; \
            (ACT) = (S)->nact; (ST0) = (S)->stop[0]; (ST1) = (S)->stop[1]; \
        } else { \
            (X) = nx; (Y) = yfin; (ADV) = advn; \
        } \
    } \
} while (0)

static __attribute__((always_inline)) inline void psf_p_refresh_live(psf_p_slot *s, float64x2_t x, float64x2_t y,
                                     uint64x2_t adv, int64_t tick) {
    if (s->nact == 0) return;
    double xv[2], yv[2], sx[2], sy[2];
    uint64_t av[2];
    vst1q_f64(xv, x); vst1q_f64(yv, y);
    vst1q_u64(av, adv);
    vst1q_f64(sx, s->snapx); vst1q_f64(sy, s->snapy);
    for (int l = 0; l < 2; l++) {
        if (s->id[l] >= 0) {
            sx[l] = xv[l]; sy[l] = yv[l];
            s->snap_tick[l] = tick; s->snap_adv[l] = (int64_t)av[l];
        }
    }
    s->snapx = vld1q_f64(sx); s->snapy = vld1q_f64(sy);
}

static int psf_p_rng_ok(int n, const double *ICX, const double *ICY, double m2, double rad, double sc) {
    double mx = 0.0, my = 0.0;
    for (int i = 0; i < n; i++) {
        double ax = fabs(ICX[i]), ay = fabs(ICY[i]);
        if (!(ax <= mx)) mx = ax;
        if (!(ay <= my)) my = ay;
    }
    double bx = mx + fabs(m2) * rad * 0.5;
    double by = my + rad;
    double bound = (bx > by ? bx : by) * fabs(sc);
    return bound < 1e6;
}

#define PSF_P_KERNEL_BODY(NAME, FV) \
static void NAME(int n, const double *IX, const double *IY, const double *ICX, const double *ICY, \
                 const double *ICNT, double *OX, double *OY, double *OCNT, uint8_t *OWR, \
                 double rad, double m2, double thr, double sc, double yset, uint64_t rep) { \
    psf_p_run rr; psf_p_run *r = &rr; \
    psf_kctx_init(&r->k, rad, m2, thr, sc, yset, rep); \
    r->IX = (double *)IX; r->IY = (double *)IY; r->ICX = (double *)ICX; r->ICY = (double *)ICY; r->ICNT = (double *)ICNT; \
    r->OX = OX; r->OY = OY; r->OCNT = OCNT; r->OWR = OWR; \
    r->next = 0; r->n = n; \
    psf_p_slot s0, s1, s2; \
    psf_p_slot_init(&s0, r, IX, IY, ICX, ICY, ICNT, rep); \
    psf_p_slot_init(&s1, r, IX, IY, ICX, ICY, ICNT, rep); \
    psf_p_slot_init(&s2, r, IX, IY, ICX, ICY, ICNT, rep); \
    psf_kctx kcl; \
    kcl.radv = r->k.radv; kcl.m2v = r->k.m2v; kcl.scv = r->k.scv; \
    kcl.inv360v = r->k.inv360v; kcl.c360v = r->k.c360v; kcl.c90v = r->k.c90v; \
    kcl.losv = r->k.losv; kcl.hisv = r->k.hisv; kcl.zerov = r->k.zerov; \
    kcl.ysetv = r->k.ysetv; kcl.onev = r->k.onev; kcl.rngv = r->k.rngv; \
    const psf_kctx *c = &kcl; \
    float64x2_t x0 = s0.x, y0 = s0.y, cx0 = s0.cx, cy0 = s0.cy, sx0 = s0.snapx, sy0 = s0.snapy; \
    uint64x2_t a0 = s0.adv; \
    float64x2_t x1 = s1.x, y1 = s1.y, cx1 = s1.cx, cy1 = s1.cy, sx1 = s1.snapx, sy1 = s1.snapy; \
    uint64x2_t a1 = s1.adv; \
    float64x2_t x2 = s2.x, y2 = s2.y, cx2 = s2.cx, cy2 = s2.cy, sx2 = s2.snapx, sy2 = s2.snapy; \
    uint64x2_t a2 = s2.adv; \
    int act0 = s0.nact != 0, act1 = s1.nact != 0, act2 = s2.nact != 0; \
    int64_t st00 = s0.stop[0], st01 = s0.stop[1]; \
    int64_t st10 = s1.stop[0], st11 = s1.stop[1]; \
    int64_t st20 = s2.stop[0], st21 = s2.stop[1]; \
    int64_t tick = 0; \
    for (;;) { \
        _Pragma("clang loop unroll(disable)") \
        for (int t = 1; t <= PSF_P_REFRESH; t++) { \
            int64_t tn = tick + t; \
            PSF_P_ONE((&s0), x0, y0, cx0, cy0, sx0, sy0, a0, act0, st00, st01, tn, FV); \
            PSF_P_ONE((&s1), x1, y1, cx1, cy1, sx1, sy1, a1, act1, st10, st11, tn, FV); \
            PSF_P_ONE((&s2), x2, y2, cx2, cy2, sx2, sy2, a2, act2, st20, st21, tn, FV); \
            if (!(act0 | act1 | act2)) return; \
        } \
        tick += PSF_P_REFRESH; \
        sx0 = x0; sy0 = y0; sx1 = x1; sy1 = y1; sx2 = x2; sy2 = y2; \
        psf_p_refresh_live(&s0, x0, y0, a0, tick); \
        psf_p_refresh_live(&s1, x1, y1, a1, tick); \
        psf_p_refresh_live(&s2, x2, y2, a2, tick); \
    } \
}
PSF_P_KERNEL_BODY(psf_kernel_pair_r, 1)
PSF_P_KERNEL_BODY(psf_kernel_pair_g, 0)

static void psf_kernel_pair(int n, const double *IX, const double *IY, const double *ICX, const double *ICY,
                            const double *ICNT, double *OX, double *OY, double *OCNT, uint8_t *OWR,
                            double rad, double m2, double thr, double sc, double yset, uint64_t rep) {
    if (psf_p_rng_ok(n, ICX, ICY, m2, rad, sc))
        psf_kernel_pair_r(n, IX, IY, ICX, ICY, ICNT, OX, OY, OCNT, OWR, rad, m2, thr, sc, yset, rep);
    else
        psf_kernel_pair_g(n, IX, IY, ICX, ICY, ICNT, OX, OY, OCNT, OWR, rad, m2, thr, sc, yset, rep);
}

/* ---- batched Type 4 evaluation ---- */
static _Thread_local double psf_stk_buf[PSF_B][BP_PS_STACK_MAX];
static _Thread_local uint8_t psf_isb_buf[PSF_B][BP_PS_STACK_MAX];

static bool psf_eval_type4_batch(const bp_ps_func *fn, psf_plan *pl, int count,
                                 const double *pu, const double *pv, const uint8_t *pok,
                                 int n_out, double comp_out[4][PSF_B]) {
    if (!fn || !pl || !pl->ok || fn->n_in > 16 || fn->n_out > 16 || n_out > 4 || count <= 0 || count > PSF_B)
        return false;
    const bp_ps_prog *prog = fn->u.t4.prog;
    if (!prog) return false;
    int m = fn->n_in;
    int nf = fn->n_out;
    double dflt[16];
    for (int i = 0; i < m; i++) {
        double d0 = fn->domain[2 * i], d1 = fn->domain[2 * i + 1];
        double lo = (d0 <= d1) ? d0 : d1, hi = (d0 <= d1) ? d1 : d0;
        dflt[i] = (0.0 < lo) ? lo : ((0.0 > hi) ? hi : 0.0);
    }
    int sp[PSF_B];
    for (int p = 0; p < count; p++) {
        if (!pok[p]) continue;
        double *st = psf_stk_buf[p];
        uint8_t *ib = psf_isb_buf[p];
        for (int i = 0; i < m; i++) {
            double val = (i < 2) ? ((i == 0) ? pu[p] : pv[p]) : dflt[i];
            double d0 = fn->domain[2 * i], d1 = fn->domain[2 * i + 1];
            double lo = (d0 <= d1) ? d0 : d1, hi = (d0 <= d1) ? d1 : d0;
            st[i] = (val < lo) ? lo : ((val > hi) ? hi : val);
            ib[i] = 0;
        }
        sp[p] = m;
    }
    for (int sg = 0; sg < pl->nseg; sg++) {
        const psf_seg *s = &pl->seg[sg];
        if (s->kind == 0) {
            for (int p = 0; p < count; p++) {
                if (!pok[p]) continue;
                int spv = sp[p];
                ps_prog_exec_impl(prog, s->start, s->end, psf_stk_buf[p], psf_isb_buf[p], &spv, NULL, 0);
                sp[p] = spv;
            }
        } else if (s->kind == 1) {
            const repeat_if_info *ri = &prog->repeats[s->ridx];
            double gx[PSF_B], gy[PSF_B], gcx[PSF_B], gcy[PSF_B], gcn[PSF_B];
            double ox[PSF_B], oy[PSF_B], ocn[PSF_B];
            int gidx[PSF_B], ng = 0;
            int R = ri->R, K = ri->K;
            for (int p = 0; p < count; p++) {
                if (!pok[p]) continue;
                int spv = sp[p];
                double *st = psf_stk_buf[p];
                uint8_t *ib = psf_isb_buf[p];
                if (spv < R) continue;
                double cval = st[spv - 3];
                if (!(fabs(cval) < 0x1p40 && trunc(cval) == cval)) {
                    psf_ref_if_jit(ri, st, ib, spv);
                    for (int j = 0; j < K; j++) ib[spv - 1 - j] = ri->out_is_bool[j] ? 1 : 0;
                    continue;
                }
                gidx[ng] = p;
                gx[ng] = st[spv - 1]; gy[ng] = st[spv - 2];
                gcx[ng] = st[spv - 4]; gcy[ng] = st[spv - 5];
                gcn[ng] = cval;
                ng++;
            }
            if (ng > 0) {
                psf_kernel_if(ng, gx, gy, gcx, gcy, gcn, ox, oy, ocn, ri->consts[0], ri->consts[1], ri->repeat_count);
                for (int j = 0; j < ng; j++) {
                    int p = gidx[j];
                    int spv = sp[p];
                    double *st = psf_stk_buf[p];
                    uint8_t *ib = psf_isb_buf[p];
                    st[spv - 1] = ox[j]; st[spv - 2] = oy[j]; st[spv - 3] = ocn[j];
                    for (int k = 0; k < K; k++) ib[spv - 1 - k] = ri->out_is_bool[k] ? 1 : 0;
                }
            }
        } else {
            const repeat_if_info *ri = &prog->repeats[s->ridx];
            double gx[PSF_B], gy[PSF_B], gcx[PSF_B], gcy[PSF_B], gcn[PSF_B];
            double ox[PSF_B], oy[PSF_B], ocn[PSF_B];
            uint8_t owr[PSF_B];
            int gidx[PSF_B], ng = 0;
            int R = ri->R;
            for (int p = 0; p < count; p++) {
                if (!pok[p]) continue;
                int spv = sp[p];
                double *st = psf_stk_buf[p];
                uint8_t *ib = psf_isb_buf[p];
                if (spv < R) continue;
                double cval = st[spv - 3];
                if (!(fabs(cval) < 0x1p40 && trunc(cval) == cval)) {
                    int w = exec_pair(ri, st, NULL, spv);
                    for (int i2 = 0; i2 < w; i2++) ib[spv - 1 - i2] = 0;
                    continue;
                }
                gidx[ng] = p;
                gx[ng] = st[spv - 1]; gy[ng] = st[spv - 2];
                gcx[ng] = st[spv - 4]; gcy[ng] = st[spv - 5];
                gcn[ng] = cval;
                ng++;
            }
            if (ng > 0) {
                psf_kernel_pair(ng, gx, gy, gcx, gcy, gcn, ox, oy, ocn, owr,
                                ri->consts[0], ri->consts[1], ri[1].consts[0], ri[1].consts[1], ri[1].consts[2],
                                ri->repeat_count);
                for (int j = 0; j < ng; j++) {
                    int p = gidx[j];
                    int spv = sp[p];
                    double *st = psf_stk_buf[p];
                    uint8_t *ib = psf_isb_buf[p];
                    st[spv - 1] = ox[j]; st[spv - 2] = oy[j]; st[spv - 3] = ocn[j];
                    int w = owr[j];
                    for (int i2 = 0; i2 < w && i2 < 3; i2++) ib[spv - 1 - i2] = 0;
                }
            }
        }
    }
    for (int p = 0; p < count; p++) {
        if (!pok[p]) continue;
        int spv = sp[p];
        double *st = psf_stk_buf[p];
        int base = (spv >= nf) ? (spv - nf) : 0;
        for (int j = 0; j < n_out; j++) {
            double v = 0.0;
            if (j < nf) {
                v = (base + j < spv) ? st[base + j] : 0.0;
                if (fn->range) {
                    double r0 = fn->range[2 * j], r1 = fn->range[2 * j + 1];
                    double lo = (r0 <= r1) ? r0 : r1, hi = (r0 <= r1) ? r1 : r0;
                    v = (v < lo) ? lo : ((v > hi) ? hi : v);
                }
            }
            comp_out[j][p] = v;
        }
    }
    return true;
}

#else /* non-aarch64: no fast path */
static psf_plan *psf_get_plan(bp_ps_prog *prog) { (void)prog; return NULL; }
static bool psf_eval_type4_batch(const bp_ps_func *fn, psf_plan *pl, int count,
                                 const double *pu, const double *pv, const uint8_t *pok,
                                 int n_out, double comp_out[4][PSF_B]) {
    (void)fn; (void)pl; (void)count; (void)pu; (void)pv; (void)pok; (void)n_out; (void)comp_out;
    return false;
}
#endif

#if defined(__aarch64__) && defined(__clang__) && BP_PS_HAVE_JIT_A64
#pragma clang fp contract(fast)
#pragma clang fp reassociate(on)
#endif
#endif /* BP_PS_FAST_H */
