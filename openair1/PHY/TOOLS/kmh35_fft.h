/* SPDX-License-Identifier: LicenseRef-CSSL-1.0
 * RVV 1.0, unitary C16 transforms used by the 24-PRB cell.
 * Radix-4 Stockham autosort, optional final radix 2. No per-thread plan or heap.
 * The inverse uses conj(FFT(conj(x))) and the same twiddles. */
#pragma once
#include <riscv_vector.h>
#include <stdint.h>
#include <stddef.h>

typedef struct { float re[512], im[512]; } kmh35_plane;
static struct { float r[3][256], i[3][256]; } kmh35_rot __attribute__((aligned(64)));

__attribute__((constructor)) static void kmh35_init_rot(void)
{
  /* exp(-2*pi*i/512). The q=256 stage needs only the first power. */
  const double cr = 0.9999247018391445409, ci = -0.012271538285719926;
  double x[512], y[512], r=1.0, i=0.0;
  for(int k=0; k<512; ++k) {
    x[k]=r; y[k]=i;
    double t=r*cr-i*ci; i=i*cr+r*ci; r=t;
  }
  for(int q=4; q<=64; q*=4)
    for(int b=1;b<=3;++b)
      for(int k=0;k<q;++k) {
        int w=k*b*(128/q);
        kmh35_rot.r[b-1][q+k]=x[w]; kmh35_rot.i[b-1][q+k]=y[w];
      }
  /* Use the two free planes for the last, 512-point radix-2 rotation. */
  for(int k=0;k<128;++k) {
    kmh35_rot.r[0][128+k]=x[k]; kmh35_rot.i[0][128+k]=y[k];
    kmh35_rot.r[1][128+k]=x[k+128]; kmh35_rot.i[1][128+k]=y[k+128];
  }
}

typedef vfloat32m2_t kmh35_vec;
#define K35_ADD __riscv_vfadd_vv_f32m2
#define K35_SUB __riscv_vfsub_vv_f32m2
#define K35_MUL __riscv_vfmul_vv_f32m2
#define K35_LD(p) __riscv_vle32_v_f32m2((p),vl)
#define K35_ST(p,v) __riscv_vse32_v_f32m2((p),(v),vl)
#define K35_ROT(R,I,B,K) do {                                             \
  kmh35_vec c=K35_LD(kmh35_rot.r[B]+(K)),s=K35_LD(kmh35_rot.i[B]+(K));    \
  kmh35_vec kmh_tmp=__riscv_vfnmsac_vv_f32m2(K35_MUL(R,c,vl),I,s,vl);          \
  I=__riscv_vfmacc_vv_f32m2(K35_MUL(I,c,vl),R,s,vl); R=kmh_tmp;                \
} while(0)

static inline void kmh35_zip4(float *out, kmh35_vec a,kmh35_vec b,kmh35_vec c,kmh35_vec d,size_t vl)
{
  vfloat32m2x4_t t={};
  t=__riscv_vset_v_f32m2_f32m2x4(t,0,a);
  t=__riscv_vset_v_f32m2_f32m2x4(t,1,b);
  t=__riscv_vset_v_f32m2_f32m2x4(t,2,c);
  t=__riscv_vset_v_f32m2_f32m2x4(t,3,d);
  __riscv_vsseg4e32_v_f32m2x4(out,t,vl);
}
static inline void kmh35_emit(int16_t *out, kmh35_vec a,kmh35_vec b,float scale,int inv,size_t vl)
{
  vint16m1x2_t t={};
  t=__riscv_vset_v_i16m1_i16m1x2(t,0,__riscv_vfncvt_x_f_w_i16m1(__riscv_vfmul_vf_f32m2(a,scale,vl),vl));
  t=__riscv_vset_v_i16m1_i16m1x2(t,1,__riscv_vfncvt_x_f_w_i16m1(__riscv_vfmul_vf_f32m2(b,inv?-scale:scale,vl),vl));
  __riscv_vsseg2e16_v_i16m1x2(out,t,vl);
}
static void kmh35_fft(const int16_t *src, int16_t *dst, int n, int inv)
{
  kmh35_plane temp[2] __attribute__((aligned(64)));
  kmh35_plane *a=&temp[0], *b=&temp[1];
  for(int k=0;k<n;) {
    size_t vl=__riscv_vsetvl_e32m2(n-k);
    vint16m1x2_t z=__riscv_vlseg2e16_v_i16m1x2(src+2*k,vl);
    kmh35_vec re=__riscv_vfwcvt_f_x_v_f32m2(__riscv_vget_v_i16m1x2_i16m1(z,0),vl);
    kmh35_vec im=__riscv_vfwcvt_f_x_v_f32m2(__riscv_vget_v_i16m1x2_i16m1(z,1),vl);
    K35_ST(a->re+k,re); K35_ST(a->im+k,inv?__riscv_vfneg_v_f32m2(im,vl):im);
    k+=vl;
  }
  const int h=n/4;
  for(int q=1;q<=64;q*=4) {
    for(int j=0;j<h;) {
      int k=j&(q-1);
      size_t vl=__riscv_vsetvl_e32m2(q==1?h-j:q-k);
      kmh35_vec ar=K35_LD(a->re+j),ai=K35_LD(a->im+j);
      kmh35_vec cr=K35_LD(a->re+j+2*h),ci=K35_LD(a->im+j+2*h);
      if(q!=1) K35_ROT(cr,ci,1,q+k);
      kmh35_vec x=K35_ADD(ar,cr,vl),y=K35_ADD(ai,ci,vl);
      kmh35_vec u=K35_SUB(ar,cr,vl),v=K35_SUB(ai,ci,vl);
      kmh35_vec br=K35_LD(a->re+j+h),bi=K35_LD(a->im+j+h);
      if(q!=1) K35_ROT(br,bi,0,q+k);
      kmh35_vec dr=K35_LD(a->re+j+3*h),di=K35_LD(a->im+j+3*h);
      if(q!=1) K35_ROT(dr,di,2,q+k);
      kmh35_vec m=K35_ADD(br,dr,vl),o=K35_ADD(bi,di,vl);
      kmh35_vec g=K35_SUB(br,dr,vl),l=K35_SUB(bi,di,vl);
      if(q==1) {
        kmh35_zip4(b->re+4*j,K35_ADD(x,m,vl),K35_ADD(u,l,vl),K35_SUB(x,m,vl),K35_SUB(u,l,vl),vl);
        kmh35_zip4(b->im+4*j,K35_ADD(y,o,vl),K35_SUB(v,g,vl),K35_SUB(y,o,vl),K35_ADD(v,g,vl),vl);
      } else {
        int p=4*j-3*k;
        K35_ST(b->re+p,K35_ADD(x,m,vl)); K35_ST(b->im+p,K35_ADD(y,o,vl));
        K35_ST(b->re+p+q,K35_ADD(u,l,vl)); K35_ST(b->im+p+q,K35_SUB(v,g,vl));
        K35_ST(b->re+p+2*q,K35_SUB(x,m,vl)); K35_ST(b->im+p+2*q,K35_SUB(y,o,vl));
        K35_ST(b->re+p+3*q,K35_SUB(u,l,vl)); K35_ST(b->im+p+3*q,K35_ADD(v,g,vl));
      }
      j+=vl;
    }
    kmh35_plane *swap=a; a=b; b=swap;
  }
  for(int j=0;j<256;) {
    size_t vl=__riscv_vsetvl_e32m2(128-(j&127));
    kmh35_vec r=K35_LD(a->re+j),i=K35_LD(a->im+j);
    if(n==512) {
      kmh35_vec tr=K35_LD(a->re+256+j),ti=K35_LD(a->im+256+j);
      K35_ROT(tr,ti,j>>7,128+(j&127));
      kmh35_emit(dst+2*j,K35_ADD(r,tr,vl),K35_ADD(i,ti,vl),0.04419417382415922f,inv,vl);
      kmh35_emit(dst+512+2*j,K35_SUB(r,tr,vl),K35_SUB(i,ti,vl),0.04419417382415922f,inv,vl);
    } else kmh35_emit(dst+2*j,r,i,0.0625f,inv,vl);
    j+=vl;
  }
}
#undef K35_ADD
#undef K35_SUB
#undef K35_MUL
#undef K35_LD
#undef K35_ST
#undef K35_ROT
