#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#define CG "/sys/fs/cgroup/pagerlab"
#define DF "/sys/kernel/debug/upager_"
#ifndef TEST_COMM
#define TEST_COMM "upager-test"
#endif
enum { P=4096, N=8192 };
struct statrow {unsigned long long offers,honored,fallback,invalid,reclaimed;unsigned long pfn;};
static void die(const char *s){perror(s);exit(2);}
static void send_text(const char *path,const char *s) {
 int fd=open(path,O_WRONLY|O_CLOEXEC);
 if(fd<0 || write(fd,s,strlen(s))!=(ssize_t)strlen(s))die(path);
 close(fd);
}
static struct statrow stats(void) {
 struct statrow s={0}; FILE *f=fopen(DF "stats","r"); if(!f)die("stats");
 if(fscanf(f,"offers=%llu honored=%llu fallback=%llu invalid=%llu reclaimed=%llu pfn=%lu",&s.offers,&s.honored,&s.fallback,&s.invalid,&s.reclaimed,&s.pfn)!=6)die("parse stats");
 fclose(f);return s;
}
static int reply(unsigned long long seq,unsigned n) {
 char b[64];int z=snprintf(b,sizeof b,"%llu %u",seq,n);
 int fd=open(DF "reply",O_WRONLY|O_CLOEXEC);if(fd<0)die("open reply");
 int r=write(fd,b,z)==z?0:errno;close(fd);return r;
}
static void daemon_main(int ready,int bad) {
 int fd=open(DF "request",O_RDONLY|O_CLOEXEC);if(fd<0)die("request");
 if(write(ready,"R",1)!=1)die("ready");
 close(ready); unsigned long long last=0;unsigned seed=927351;
 for(;;) {
  unsigned long long q;unsigned n;char req[96];
  ssize_t bytes=pread(fd,req,sizeof(req)-1,0);
  if(bytes<0) { if(errno==EINTR)continue; die("read request"); }
  req[bytes]=0;
  if(sscanf(req,"%llu %u",&q,&n)==2 && n && q!=last) {
   last=q;
   if(bad){
    int stale=reply(q-1,0), range=reply(q,n);
    printf("BAD_REPLY stale_errno=%d range_errno=%d seq=%llu\n",stale,range,q);fflush(stdout);
    if(stale!=ESTALE || range!=EINVAL)_exit(3);
   } else {
    unsigned value; const uint64_t limit=((uint64_t)RAND_MAX+1)/n*n;
    do {value=rand_r(&seed);} while(value>=limit);
    unsigned choice=value%n;int e=reply(q,choice);
    printf("DAEMON_REPLY seq=%llu n=%u slot=%u errno=%d\n",q,n,choice,e);fflush(stdout);
   }
  }
  usleep(1000);
 }
}
static uint64_t entry(int fd,unsigned char *p) {
 uint64_t v=0;
 if(pread(fd,&v,8,(off_t)((uintptr_t)p/P)*8)!=8)die("pagemap");
 return v;
}
static unsigned char tag(unsigned i){return (unsigned char)(1+i%251);}
int main(int argc,char **argv) {
 const char *mode=argc>1?argv[1]:"ok";int off=!strcmp(mode,"off"), bad=!strcmp(mode,"bad");
 setvbuf(stdout,NULL,_IONBF,0);
 if(prctl(PR_SET_NAME,TEST_COMM))die("comm");
 int live[2],done[2];if(pipe(live)||pipe(done))die("pipe");
 unsigned char *area=mmap(NULL,N*P,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(area==MAP_FAILED)die("mmap");
 if(madvise(area,N*P,MADV_NOHUGEPAGE) && errno!=EINVAL)die("madvise nohuge");
 pid_t child=fork();if(child<0)die("fork worker");
 if(!child) {
  close(live[0]);close(done[1]);
  send_text(CG "/cgroup.procs","0");
  for(unsigned i=0;i<N;i++)memset(area+i*P,tag(i),P);
  if(madvise(area,N*P,MADV_COLD))die("mark workload cold");
  if(write(live[1],"R",1)!=1)die("worker ready");
  char ch;if(read(done[0],&ch,1)!=1)die("worker finish");
  for(unsigned i=0;i<N;i++)for(unsigned j=0;j<P;j++)if(area[i*P+j]!=tag(i))_exit(4);
  _exit(0);
 }
 close(live[1]);close(done[0]);char ch;
 if(read(live[0],&ch,1)!=1)die("worker allocate");
 char name[96];snprintf(name,sizeof name,"/proc/%d/pagemap",child);
 int pg=open(name,O_RDONLY|O_CLOEXEC);if(pg<0)die("pagemap open");
 const uint64_t pfnmask=(1ull<<55)-1;
 uint64_t *pfns=calloc(N,sizeof(*pfns));if(!pfns)die("pfns");
 for(unsigned i=0;i<N;i++)pfns[i]=entry(pg,area+i*P)&pfnmask;
 pid_t daemon=-1;
 if(!off) {
  int p[2];if(pipe(p))die("daemon pipe");
  daemon=fork();if(daemon<0)die("fork daemon");
  if(!daemon){close(p[0]);daemon_main(p[1],bad);_exit(6);}
  close(p[1]);if(read(p[0],&ch,1)!=1)die("daemon ready");close(p[0]);
 }
 struct statrow a=stats();
 int reclaim=open(CG "/memory.reclaim",O_WRONLY|O_CLOEXEC);if(reclaim<0)die("memory.reclaim");
 for(int i=0;i<4;i++) {
  const char *s="128K swappiness=max";
  if(write(reclaim,s,strlen(s))<0 && errno!=EAGAIN)die("trigger reclaim");
  struct statrow x=stats();
  if((!off&&!bad&&x.reclaimed>a.reclaimed)||(bad&&x.invalid>a.invalid)||(off&&x.fallback>a.fallback))break;
 }
 close(reclaim);
 struct statrow b=stats();unsigned swapped=0,picked_swapped=0;
 for(unsigned i=0;i<N;i++){
  unsigned swap=(entry(pg,area+i*P)>>62)&1;
  swapped+=swap;if(pfns[i] && pfns[i]==b.pfn)picked_swapped=swap;
 }
 if(daemon>0){kill(daemon,SIGTERM);waitpid(daemon,NULL,0);}
 if(write(done[1],"F",1)!=1)die("worker verify");
 int rc=1;if(waitpid(child,&rc,0)<0)die("wait worker");
 printf("VERIFY mode=%s offers=%llu honored=%llu fallback=%llu invalid=%llu reclaimed=%llu swapped=%u last_picked_swapped=%u data_ok=%d\n",
 mode,b.offers-a.offers,b.honored-a.honored,b.fallback-a.fallback,b.invalid-a.invalid,b.reclaimed-a.reclaimed,swapped,picked_swapped,rc==0);
 if(rc || !swapped)return 10;
 if(off)return !(b.honored==a.honored && b.fallback>a.fallback);
 if(bad)return !(b.honored==a.honored && b.invalid>=a.invalid+2 && b.fallback>a.fallback);
 return !(b.offers>a.offers && b.honored>a.honored && b.reclaimed>a.reclaimed && picked_swapped);
}

