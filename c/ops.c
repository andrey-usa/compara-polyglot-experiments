#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static double now(){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static pthread_barrier_t bar; static double res[8]; static int which; static double ghz;
#define R8(X) X("0") X("1") X("2") X("3") X("4") X("5") X("6") X("7")
#define LOOP(n, body) { best=9; for(int r=0;r<12;r++){ pthread_barrier_wait(&bar); double t=now(); for(long i=0;i<400000;i++) __asm__ volatile(body ::"r"(b),"r"(b+64):"memory","rax","rcx","rdx","rsi","rdi","r8","r9","r10","r11","r12","xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7","xmm8","xmm9","xmm10","xmm11"); t=now()-t; if(t<best)best=t; } out=best/400000/(n); }
static const char*names[]={"add chain","32B load aligned","32B load across lines","16B load across lines","8B load across lines","vpcmpeqb mem+vpmovmskb","vpcmpeqb across+vpmovmskb","vpmovmskb ymm","vpmovmskb xmm","tzcnt","vperm2i128","vpunpckhqdq","vpand reg","vpxor mem","vinserti128 mem","vextracti128 to mem","vmovdqa 16B store","16B load+store, own slot","32B store, 4 8B loads","32B store, 8 4B loads","add r,[mem]","vptest+jcc","vpmulld","vpblendvb","vmovd+3 vpinsrd+...","test+jcc","mov r,[mem]","lea 3 parts","add [mem],r","cmp r,[mem]+jcc",0};
static void*work(void*a){ long id=(long)a; char*b=aligned_alloc(4096,16384); memset(b,1,16384); double best,out=0;
 switch(which){
 case 0: LOOP(8,"add %0,%%rax;add %0,%%rax;add %0,%%rax;add %0,%%rax;add %0,%%rax;add %0,%%rax;add %0,%%rax;add %0,%%rax;") break;
#define X(i) "vmovdqa 64*" i "(%0),%%ymm" i ";"
 case 1: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vmovdqu 128*" i "+48(%0),%%ymm" i ";"
 case 2: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vmovdqu 128*" i "+56(%0),%%xmm" i ";"
 case 3: LOOP(8,R8(X)) break;
#undef X
#define X(i) "mov 128*" i "+60(%0),%%rax;"
 case 4: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpcmpeqb 64*" i "(%0),%%ymm8,%%ymm" i ";vpmovmskb %%ymm" i ",%%eax;"
 case 5: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpcmpeqb 128*" i "+48(%0),%%ymm8,%%ymm" i ";vpmovmskb %%ymm" i ",%%eax;"
 case 6: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpmovmskb %%ymm" i ",%%eax;"
 case 7: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpmovmskb %%xmm" i ",%%eax;"
 case 8: LOOP(8,R8(X)) break;
#undef X
#define X(i) "tzcnt %%ecx,%%eax;"
 case 9: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vperm2i128 $0x31,%%ymm8,%%ymm9,%%ymm" i ";"
 case 10: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpunpckhqdq %%ymm8,%%ymm9,%%ymm" i ";"
 case 11: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpand %%ymm8,%%ymm9,%%ymm" i ";"
 case 12: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpxor 64*" i "(%0),%%ymm9,%%ymm" i ";"
 case 13: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vinserti128 $1,64*" i "(%0),%%ymm9,%%ymm" i ";"
 case 14: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vextracti128 $1,%%ymm9,64*" i "(%0);"
 case 15: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vmovdqa %%xmm9,64*" i "(%0);"
 case 16: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpaddq 192*" i "(%0),%%xmm9,%%xmm" i ";vmovdqa %%xmm" i ",192*" i "(%0);"
 case 17: LOOP(8,R8(X)) break;
#undef X
 case 18: LOOP(8,"vmovdqa %%ymm9,(%0);vmovdqa %%ymm9,32(%0);mov (%0),%%rax;mov 8(%0),%%rax;mov 16(%0),%%rax;mov 24(%0),%%rax;mov 32(%0),%%rax;mov 40(%0),%%rax;mov 48(%0),%%rax;mov 56(%0),%%rax;") break;
 case 19: LOOP(8,"vmovdqa %%ymm9,(%0);mov (%0),%%eax;mov 4(%0),%%eax;mov 8(%0),%%eax;mov 12(%0),%%eax;mov 16(%0),%%eax;mov 20(%0),%%eax;mov 24(%0),%%eax;mov 28(%0),%%eax;") break;
#define X(i) "add 64*" i "(%0),%%r" "8;"
 case 20: LOOP(8,"add (%0),%%rax;add 8(%0),%%rcx;add 16(%0),%%rdx;add 24(%0),%%rsi;add 32(%0),%%rdi;add 40(%0),%%r8;add 48(%0),%%r9;add 56(%0),%%r10;") break;
#undef X
#define X(i) "vptest %%ymm8,%%ymm8;js 1f;1:;"
 case 21: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpmulld %%ymm8,%%ymm9,%%ymm" i ";"
 case 22: LOOP(8,R8(X)) break;
#undef X
#define X(i) "vpblendvb %%ymm8,%%ymm9,%%ymm10,%%ymm" i ";"
 case 23: LOOP(8,R8(X)) break;
#undef X
 case 24: LOOP(1,"vmovd %%eax,%%xmm0;vpinsrd $1,%%ecx,%%xmm0,%%xmm0;vpinsrd $2,%%edx,%%xmm0,%%xmm0;vpinsrd $3,%%esi,%%xmm0,%%xmm0;vmovd %%eax,%%xmm1;vpinsrd $1,%%ecx,%%xmm1,%%xmm1;vpinsrd $2,%%edx,%%xmm1,%%xmm1;vpinsrd $3,%%esi,%%xmm1,%%xmm1;vinserti128 $1,%%xmm1,%%ymm0,%%ymm0;") break;
#define X(i) "test %%rsp,%%rsp;je 1f;1:;"
 case 25: LOOP(8,R8(X)) break;
#undef X
#define X(i) "mov 64*" i "(%0),%%eax;"
 case 26: LOOP(8,R8(X)) break;
#undef X
#define X(i) "lea 8(%0,%1,2),%%rax;"
 case 27: LOOP(8,R8(X)) break;
#undef X
#define X(i) "add %%rcx,64*" i "(%0);"
 case 28: LOOP(8,R8(X)) break;
#undef X
#define X(i) "cmp 64*" i "(%0),%%rsp;je 1f;1:;"
 case 29: LOOP(8,R8(X)) break;
#undef X
 } res[id]=out; return 0; }
int main(){ printf("%-30s%8s%8s   cycles each (per thread)\n","","one","four"); for(which=0;names[which];which++){ double v[2]; for(int k=0;k<2;k++){ int T=k?4:1; pthread_barrier_init(&bar,0,T); pthread_t h[4]; for(long i=0;i<T;i++)pthread_create(&h[i],0,work,(void*)i); double m=0; for(int i=0;i<T;i++){pthread_join(h[i],0); if(res[i]>m)m=res[i];} v[k]=m; if(!which&&!k)ghz=1/(m*1e9); } printf("%-30s%8.2f%8.2f\n",names[which],v[0]*1e9*ghz,v[1]*1e9*ghz); } }
