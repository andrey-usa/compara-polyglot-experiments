/* Ways to turn text into names and temperatures, eight rows at a time; WAY picks one. */
#define _GNU_SOURCE
#include <immintrin.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
typedef __m256i V; typedef __m128i X; typedef uint8_t u8; typedef uint64_t u64; typedef uint32_t u32;
#define INL static inline __attribute__((always_inline))
static const u8 RM[96] __attribute__((aligned(64))) = {[26 ... 95] = 0xff};          /* [RM + z]: keep the last z of 26, and the rest */
static const u8 LM[64] __attribute__((aligned(64))) = {[0 ... 31] = 0xff};           /* [LM + 32 - z]: keep the first z */
INL V ld(const void*p){return _mm256_loadu_si256(p);}
static double now(){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static u8*data; static u64 n; static int T; static pthread_barrier_t bar; static double best[9]; static u64 rows, sums[9];
#define SHUF(a, b, i) _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), i))
#define SINK(v) __asm__("" :: "x"(v))
#define C32(x) _mm256_set1_epi32(x)
#define R8(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7)
INL V quads(const u8*a,const u8*c,const u8*b,const u8*d){ return _mm256_inserti128_si256(_mm256_castsi128_si256((X)_mm_loadh_pd(_mm_load_sd((double*)a),(double*)c)),(X)_mm_loadh_pd(_mm_load_sd((double*)b),(double*)d),1); }
#define ZPARSE /* lw: .. .. ';' c0, hw: c1..c4 */ \
   V ng=_mm256_srai_epi32(_mm256_cmpeq_epi8(lw,C32('-'<<24|1<<16)),31), x=_mm256_blendv_epi8(_mm256_or_si256(_mm256_slli_epi32(hw,8),_mm256_srli_epi32(lw,24)),hw,ng); \
   V one=_mm256_srli_epi32(_mm256_cmpeq_epi8(x,C32('\n'<<24)),31), len=_mm256_sub_epi32(_mm256_sub_epi32(C32(6),ng),one),zero=_mm256_setzero_si256(); \
   x=_mm256_subs_epu8(_mm256_sllv_epi32(x,_mm256_slli_epi32(one,3)),_mm256_set1_epi8('0')); x=_mm256_madd_epi16(_mm256_maddubs_epi16(x,C32(0x01000a64)),_mm256_set1_epi16(1)); \
   x=_mm256_sub_epi32(_mm256_xor_si256(x,ng),ng);
#define VADV u64 adv[8] __attribute__((aligned(32))); _mm256_store_si256((V*)adv,_mm256_unpacklo_epi32(len,zero)); _mm256_store_si256((V*)(adv+4),_mm256_unpackhi_epi32(len,zero)); __asm__("":"+m"(adv)); \
   p0+=adv[0];p2+=adv[1];p1+=adv[2];p3+=adv[3];p4+=adv[4];p6+=adv[5];p5+=adv[6];p7+=adv[7];
#define EPARSE /* lo: .. .. .. c5, D: c4 ones '.' tenths */ \
   V ng=_mm256_srai_epi32(_mm256_or_si256(_mm256_slli_epi32(_mm256_cmpeq_epi8(D,C32(0x01010100|'-')),24),_mm256_andnot_si256(_mm256_slli_epi32(_mm256_cmpeq_epi8(D,C32(0x01010100|';')),24),_mm256_cmpeq_epi8(lo,C32('-'<<24|0x010101)))),31); \
   V x=_mm256_madd_epi16(_mm256_maddubs_epi16(_mm256_shuffle_epi8(dig,D),C32(0x01000a64)),_mm256_set1_epi16(1)); x=_mm256_sub_epi32(_mm256_xor_si256(x,ng),ng);
#define NAMES V n1=_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi64(_mm256_castsi256_si128(k0),_mm256_castsi256_si128(k2))),_mm_unpacklo_epi64(_mm256_castsi256_si128(k1),_mm256_castsi256_si128(k3)),1), \
     n2=_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi64(_mm256_castsi256_si128(k4),_mm256_castsi256_si128(k6))),_mm_unpacklo_epi64(_mm256_castsi256_si128(k5),_mm256_castsi256_si128(k7)),1);
#define HASHIN(a,b) SINK(a);SINK(b);
static void*work(void*arg){ long id=(long)arg; u8*b=(u8*)aligned_alloc(4096,n+8192)+4096; memcpy(b-64,data-64,n+64+512); best[id]=9; const V semi=_mm256_set1_epi8(';'),nl=_mm256_set1_epi8('\n');
 const V two=_mm256_broadcastsi128_si256(_mm_setr_epi8(1,0,0,0,0,0,0,0,0,0,'\n',';',0,0,0,0)), dig=_mm256_broadcastsi128_si256(_mm_setr_epi8(0,1,2,3,4,5,6,7,8,9,0,0,0,0,0,0));
 for(int r=0;r<80;r++){ const u8*p[8]; V total=_mm256_setzero_si256(); for(int i=0;i<8;i++){p[i]=b+(n/8+520)*i; if(i)p[i]=(u8*)memchr(p[i],'\n',200)+1;} int K=n/8/19; pthread_barrier_wait(&bar);
  const u8*p0=p[0],*p1=p[1],*p2=p[2],*p3=p[3],*p4=p[4],*p5=p[5],*p6=p[6],*p7=p[7]; double t=now();
  for(int k=0;k<K;k++){
#if WAY==0
#define A(i) u64 z##i=_tzcnt_u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(semi,ld(p##i)))); p##i+=z##i; V k##i=_mm256_and_si256(ld(p##i-26),ld(RM+z##i));
   R8(A)
   V ab=_mm256_permute2x128_si256(k0,k1,0x31),cd=_mm256_permute2x128_si256(k2,k3,0x31),ef=_mm256_permute2x128_si256(k4,k5,0x31),gh=_mm256_permute2x128_si256(k6,k7,0x31);
   V n1=_mm256_unpacklo_epi64(ab,cd),n2=_mm256_unpacklo_epi64(ef,gh),t1=_mm256_unpackhi_epi64(ab,cd),t2=_mm256_unpackhi_epi64(ef,gh),lw=SHUF(t1,t2,0x88),hw=SHUF(t1,t2,0xdd);
   HASHIN(n1,n2) ZPARSE VADV
#elif WAY==1 /* one load of the name, eight bytes of temperature */
#define A(i) V x##i=ld(p##i); u64 z##i=_tzcnt_u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(semi,x##i))); p##i+=z##i; V k##i=_mm256_and_si256(x##i,ld(LM+32-z##i));
   R8(A)
   V t1=quads(p0-2,p2-2,p1-2,p3-2),t2=quads(p4-2,p6-2,p5-2,p7-2),lw=SHUF(t1,t2,0x88),hw=SHUF(t1,t2,0xdd);
   NAMES HASHIN(n1,n2) ZPARSE VADV
#elif WAY==2 /* ';' and the end of the row from one mask */
#define A(i) V x##i=ld(p##i); u32 m##i=_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_shuffle_epi8(two,x##i),x##i)); u64 z##i=_tzcnt_u32(m##i),e##i=_tzcnt_u32(_blsr_u32(m##i)); V k##i=_mm256_and_si256(x##i,ld(LM+32-z##i)); p##i+=e##i+1;
   R8(A)
   V t1=quads(p0-9,p2-9,p1-9,p3-9),t2=quads(p4-9,p6-9,p5-9,p7-9),lo=SHUF(t1,t2,0x88),D=SHUF(t1,t2,0xdd);
   NAMES HASHIN(n1,n2) EPARSE
#elif WAY==3 /* the same with two compares */
#define A(i) V x##i=ld(p##i); u32 m##i=_mm256_movemask_epi8(_mm256_or_si256(_mm256_cmpeq_epi8(semi,x##i),_mm256_cmpeq_epi8(nl,x##i))); u64 z##i=_tzcnt_u32(m##i),e##i=_tzcnt_u32(_blsr_u32(m##i)); V k##i=_mm256_and_si256(x##i,ld(LM+32-z##i)); p##i+=e##i+1;
   R8(A)
   V t1=quads(p0-9,p2-9,p1-9,p3-9),t2=quads(p4-9,p6-9,p5-9,p7-9),lo=SHUF(t1,t2,0x88),D=SHUF(t1,t2,0xdd);
   NAMES HASHIN(n1,n2) EPARSE
#elif WAY==4 /* 2, but the temperature is found from the ';' */
#define A(i) V x##i=ld(p##i); u32 m##i=_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_shuffle_epi8(two,x##i),x##i)); u64 z##i=_tzcnt_u32(m##i),e##i=_tzcnt_u32(_blsr_u32(m##i)); V k##i=_mm256_and_si256(x##i,ld(LM+32-z##i)); const u8*q##i=p##i+z##i; p##i+=e##i+1;
   R8(A)
   V t1=quads(q0-2,q2-2,q1-2,q3-2),t2=quads(q4-2,q6-2,q5-2,q7-2),lw=SHUF(t1,t2,0x88),hw=SHUF(t1,t2,0xdd);
   NAMES HASHIN(n1,n2) ZPARSE SINK(len);
#elif WAY==5 /* 0, advance from the mask */
#define A(i) V x##i=ld(p##i); u32 m##i=_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_shuffle_epi8(two,x##i),x##i)); u64 z##i=_tzcnt_u32(m##i),e##i=_tzcnt_u32(_blsr_u32(m##i)); V k##i=_mm256_and_si256(ld(p##i+z##i-26),ld(RM+z##i)); p##i+=e##i+1;
   R8(A)
   V ab=_mm256_permute2x128_si256(k0,k1,0x31),cd=_mm256_permute2x128_si256(k2,k3,0x31),ef=_mm256_permute2x128_si256(k4,k5,0x31),gh=_mm256_permute2x128_si256(k6,k7,0x31);
   V n1=_mm256_unpacklo_epi64(ab,cd),n2=_mm256_unpacklo_epi64(ef,gh),t1=_mm256_unpackhi_epi64(ab,cd),t2=_mm256_unpackhi_epi64(ef,gh),lw=SHUF(t1,t2,0x88),hw=SHUF(t1,t2,0xdd);
   HASHIN(n1,n2) ZPARSE SINK(len);
#elif WAY==6 /* 1, but lengths and cursors stay in vectors: 32-bit offsets */
   static __thread u32 o[8] __attribute__((aligned(32))); if(!k){o[0]=p0-b;o[1]=p2-b;o[2]=p4-b;o[3]=p6-b;o[4]=p1-b;o[5]=p3-b;o[6]=p5-b;o[7]=p7-b;} 
#define A(i) const u8*q##i=b+o[(i&1)*4+(i>>1)]; V x##i=ld(q##i); u32 z##i=_tzcnt_u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(semi,x##i))); q##i+=z##i; V k##i=_mm256_and_si256(x##i,ld(LM+32-(u64)z##i));
   R8(A)
   V vz=_mm256_set_epi32(z7,z5,z3,z1,z6,z4,z2,z0);
   V t1=quads(q0-2,q2-2,q1-2,q3-2),t2=quads(q4-2,q6-2,q5-2,q7-2),lw=SHUF(t1,t2,0x88),hw=SHUF(t1,t2,0xdd);
   NAMES HASHIN(n1,n2) ZPARSE _mm256_store_si256((V*)o,_mm256_add_epi32(_mm256_add_epi32(vz,len),_mm256_load_si256((V*)o))); __asm__("":"+m"(o));
#endif
#define K(i) SINK(k##i);
   R8(K) total=_mm256_add_epi32(total,x); }
  t=now()-t; if(t<best[id])best[id]=t; rows=(u64)K*8; u32 h[8]; _mm256_storeu_si256((V*)h,total); sums[id]=0; for(int i=0;i<8;i++)sums[id]+=(int)h[i]; __asm__(""::"r"(p0),"r"(p1),"r"(p2),"r"(p3),"r"(p4),"r"(p5),"r"(p6),"r"(p7)); }
 return 0;}
int main(int c,char**v){ FILE*f=fopen(v[1],"r"); n=1000000; data=(u8*)aligned_alloc(4096,n+16384)+4096; memset(data-64,10,64); n=fread(data,1,n+512,f)-512; T=atoi(v[2]); pthread_barrier_init(&bar,0,T); pthread_t h[8]; for(long i=0;i<T;i++)pthread_create(&h[i],0,work,(void*)i); double m=0; for(int i=0;i<T;i++){pthread_join(h[i],0); if(best[i]>m)m=best[i];} printf("%.1f",m*8e9/rows); fprintf(stderr,"%ld ",(long)sums[0]); }
