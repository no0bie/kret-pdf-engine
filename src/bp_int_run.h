/* SPDX-License-Identifier: AGPL-3.0-only */
/* Symbolically execute short numeric stack blocks. Fold equivalent stack
 * shuffles, but keep the bytecode intact for scalar and out-of-range calls. */
static void ps_int_run_compile(bp_ps_prog *p) {
    if (p->code_len < 128) return;
    enum { X=-1, Y=-2, IX=-3, IY=-4, SQUARE=-5, OFFSET=-6, SUM=-7 };
    int st[16]={X,Y}, sp=2, bias=-1, start=0, count=0, div=0, resume=0;
    int *values = NULL;
    for (int i=0; i<p->code_len && i-start<40; i++) {
        bc_insn c=p->code[i];
        if (sp>=16) break;
        if (c.kind==BC_PUSH_NUM) {
            if (!(c.u.num>=-16 && c.u.num<=65535) || trunc(c.u.num)!=c.u.num) break;
            st[sp++]=(int)c.u.num+16;
            continue;
        }
        if (c.kind!=BC_OP || sp<1) break;
        int a=st[sp-1], b=sp>=2?st[sp-2]:0;
        switch (c.u.op) {
        case PS_OP_CVI:
            if (a!=X && a!=Y) goto done;
            st[sp-1]=a==X?IX:IY; break;
        case PS_OP_DUP: st[sp++]=a; break;
        case PS_OP_INDEX:
            if (a<16 || a-16>=sp-1) goto done;
            st[sp-1]=st[sp-2-(a-16)]; break;
        case PS_OP_COPY: {
            /* n copy: the marker n+16 sits on top; duplicate the top n values. */
            if (a<16) goto done;
            int n=a-16;
            if (n>sp-2) goto done;
            sp--;
            if (sp+n>=16) goto done;
            for (int j=0;j<n;j++) st[sp+j]=st[sp-n+j];
            sp+=n; break;
        }
        case PS_OP_EXCH:
            if (sp<2) goto done;
            st[sp-1]=b; st[sp-2]=a; break;
        case PS_OP_ROLL: {
            int n=b-16;
            if (a<0 || n<1 || n>sp-2) goto done;
            int shift=((a-16)%n+n)%n, tmp[16]; sp-=2;
            for(int j=0;j<n;j++) tmp[(j+shift)%n]=st[sp-n+j];
            memcpy(st+sp-n,tmp,(size_t)n*sizeof(int)); break;
        }
        case PS_OP_MUL:
            if (a!=IY || b!=IY) goto done;
            st[--sp-1]=SQUARE; break;
        case PS_OP_ADD:
            if ((b==SQUARE && a>=16) || (a==SQUARE && b>=16)) {
                if (bias>=0) goto done;
                bias=(a==SQUARE?b:a)-16;
                st[--sp-1]=OFFSET;
            } else if ((a==IX && b==OFFSET) || (a==OFFSET && b==IX)) st[--sp-1]=SUM;
            else goto done;
            break;
        case PS_OP_MOD:
            if (sp!=3 || st[0]!=IY || b!=SUM || a<18 || a>32768+16 || (div && div!=a-16)) goto done;
            if (!values) {
                values=malloc((size_t)p->code_len*sizeof(int));
                if (!values) return;
            }
            div=a-16; values[count++]=bias; resume=start=i+1;
            bias=-1; sp=2; st[0]=IX; st[1]=IY; break;
        default: goto done;
        }
    }
done:
    if (count<16) { free(values); return; }
    int *smaller=realloc(values,(size_t)count*sizeof(int));
    p->bias=smaller?smaller:values; p->steps=count; p->divisor=div; p->resume=resume;
    int bmin=p->bias[0], bmax=p->bias[0];
    for (int i=1;i<count;i++) { if(p->bias[i]<bmin) bmin=p->bias[i]; if(p->bias[i]>bmax) bmax=p->bias[i]; }
    p->steps_bmin=bmin; p->steps_bmax=bmax;
}
