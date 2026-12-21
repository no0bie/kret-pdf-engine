/* SPDX-License-Identifier: AGPL-3.0-only */
/* Independent pixels hide the latency of dependent modular arithmetic.
 * All operands and intermediates fit nonnegative signed 31-bit arithmetic. */
static int ps_int_shade_row(const sh_type1_ctx *ctx, int y, bool opaque, int nc) {
    const bp_ps_func *fn=ctx->funcs[0]; const bp_ps_prog *p=fn->u.t4.prog;
    if (fn->n_in!=2 || fn->n_out!=nc || nc>4) return 0;
    int x=0, d=p->divisor, w=ctx->surf->w;
    /* Lazy reduction keeps residues in [0,2d): valid while every bias is a
     * canonical residue and both the first-round and steady-state seeds stay
     * below 2^31 (initial coordinates below 32768, steady residues below 2d). */
    bool lazy = (d>=2 && p->steps_bmin>=0 && p->steps_bmax<d &&
                 (int64_t)4*(int64_t)d*(int64_t)d + 2*(int64_t)d + p->steps_bmax + 32768 < 0x7fffffffLL &&
                 32767LL + 32767LL*32767LL + (int64_t)d < 0x7fffffffLL);
    int G = lazy ? 40 : 32;
    while (x<w) {
        /* Final block may hold 1..3 pixels; unused lanes are zero padded. */
        int a[64], b[64], n=w-x<G?w-x:G;
        for (int j=0;j<n;j+=4) {
            double u,v; bp_mat_apply(ctx->inv,x+j+0.5,y+0.5,&u,&v);
            for (int k=0;k<4;k++) {
                if (j+k>=n) break;
                double r=u+k*ctx->inv.a, s=v+k*ctx->inv.b;
                if (!(r>=ctx->dom[0] && r<=ctx->dom[1] && s>=ctx->dom[2] && s<=ctx->dom[3] &&
                      r>=fn->domain[0] && r<=fn->domain[1] && s>=fn->domain[2] && s<=fn->domain[3] &&
                      r>=0 && r<32768 && s>=0 && s<32768)) return x;
                a[j+k]=(int)r; b[j+k]=(int)s;
            }
        }
#if defined(__aarch64__)
        {
            for(int j=n;j<G;j++) a[j]=b[j]=0;
            if (lazy) {
                /* Two rounds per iteration: the roles of the pair swap, so the
                 * unrolled body needs no register permutation. The quotient is
                 * the floor reciprocal estimate, which underestimates by at
                 * most one and leaves a residue in [0,2d). */
                int32x4_t ax[10], by[10];
                for(int j=0;j<10;j++){ax[j]=vld1q_s32(a+j*4);by[j]=vld1q_s32(b+j*4);}
                int32x4_t inv=vdupq_n_s32((int)(2147483648u/(unsigned)d));
                int32x4_t mod=vdupq_n_s32(d);
                __asm__ volatile("" : "+w"(inv), "+w"(mod));
                const int *bias=p->bias;
                int i=0;
                for(; i+1<p->steps; i+=2) {
                    int32x4_t c1=vld1q_dup_s32(bias+i), c2=vld1q_dup_s32(bias+i+1);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                    for(int j=0;j<10;j++) {
                        int32x4_t t=vmlaq_s32(vaddq_s32(ax[j],c1),by[j],by[j]);
                        int32x4_t q=vqdmulhq_s32(t,inv);
                        int32x4_t n1=vmlsq_s32(t,q,mod);
                        t=vmlaq_s32(vaddq_s32(by[j],c2),n1,n1);
                        q=vqdmulhq_s32(t,inv);
                        by[j]=vmlsq_s32(t,q,mod);
                        ax[j]=n1;
                    }
                }
                for(int j=0;j<10;j++){vst1q_s32(a+j*4,ax[j]);vst1q_s32(b+j*4,by[j]);}
                for(int j=0;j<n;j++){ if(a[j]>=d) a[j]-=d; if(b[j]>=d) b[j]-=d; }
                if (i<p->steps) {
                    int c=p->bias[i];
                    for(int j=0;j<n;j++) {
                        int64_t t=(int64_t)a[j]+(int64_t)b[j]*b[j]+c;
                        a[j]=b[j]; b[j]=(int)(t%d);
                    }
                }
            } else {
                int32x4_t ax[8], by[8];
                for(int j=0;j<8;j++){ax[j]=vld1q_s32(a+j*4);by[j]=vld1q_s32(b+j*4);}
                int32x4_t inv=vdupq_n_s32((int)(2147483648u/(unsigned)d));
                int32x4_t mod=vdupq_n_s32(d);
                for(int i=0;i<p->steps;i++) {
                    int32x4_t c=vdupq_n_s32(p->bias[i]);
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                    for(int j=0;j<8;j++) {
                        int32x4_t t=vmlaq_s32(vaddq_s32(ax[j],c),by[j],by[j]);
                        /* Floor reciprocal underestimates by at most one. */
                        int32x4_t rem=vmlsq_s32(t,vqdmulhq_s32(t,inv),mod);
                        ax[j]=by[j];
                        by[j]=vreinterpretq_s32_u32(vminq_u32(vreinterpretq_u32_s32(rem),vreinterpretq_u32_s32(vsubq_s32(rem,mod))));
                    }
                }
                for(int j=0;j<8;j++){vst1q_s32(a+j*4,ax[j]);vst1q_s32(b+j*4,by[j]);}
            }
        }
#else
        (void)lazy;
        for(int i=0;i<p->steps;i++) for(int j=0;j<n;j++) {
            int t=(a[j]+b[j]*b[j]+p->bias[i])%d; a[j]=b[j]; b[j]=t;
        }
#endif
        for(int j=0;j<n;j++) {
            double stack[BP_PS_STACK_MAX], comp[4]={0}; uint8_t types[BP_PS_STACK_MAX];
            stack[0]=a[j]; stack[1]=b[j]; types[0]=types[1]=0;
            ps_prog_exec_from(p,p->resume,stack,types,2,comp,nc);
            if(fn->range) for(int k=0;k<nc;k++) {
                double l=fn->range[k*2], h=fn->range[k*2+1];
                comp[k]=bp_clampd(comp[k],fmin(l,h),fmax(l,h));
            }
            float r,g,bl; sh_comp_to_rgb(ctx->cs_kind,comp,nc,&r,&g,&bl);
            sh_write_pixel(ctx->surf,y*w+x+j,r,g,bl,255,opaque,ctx->alpha,ctx->bm);
        }
        x+=n;
    }
    return x;
}
