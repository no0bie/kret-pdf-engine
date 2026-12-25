/* SPDX-License-Identifier: AGPL-3.0-only */
/* Symbolically execute short numeric stack blocks. Fold equivalent stack
 * shuffles, but keep the bytecode intact for scalar and out-of-range calls. */
/* Direct byte-level parser for long integer-recurrence Type 4 streams (e.g.
 * enigma: 4.5 MB / 100,000 steps). Runs the exact same symbolic stack machine
 * directly over raw tokens, skipping 1.2M AST nodes and 1.2M bytecode insns.
 * Returns true if >= 1000 steps were parsed cleanly, setting *epilogue_off to
 * the byte offset right after the last matched step. */
static bool ps_int_run_parse_bytes(const uint8_t *src, size_t len, bp_ps_prog *p, size_t *epilogue_off) {
    if (!src || len < 4096u) return false;
    size_t pos = 0;
    /* Skip leading whitespace/comments and opening '{' */
    while (pos < len) {
        uint8_t c = src[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0) { pos++; continue; }
        if (c == '%') { while (pos < len && src[pos] != '\n' && src[pos] != '\r') pos++; continue; }
        break;
    }
    if (pos >= len || src[pos] != '{') return false;
    pos++;

    enum { X=-1, Y=-2, IX=-3, IY=-4, SQUARE=-5, OFFSET=-6, SUM=-7, LINEAR=-8, XOR_SUM=-9 };
    int st[16]={X,Y}, sp=2, bias=-1, count=0, cap=0, div=0, div2=0, p2_start=-1;
    int ac[16]={0}, bc[16]={0};
    int *values = NULL, *coefs = NULL;
    uint8_t *xors = NULL;
    size_t resume_pos = pos;
    int toks_since_step = 0;

    while (pos < len && toks_since_step < 40) {
        uint8_t c = src[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0) { pos++; continue; }
        if (c == '%') { while (pos < len && src[pos] != '\n' && src[pos] != '\r') pos++; continue; }
        if (c == '{' || c == '}') break;
        if (sp >= 16) break;

        /* Fast integer token */
        if ((c >= '0' && c <= '9') ||
            ((c == '-' || c == '+') && pos + 1 < len && src[pos + 1] >= '0' && src[pos + 1] <= '9')) {
            size_t t0 = pos;
            bool neg = false;
            if (c == '-') { neg = true; pos++; }
            else if (c == '+') { pos++; }
            int64_t v = 0;
            while (pos < len && src[pos] >= '0' && src[pos] <= '9') {
                v = v * 10 + (src[pos] - '0');
                pos++;
                if (v > 100000) break;
            }
            if (pos < len) {
                uint8_t nc = src[pos];
                if (nc != ' ' && nc != '\t' && nc != '\r' && nc != '\n' && nc != '\f' && nc != 0 && nc != '}' && nc != '%' && nc != '{') {
                    pos = t0;
                    break; /* float or non-integer token */
                }
            }
            if (neg) v = -v;
            if (v < -16 || v > 65535) break;
            st[sp] = (int)v + 16; ac[sp] = 0; bc[sp] = 0; sp++;
            toks_since_step++;
            continue;
        }

        /* Operator token */
        size_t t0 = pos;
        while (pos < len) {
            uint8_t nc = src[pos];
            if (nc == ' ' || nc == '\t' || nc == '\r' || nc == '\n' || nc == '\f' || nc == 0 || nc == '}' || nc == '{' || nc == '%') break;
            pos++;
        }
        size_t tlen = pos - t0;
        const uint8_t *tok = src + t0;
        if (sp < 1) break;
        int a = st[sp - 1], b = sp >= 2 ? st[sp - 2] : 0;
        toks_since_step++;

        if (tlen == 3 && tok[0] == 'd' && tok[1] == 'u' && tok[2] == 'p') {
            st[sp] = a; ac[sp] = ac[sp - 1]; bc[sp] = bc[sp - 1]; sp++;
        } else if (tlen == 3 && tok[0] == 'm' && tok[1] == 'u' && tok[2] == 'l') {
            if (a == IY && b == IY) {
                sp--; st[sp - 1] = SQUARE; ac[sp - 1] = 0; bc[sp - 1] = 0;
            } else if ((a == IY && b >= 16) || (b == IY && a >= 16)) {
                int k = (a == IY ? b : a) - 16;
                sp--; st[sp - 1] = LINEAR; ac[sp - 1] = k; bc[sp - 1] = 0;
            } else goto done;
        } else if (tlen == 3 && tok[0] == 'a' && tok[1] == 'd' && tok[2] == 'd') {
            if ((b == SQUARE && a >= 16) || (a == SQUARE && b >= 16)) {
                if (bias >= 0) goto done;
                bias = (a == SQUARE ? b : a) - 16;
                sp--; st[sp - 1] = OFFSET; ac[sp - 1] = -1; bc[sp - 1] = bias;
            } else if ((b == LINEAR && a >= 16) || (a == LINEAR && b >= 16)) {
                if (bias >= 0) goto done;
                int k = ac[a == LINEAR ? sp - 1 : sp - 2];
                bias = (a == LINEAR ? b : a) - 16;
                sp--; st[sp - 1] = OFFSET; ac[sp - 1] = k; bc[sp - 1] = bias;
            } else if ((a == IX && b == OFFSET) || (a == OFFSET && b == IX)) {
                int sidx = (a == OFFSET) ? sp - 1 : sp - 2;
                int k = ac[sidx], c2 = bc[sidx];
                sp--; st[sp - 1] = SUM; ac[sp - 1] = k; bc[sp - 1] = c2;
            } else goto done;
        } else if (tlen == 3 && tok[0] == 'x' && tok[1] == 'o' && tok[2] == 'r') {
            if ((a == IX && b == OFFSET) || (a == OFFSET && b == IX)) {
                int sidx = (a == OFFSET) ? sp - 1 : sp - 2;
                int k = ac[sidx], c2 = bc[sidx];
                sp--; st[sp - 1] = XOR_SUM; ac[sp - 1] = k; bc[sp - 1] = c2;
            } else goto done;
        } else if (tlen == 3 && ((tok[0] == 'm' && tok[1] == 'o' && tok[2] == 'd') ||
                                 (tok[0] == 'a' && tok[1] == 'n' && tok[2] == 'd'))) {
            if (sp != 3 || st[0] != IY || (b != SUM && b != XOR_SUM)) goto done;
            int dd;
            if (tok[0] == 'm') {
                if (a < 18 || a > 32768 + 16) goto done;
                dd = a - 16;
            } else {
                int m = a - 16;
                if (m < 1 || m >= 32768 || ((m + 1) & m) != 0) goto done;
                dd = m + 1;
            }
            if (div == 0) div = dd;
            else if (p2_start < 0) { if (dd != div) { div2 = dd; p2_start = count; } }
            else if (dd != div2) goto done;
            int k = ac[1], c2 = bc[1];
            if ((k != -1 && (k < 0 || k >= dd)) || c2 < 0 || c2 >= dd) goto done;
            if (count >= cap) {
                int new_cap = cap ? (cap * 2) : (int)(len / 40u + 1024u);
                if (new_cap < count + 1) new_cap = count + 1024;
                int *nv = (int *)realloc(values, (size_t)new_cap * sizeof(int));
                if (!nv) { free(values); free(coefs); free(xors); return false; }
                values = nv;
                int *nc = (int *)realloc(coefs, (size_t)new_cap * sizeof(int));
                if (!nc) { free(values); free(coefs); free(xors); return false; }
                coefs = nc;
                uint8_t *nx = (uint8_t *)realloc(xors, (size_t)new_cap * sizeof(uint8_t));
                if (!nx) { free(values); free(coefs); free(xors); return false; }
                xors = nx;
                cap = new_cap;
            }
            values[count] = c2; coefs[count] = k; xors[count] = (b == XOR_SUM) ? 1u : 0u;
            count++; resume_pos = pos; toks_since_step = 0;
            bias = -1; sp = 2; st[0] = IX; st[1] = IY;
            ac[0] = ac[1] = bc[0] = bc[1] = 0;
        } else if (tlen == 4 && tok[0] == 'r' && tok[1] == 'o' && tok[2] == 'l' && tok[3] == 'l') {
            int n = b - 16;
            if (a < 0 || n < 1 || n > sp - 2) goto done;
            int shift = ((a - 16) % n + n) % n, tmp[16], ta[16], tb[16];
            sp -= 2;
            for (int j = 0; j < n; j++) {
                int dst = (j + shift) % n;
                tmp[dst] = st[sp - n + j]; ta[dst] = ac[sp - n + j]; tb[dst] = bc[sp - n + j];
            }
            for (int j = 0; j < n; j++) {
                st[sp - n + j] = tmp[j]; ac[sp - n + j] = ta[j]; bc[sp - n + j] = tb[j];
            }
        } else if (tlen == 4 && tok[0] == 'e' && tok[1] == 'x' && tok[2] == 'c' && tok[3] == 'h') {
            if (sp < 2) goto done;
            st[sp - 1] = b; st[sp - 2] = a;
            int t = ac[sp - 1]; ac[sp - 1] = ac[sp - 2]; ac[sp - 2] = t;
            t = bc[sp - 1]; bc[sp - 1] = bc[sp - 2]; bc[sp - 2] = t;
        } else if (tlen == 4 && tok[0] == 'c' && tok[1] == 'o' && tok[2] == 'p' && tok[3] == 'y') {
            if (a < 16) goto done;
            int n = a - 16;
            if (n > sp - 2) goto done;
            sp--;
            if (sp + n >= 16) goto done;
            for (int j = 0; j < n; j++) {
                st[sp + j] = st[sp - n + j]; ac[sp + j] = ac[sp - n + j]; bc[sp + j] = bc[sp - n + j];
            }
            sp += n;
        } else if (tlen == 3 && tok[0] == 'c' && tok[1] == 'v' && tok[2] == 'i') {
            if (a != X && a != Y) goto done;
            st[sp - 1] = (a == X) ? IX : IY; ac[sp - 1] = 0; bc[sp - 1] = 0;
        } else if (tlen == 5 && memcmp(tok, "index", 5) == 0) {
            if (a < 16 || a - 16 >= sp - 1) goto done;
            int sidx = sp - 2 - (a - 16);
            st[sp - 1] = st[sidx]; ac[sp - 1] = ac[sidx]; bc[sp - 1] = bc[sidx];
        } else {
            goto done;
        }
    }
done:
    if (count < 1000) { free(values); free(coefs); free(xors); return false; }
    int *sv = (int *)realloc(values, (size_t)count * sizeof(int)); if (sv) values = sv;
    int *sc = (int *)realloc(coefs, (size_t)count * sizeof(int)); if (sc) coefs = sc;
    uint8_t *sx = (uint8_t *)realloc(xors, (size_t)count * sizeof(uint8_t)); if (sx) xors = sx;
    p->bias = values; p->coef = coefs; p->step_xor = xors;
    p->steps = count; p->divisor = div;
    p->divisor2 = (p2_start >= 0) ? div2 : div;
    p->phase2_start = (p2_start >= 0) ? p2_start : count;
    p->resume = 0;
    int bmin = values[0], bmax = values[0], lin = 0, hxor = 0;
    for (int i = 1; i < count; i++) { if (values[i] < bmin) bmin = values[i]; if (values[i] > bmax) bmax = values[i]; }
    for (int i = 0; i < count; i++) { if (coefs[i] >= 0) lin = 1; if (xors[i]) hxor = 1; }
    p->steps_bmin = bmin; p->steps_bmax = bmax; p->has_linear = lin; p->has_xor = hxor;
    if (!lin && !hxor && p2_start < 0 && div >= 2 && div <= 8100) {
        float *bf = (float *)malloc((size_t)count * sizeof(float));
        if (bf) {
            int half_d = div >> 1;
            for (int i = 0; i < count; i++) {
                int bv = values[i];
                if (bv > half_d) bv -= div;
                bf[i] = (float)bv;
            }
            p->bias_f = bf;
        }
    }
    *epilogue_off = resume_pos;
    return true;
}

static void ps_int_run_compile(bp_ps_prog *p) {
    if (p->code_len < 128) return;
    enum { X=-1, Y=-2, IX=-3, IY=-4, SQUARE=-5, OFFSET=-6, SUM=-7, LINEAR=-8, XOR_SUM=-9 };
    int st[16]={X,Y}, sp=2, bias=-1, start=0, count=0, cap=0, div=0, div2=0, p2_start=-1, resume=0;
    /* ac/bc carry the multiplier and bias attached to OFFSET and SUM values:
     * ac = -1 means the product is b*b (quadratic), ac >= 0 is the constant
     * multiplier of a linear step a + ac*b + bc (or a ^ (ac*b + bc)). */
    int ac[16]={0}, bc[16]={0};
    int *values = NULL, *coefs = NULL;
    uint8_t *xors = NULL;
    for (int i=0; i<p->code_len && i-start<40; i++) {
        bc_insn c=p->code[i];
        if (sp>=16) break;
        if (c.kind==BC_PUSH_NUM) {
            if (!(c.u.num>=-16 && c.u.num<=65535) || trunc(c.u.num)!=c.u.num) break;
            st[sp]=(int)c.u.num+16; ac[sp]=0; bc[sp]=0; sp++;
            continue;
        }
        if (c.kind!=BC_OP || sp<1) break;
        int a=st[sp-1], b=sp>=2?st[sp-2]:0;
        switch (c.u.op) {
        case PS_OP_CVI:
            if (a!=X && a!=Y) goto done;
            st[sp-1]=a==X?IX:IY; ac[sp-1]=0; bc[sp-1]=0; break;
        case PS_OP_DUP:
            st[sp]=a; ac[sp]=ac[sp-1]; bc[sp]=bc[sp-1]; sp++; break;
        case PS_OP_INDEX: {
            if (a<16 || a-16>=sp-1) goto done;
            int src=sp-2-(a-16);
            st[sp-1]=st[src]; ac[sp-1]=ac[src]; bc[sp-1]=bc[src]; break;
        }
        case PS_OP_COPY: {
            if (a<16) goto done;
            int n=a-16;
            if (n>sp-2) goto done;
            sp--;
            if (sp+n>=16) goto done;
            for(int j=0;j<n;j++) {
                st[sp+j]=st[sp-n+j]; ac[sp+j]=ac[sp-n+j]; bc[sp+j]=bc[sp-n+j];
            }
            sp+=n; break;
        }
        case PS_OP_EXCH: {
            if (sp<2) goto done;
            st[sp-1]=b; st[sp-2]=a;
            int t=ac[sp-1]; ac[sp-1]=ac[sp-2]; ac[sp-2]=t;
            t=bc[sp-1]; bc[sp-1]=bc[sp-2]; bc[sp-2]=t;
            break;
        }
        case PS_OP_ROLL: {
            int n=b-16;
            if (a<0 || n<1 || n>sp-2) goto done;
            int shift=((a-16)%n+n)%n, tmp[16], ta[16], tb[16];
            sp-=2;
            for(int j=0;j<n;j++) {
                int dst=(j+shift)%n;
                tmp[dst]=st[sp-n+j]; ta[dst]=ac[sp-n+j]; tb[dst]=bc[sp-n+j];
            }
            for(int j=0;j<n;j++) {
                st[sp-n+j]=tmp[j]; ac[sp-n+j]=ta[j]; bc[sp-n+j]=tb[j];
            }
            break;
        }
        case PS_OP_MUL:
            if (a==IY && b==IY) {
                sp--; st[sp-1]=SQUARE; ac[sp-1]=0; bc[sp-1]=0;
            } else if ((a==IY && b>=16) || (b==IY && a>=16)) {
                int k=(a==IY?b:a)-16;
                sp--; st[sp-1]=LINEAR; ac[sp-1]=k; bc[sp-1]=0;
            } else goto done;
            break;
        case PS_OP_ADD:
            if ((b==SQUARE && a>=16) || (a==SQUARE && b>=16)) {
                if (bias>=0) goto done;
                bias=(a==SQUARE?b:a)-16;
                sp--; st[sp-1]=OFFSET; ac[sp-1]=-1; bc[sp-1]=bias;
            } else if ((b==LINEAR && a>=16) || (a==LINEAR && b>=16)) {
                if (bias>=0) goto done;
                int k=ac[a==LINEAR?sp-1:sp-2];
                bias=(a==LINEAR?b:a)-16;
                sp--; st[sp-1]=OFFSET; ac[sp-1]=k; bc[sp-1]=bias;
            } else if ((a==IX && b==OFFSET) || (a==OFFSET && b==IX)) {
                int src=(a==OFFSET)?sp-1:sp-2;
                int k=ac[src], c2=bc[src];
                sp--; st[sp-1]=SUM; ac[sp-1]=k; bc[sp-1]=c2;
            } else goto done;
            break;
        case PS_OP_XOR:
            if ((a==IX && b==OFFSET) || (a==OFFSET && b==IX)) {
                int src=(a==OFFSET)?sp-1:sp-2;
                int k=ac[src], c2=bc[src];
                sp--; st[sp-1]=XOR_SUM; ac[sp-1]=k; bc[sp-1]=c2;
            } else goto done;
            break;
        case PS_OP_AND:
        case PS_OP_MOD: {
            if (sp!=3 || st[0]!=IY || (b!=SUM && b!=XOR_SUM)) goto done;
            int dd;
            if (c.u.op == PS_OP_MOD) {
                if (a<18 || a>32768+16) goto done;
                dd = a - 16;
            } else {
                int m = a - 16;
                if (m < 1 || m >= 32768 || ((m + 1) & m) != 0) goto done;
                dd = m + 1;
            }
            if (div == 0) {
                div = dd;
            } else if (p2_start < 0) {
                if (dd != div) { div2 = dd; p2_start = count; }
            } else {
                if (dd != div2) goto done;
            }
            int k=ac[1], c2=bc[1];
            if ((k!=-1 && (k<0 || k>=dd)) || c2<0 || c2>=dd) goto done;
            if (count >= cap) {
                int new_cap = cap ? (cap * 2) : (p->code_len / 6 + 64);
                if (new_cap < count + 1) new_cap = count + 64;
                int *nv = (int *)realloc(values, (size_t)new_cap * sizeof(int));
                if (!nv) { free(values); free(coefs); free(xors); return; }
                values = nv;
                int *nc = (int *)realloc(coefs, (size_t)new_cap * sizeof(int));
                if (!nc) { free(values); free(coefs); free(xors); return; }
                coefs = nc;
                uint8_t *nx = (uint8_t *)realloc(xors, (size_t)new_cap * sizeof(uint8_t));
                if (!nx) { free(values); free(coefs); free(xors); return; }
                xors = nx;
                cap = new_cap;
            }
            values[count]=c2; coefs[count]=k; xors[count]=(b==XOR_SUM)?1u:0u;
            count++; resume=start=i+1;
            bias=-1; sp=2; st[0]=IX; st[1]=IY;
            ac[0]=ac[1]=bc[0]=bc[1]=0; break;
        }
        default: goto done;
        }
    }
done:
    if (count<16) { free(values); free(coefs); free(xors); return; }
    int *sv=realloc(values,(size_t)count*sizeof(int));
    if (sv) values=sv;
    int *sc=realloc(coefs,(size_t)count*sizeof(int));
    if (sc) coefs=sc;
    uint8_t *sx=realloc(xors,(size_t)count*sizeof(uint8_t));
    if (sx) xors=sx;
    p->bias=values; p->coef=coefs; p->step_xor=xors;
    p->steps=count; p->divisor=div;
    p->divisor2=(p2_start>=0)?div2:div;
    p->phase2_start=(p2_start>=0)?p2_start:count;
    p->resume=resume;
    int bmin=values[0], bmax=values[0], lin=0, hxor=0;
    for (int i=1;i<count;i++) { if(values[i]<bmin) bmin=values[i]; if(values[i]>bmax) bmax=values[i]; }
    for (int i=0;i<count;i++) { if (coefs[i]>=0) lin=1; if (xors[i]) hxor=1; }
    p->steps_bmin=bmin; p->steps_bmax=bmax; p->has_linear=lin; p->has_xor=hxor;
    if (!lin && !hxor && p2_start < 0 && div >= 2 && div <= 8100) {
        float *bf = (float *)malloc((size_t)count * sizeof(float));
        if (bf) {
            int half_d = div >> 1;
            for (int i = 0; i < count; i++) {
                int bv = values[i];
                if (bv > half_d) bv -= div;
                bf[i] = (float)bv;
            }
            p->bias_f = bf;
        }
    }
}
