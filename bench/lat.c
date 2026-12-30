#include <stdio.h>
#include <time.h>
#include <x86intrin.h>
#define T(name,code,n) {struct timespec a,b;double best=9;for(int k=0;k<5;k++){clock_gettime(CLOCK_MONOTONIC,&a);code;clock_gettime(CLOCK_MONOTONIC,&b);double s=b.tv_sec-a.tv_sec+(b.tv_nsec-a.tv_nsec)*1e-9;if(s<best)best=s;}printf("%-28s %.3f ns each\n",name,best*1e9/(n));}
int main(){unsigned long x=3,m=5;double d=1.0;long N=20000000; static char buf[256] __attribute__((aligned(64)));
T("add chain", for(long i=0;i<N;i++)__asm__("add %1,%0;add %1,%0;add %1,%0;add %1,%0;add %1,%0;add %1,%0;add %1,%0;add %1,%0":"+r"(x):"r"(m)), N*8)
T("imul chain", for(long i=0;i<N;i++)__asm__("imul %1,%0;imul %1,%0;imul %1,%0;imul %1,%0":"+r"(x):"r"(m)), N*4)
T("load chain", *(void**)buf=buf;void*p=buf;for(long i=0;i<N;i++)__asm__("mov (%0),%0;mov (%0),%0;mov (%0),%0;mov (%0),%0":"+r"(p)), N*4)
__m256i v=_mm256_set1_epi32(3);
T("vpmulld chain", for(long i=0;i<N;i++)__asm__("vpmulld %0,%0,%0;vpmulld %0,%0,%0":"+x"(v)), N*2)
T("vpaddd chain", for(long i=0;i<N;i++)__asm__("vpaddd %0,%0,%0;vpaddd %0,%0,%0;vpaddd %0,%0,%0;vpaddd %0,%0,%0":"+x"(v)), N*4)
T("store32B->load8B chain", for(long i=0;i<N;i++)__asm__("vmovdqa %1,(%2);mov 8(%2),%0;vmovq %0,%x1":"+r"(x),"+x"(v):"r"(buf):"memory"), N)
T("movmsk+tzcnt+vmovd chain", for(long i=0;i<N;i++)__asm__("vpmovmskb %1,%k0;tzcnt %k0,%k0;vmovd %k0,%x1":"+r"(x),"+x"(v)), N)
printf("%lu\n",x);}
