// ritmo LABEL GESTURE...: rwtouch's gesture done, and how evenly the picture moved (kern.darwin.pace)
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/sysctl.h>
extern char **environ;
static int cmp(const void*a,const void*b){double x=*(double*)a,y=*(double*)b;return x<y?-1:x>y;}
int main(int c,char**v){uint32_t on=1;pid_t p;static uint64_t d[2048][2];size_t z=sizeof d;const char*l=v[1];v[1]="/darwin/bin/rwtouch";
if(sysctlbyname("kern.darwin.pace",0,0,&on,4)){perror("pace");return 1;}
posix_spawn_file_actions_t f;posix_spawn_file_actions_init(&f);posix_spawn_file_actions_addopen(&f,1,"/dev/null",1,0);
if(posix_spawn(&p,v[1],&f,0,v+1,environ)){puts("no rwtouch");return 1;}int s;waitpid(p,&s,0);on=0;sysctlbyname("kern.darwin.pace",0,0,&on,4);
sysctlbyname("kern.darwin.pace",d,&z,0,0);int n=z/16,k=0,a=0,e=0,h=0,nb=0;static double m[2048],big[2048],at[2048];double sum=0,lost=0,last=0;
/* TODOS: every frame shown counts as moved (the sum of its pixels means nothing where they are compressed) */
if(getenv("TODOS"))for(int i=0;i<n;i++)d[i][1]=i;
/* a gap: from the frame shown before, moved or not; one after a rest or in the last crawl of a glide (each longer than the one before, over 45) is none */
for(int i=1;i<n;i++)if(d[i][1]!=d[i-1][1]){double t=d[i][0]/1e6;if(last){double g=(d[i][0]-d[i-1][0])/1e6;static double pg;int crawl=g>45&&i+1<n&&(d[i+1][0]-d[i][0])/1e6>g*1.2;crawl|=g>45&&pg>45;pg=crawl?g:0;if(g<400&&!crawl){m[k++]=g;sum+=g;a+=g>20;e+=g>34;h+=g>50;if(g>17.5)lost+=g-16.67;if(g>34){big[nb]=g;at[nb++]=(t-d[0][0]/1e6)/1000;}}}last=t;}
if(k<2){printf("%s: %d frames, nothing\n",l,n);return 0;}qsort(m,k,8,cmp);
printf("%-14s %4d mov %4.0f fps med %4.1f p90 %4.1f p99 %5.1f max %3.0f | >20 %2d >34 %2d >50 %2d | hitch %3.0f ms/s |",l,k,1000*k/sum,m[k/2],m[k*9/10],m[k*99/100],m[k-1],a,e,h,1000*lost/sum);
for(int i=0;i<nb&&i<8;i++)printf(" %.0f@%.1f",big[i],at[i]);puts("");}
