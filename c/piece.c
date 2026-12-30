#define _GNU_SOURCE
#include <immintrin.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#ifndef SLOTS
#define SLOTS (1<<17)
#endif
#ifndef FIND
#define FIND 0
#endif
#ifndef SZ
#define SZ 1000000
#define STAG 520
#endif

typedef __m256i V; typedef uint8_t u8; typedef uint64_t u64; typedef uint32_t u32;
static const u8 MASK[64] __attribute__((aligned(64))) = {[26 ... 63] = 0xff};
static inline V ld(const void*p){return _mm256_loadu_si256(p);}
static double now(){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static u8*data; static u64 n; static int T; static pthread_barrier_t bar; static double best[9]; static u64 rows;
#define SHUF(a, b, i) _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), i))
#define SINK(v) __asm__("" :: "x"(v))
#define N 8
static void*work(void*arg){ long id=(long)arg; u8*b=(u8*)aligned_alloc(4096,n+8192)+4096; memcpy(b-64,data-64,n+64+512); best[id]=9; const u8*p[N]; const V semi=_mm256_set1_epi8(';'); u64 sum=0; u8*tab=mmap(0,(64ul<<17)+(2<<20),3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0); tab=(u8*)(((u64)tab+(2<<20)-1)&-(2ul<<20)); madvise(tab,64ul<<17,MADV_HUGEPAGE); memset(tab,1,64ul<<17); unsigned short disp[1024]; for(int i=0;i<1024;i++)disp[i]=i*40503u>>3; for(int i=0;i<1<<17;i++){((short*)(tab+32*i))[14]=0;((short*)(tab+32*i))[15]=2000;}
 for(int r=0;r<60;r++){ for(int i=0;i<N;i++){p[i]=b+(n/N+STAG)*i; if(i)p[i]=(u8*)memchr(p[i],'\n',200)+1;} int K=n/N/19; pthread_barrier_wait(&bar); double t=now();
  for(int k=0;k<K;k++){ V kk[N]; u64 adv[8] __attribute__((aligned(32)));
#pragma clang loop unroll(full)
   for(int i=0;i<N;i++){
#if FIND==0
     u32 g=_mm256_movemask_epi8(_mm256_cmpeq_epi8(semi,ld(p[i])));
#if TESTG
     if(__builtin_expect(!g,0)){sum++;g=1;}
#endif
     u64 z=_tzcnt_u32(g);
#elif FIND==1
     u64 z=_tzcnt_u32(_mm_movemask_epi8(_mm_cmpeq_epi8(_mm256_castsi256_si128(semi),_mm_loadu_si128((void*)p[i])))|0x10000);
#elif FIND==2 /* scalar, two words */
     u64 w; memcpy(&w,p[i],8); u64 x=w^0x3b3b3b3b3b3b3b3bull; x=(x-0x0101010101010101ull)&~x&0x8080808080808080ull; u64 w2; memcpy(&w2,p[i]+8,8); u64 y=w2^0x3b3b3b3b3b3b3b3bull; y=(y-0x0101010101010101ull)&~y&0x8080808080808080ull; u64 z=x?_tzcnt_u64(x)>>3:8+(_tzcnt_u64(y)>>3);
#endif
     p[i]+=z;
#if STAGE>=1
     kk[i]=_mm256_and_si256(ld(p[i]-26),ld(MASK+z));
#endif
   }
#if STAGE==1
   for(int i=0;i<N;i++)SINK(kk[i]);
#endif
#if STAGE>=2
   V ab=_mm256_permute2x128_si256(kk[0],kk[1],0x31),cd=_mm256_permute2x128_si256(kk[2],kk[3],0x31),ef=_mm256_permute2x128_si256(kk[4],kk[5],0x31),gh=_mm256_permute2x128_si256(kk[6],kk[7],0x31);
   V n1=_mm256_unpacklo_epi64(ab,cd),n2=_mm256_unpacklo_epi64(ef,gh),t1=_mm256_unpackhi_epi64(ab,cd),t2=_mm256_unpackhi_epi64(ef,gh),lw=SHUF(t1,t2,0x88),hw=SHUF(t1,t2,0xdd); for(int i=0;i<N;i++)SINK(kk[i]); SINK(n1);SINK(n2);
#if STAGE==2
   SINK(lw);SINK(hw);
#endif
#endif
#if STAGE>=3
   V ng=_mm256_srai_epi32(_mm256_cmpeq_epi8(lw,_mm256_set1_epi32('-'<<24|1<<16)),31);
   V x=_mm256_blendv_epi8(_mm256_or_si256(_mm256_slli_epi32(hw,8),_mm256_srli_epi32(lw,24)),hw,ng);
   V one=_mm256_srli_epi32(_mm256_cmpeq_epi8(x,_mm256_set1_epi32('\n'<<24)),31);
   V len=_mm256_sub_epi32(_mm256_sub_epi32(_mm256_set1_epi32(6),ng),one),zero=_mm256_setzero_si256();
   x=_mm256_subs_epu8(_mm256_sllv_epi32(x,_mm256_slli_epi32(one,3)),_mm256_set1_epi8('0'));
   x=_mm256_madd_epi16(_mm256_maddubs_epi16(x,_mm256_set1_epi32(0x01000a64)),_mm256_set1_epi16(1));
   x=_mm256_add_epi32(_mm256_sub_epi32(_mm256_xor_si256(x,ng),ng),_mm256_set1_epi32(1000)); SINK(x);
#endif
#if STAGE>=5
   u32 off[8] __attribute__((aligned(32))); { V lo=SHUF(n1,n2,0x88),hi=SHUF(n1,n2,0xdd); V h=_mm256_xor_si256(_mm256_xor_si256(hi,_mm256_and_si256(lw,_mm256_set1_epi32(0xffff))),_mm256_slli_epi32(lo,5));
    h=_mm256_and_si256(_mm256_srli_epi32(_mm256_mullo_epi32(h,_mm256_set1_epi32(0x9E3779B1u)),9),_mm256_set1_epi32((SLOTS-1)<<6)); _mm256_store_si256((V*)off,h); __asm__("":"+m"(off)); }
#if STAGE==5
   for(int i=0;i<N;i++){ u32 q=off[i]; __asm__(""::"r"(q)); }
#endif
#endif
#define KEY(o) _mm256_load_si256((V*)(tab+(o)))
#if STAGE>=6
   { V d=_mm256_setzero_si256();
#pragma clang loop unroll(full)
     for(int i=0;i<N;i++) d=_mm256_or_si256(d,_mm256_xor_si256(kk[i],KEY(off[(i&1)*4+(i>>2)*2+((i>>1)&1)]))); 
#if STAGE==8
     if(__builtin_expect(_mm256_testz_si256(d,d),0)) sum++; 
#else
     SINK(d);
#endif
   }
#endif
#if STAGE>=7
   { V inc=_mm256_set1_epi32(16),mx=_mm256_sub_epi32(zero,x),s1=_mm256_unpacklo_epi32(x,inc),s2=_mm256_unpackhi_epi32(x,inc),m1=_mm256_unpacklo_epi32(x,mx),m2=_mm256_unpackhi_epi32(x,mx);
#define PAIR(z, oa, ob) { V v = z; __m128i *pa = (__m128i *)(tab + 32 + (oa)), *pb = (__m128i *)(tab + 48 + (ob)); V old = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_load_si128(pa)), _mm_load_si128(pb), 1); \
    V nw = _mm256_blend_epi32(_mm256_add_epi64(old, v), _mm256_min_epi32(old, v), 0xcc); _mm_store_si128(pa, _mm256_castsi256_si128(nw)); _mm_store_si128(pb, _mm256_extracti128_si256(nw, 1)); }
    PAIR(_mm256_unpacklo_epi64(s1,m1),off[0],off[4]) PAIR(_mm256_unpackhi_epi64(s1,m1),off[1],off[5]) PAIR(_mm256_unpacklo_epi64(s2,m2),off[2],off[6]) PAIR(_mm256_unpackhi_epi64(s2,m2),off[3],off[7]) }
#endif
#if DENSE /* 32-byte entries, close together: sum and count 8, name 19, lowest and highest 4 */
#define E(i) ((i&1)*4+(i>>2)*2+((i>>1)&1))
   { u32 idx[8]; V d=_mm256_setzero_si256(); u32 w[8] __attribute__((aligned(32))); _mm256_store_si256((V*)w,x); __asm__("":"+m"(w));
#pragma clang loop unroll(full)
     for(int i=0;i<N;i++){ u32 h=off[i]; idx[i]=((h>>6)+disp[h>>15])&(DENSE-1); idx[i]<<=5; }
#pragma clang loop unroll(full)
     for(int i=0;i<N;i++) d=_mm256_or_si256(d,_mm256_xor_si256(kk[i],_mm256_load_si256((V*)(tab+idx[E(i)])))); 
     SINK(d);
#if MM==1
     V o1=_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_insert_epi32(_mm_insert_epi32(_mm_insert_epi32(_mm_loadu_si32(tab+28+idx[0]),*(int*)(tab+28+idx[1]),1),*(int*)(tab+28+idx[2]),2),*(int*)(tab+28+idx[3]),3)),
        _mm_insert_epi32(_mm_insert_epi32(_mm_insert_epi32(_mm_loadu_si32(tab+28+idx[4]),*(int*)(tab+28+idx[5]),1),*(int*)(tab+28+idx[6]),2),*(int*)(tab+28+idx[7]),3),1);
     V nn=_mm256_or_si256(_mm256_and_si256(x,_mm256_set1_epi32(0xffff)),_mm256_slli_epi32(_mm256_sub_epi32(_mm256_setzero_si256(),x),16)); V bad=_mm256_cmpgt_epi16(o1,nn);
     if(__builtin_expect(!_mm256_testz_si256(bad,bad),0)) sum++;
#pragma clang loop unroll(full)
     for(int i=0;i<N;i++) *(u64*)(tab+idx[i])+=w[i]|1ull<<36;
#else
#pragma clang loop unroll(full)
     for(int i=0;i<N;i++){ u64 q=w[i]; u8*e=tab+idx[i]; *(u64*)e+=q|1ull<<36; if(__builtin_expect((short)q<*(short*)(e+28),0))*(short*)(e+28)=q; if(__builtin_expect((short)q>*(short*)(e+30),0))*(short*)(e+30)=q; }
#endif
   }
#endif
#if VADV /* the advance comes from the vectors */
   _mm256_store_si256((V*)adv,_mm256_unpacklo_epi32(len,zero)); _mm256_store_si256((V*)(adv+4),_mm256_unpackhi_epi32(len,zero)); __asm__("":"+m"(adv));
   p[0]+=adv[0];p[2]+=adv[1];p[1]+=adv[2];p[3]+=adv[3];p[4]+=adv[4];p[6]+=adv[5];p[5]+=adv[6];p[7]+=adv[7];
#else
#pragma clang loop unroll(full)
   for(int i=0;i<N;i++){ u64 w; memcpy(&w,p[i]+1,8); u64 d=_tzcnt_u64(~w&0x10101000); p[i]+=(d>>3)+3; }
#endif
  }
  t=now()-t; if(t<best[id])best[id]=t; rows=(u64)K*N; __asm__(""::"r"(p),"r"(sum):"memory"); }
 return 0;}
int main(int c,char**v){ FILE*f=fopen(v[1],"r"); n=SZ; data=(u8*)aligned_alloc(4096,n+16384)+4096; memset(data-64,10,64); n=fread(data,1,n+512,f)-512; T=atoi(v[2]); pthread_barrier_init(&bar,0,T); pthread_t h[8]; for(long i=0;i<T;i++)pthread_create(&h[i],0,work,(void*)i); double m=0; for(int i=0;i<T;i++){pthread_join(h[i],0); if(best[i]>m)m=best[i];} printf("%.1f",m*8e9/rows); }
