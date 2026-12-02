/* Bench tool for docs/RX-NOTCH-FINDINGS.md, not built by any Makefile:
 *   gcc -O2 -Imodem -o nt_tool docs/rx-notch-results/nt_tool.c modem/rx_notch.c -lm
 *
 * nt_tool carrier IN OUT dB_re_burst f0_hz drift_hz_per_s   (adds a carrier; level re the burst's RMS over its active samples)
 * nt_tool notch IN OUT on|off                                (runs rx_notch_process over the file in 160-sample chunks) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "rx_notch.h"
static int16_t *readall(const char *p, long *n){FILE*f=fopen(p,"rb");fseek(f,0,SEEK_END);*n=ftell(f)/2;rewind(f);int16_t*b=malloc(*n*2);fread(b,2,*n,f);fclose(f);return b;}
static void writeall(const char *p,int16_t*b,long n){FILE*f=fopen(p,"wb");fwrite(b,2,n,f);fclose(f);}
int main(int argc,char**argv){
  long n; int16_t *x=readall(argv[2],&n);
  if(!strcmp(argv[1],"carrier")){
    double db=atof(argv[4]),f0=atof(argv[5]),dr=atof(argv[6]);
    /* burst RMS: 20 ms windows whose RMS is above 10 % of the loudest */
    long W=160; double mx=0; for(long i=0;i+W<=n;i+=W){double e=0;for(long j=0;j<W;j++)e+=(double)x[i+j]*x[i+j];if(e>mx)mx=e;}
    double acc=0; long cnt=0; for(long i=0;i+W<=n;i+=W){double e=0;for(long j=0;j<W;j++)e+=(double)x[i+j]*x[i+j];if(e>0.1*mx){acc+=e;cnt+=W;}}
    for(long i=0;i<n;i++) x[i]=(int16_t)lrint(x[i]*0.05); /* headroom for a carrier 20 dB over the burst */
    double rms=0.05*sqrt(acc/cnt), A=sqrt(2.0)*rms*pow(10,db/20), ph=0;
    for(long i=0;i<n;i++){double f=f0+dr*i/8000.0; ph+=2*M_PI*f/8000.0; double y=x[i]+A*cos(ph); if(y>32767)y=32767; if(y<-32768)y=-32768; x[i]=(int16_t)lrint(y);}
    fprintf(stderr,"burst rms %.1f carrier amp %.1f\n",rms,A);
  } else {
    rx_notch_t *s=rx_notch_new(!strcmp(argv[4],"on"),8000);
    for(long i=0;i<n;i+=160){int k=n-i<160?(int)(n-i):160; rx_notch_process(s,x+i,k);}
    if(s) fprintf(stderr,"notch engaged %lu released %lu\n",(unsigned long)s->engaged,(unsigned long)s->released);
    rx_notch_free(s);
  }
  writeall(argv[3],x,n); return 0;}
