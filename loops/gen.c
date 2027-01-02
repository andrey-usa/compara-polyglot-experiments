#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
static uint64_t s=88172645463325252ull; static uint64_t r(){s^=s<<13;s^=s>>7;s^=s<<17;return s*0x2545F4914F6CDD1Dull;}
int main(int c,char**v){static char n[10000][128];static int l[10000];static double m[10000];int k=0;char b[256];FILE*f=fopen(v[1],"r");
while(fgets(b,256,f)){char*q=strrchr(b,';');*q=0;strcpy(n[k],b);l[k]=q-b;m[k++]=atof(q+1);}
static double g[65536];for(int i=0;i<65536;i++){double a=(r()>>11)/9007199254740992.0,z=(r()>>11)/9007199254740992.0;g[i]=10*sqrt(-2*log(a+1e-18))*cos(6.283185307*z);}
static char o[1<<20];int w=0;for(long R=atol(v[2]);R--;){uint64_t x=r();int i=(x>>32)*(uint64_t)k>>32;int t=lrint((m[i]+g[x&65535])*10);if(t>999)t=999;if(t<-999)t=-999;
memcpy(o+w,n[i],l[i]);w+=l[i];o[w++]=';';if(t<0)o[w++]='-',t=-t;if(t>99)o[w++]='0'+t/100;o[w++]='0'+t/10%10;o[w++]='.';o[w++]='0'+t%10;o[w++]='\n';if(w>(1<<20)-300)fwrite(o,1,w,stdout),w=0;}fwrite(o,1,w,stdout);}
