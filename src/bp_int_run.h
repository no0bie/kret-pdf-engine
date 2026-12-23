/* SPDX-License-Identifier: AGPL-3.0-only */
/* Symbolically execute short numeric stack blocks. Fold equivalent stack
 * shuffles, but keep the bytecode intact for scalar and out-of-range calls. */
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
