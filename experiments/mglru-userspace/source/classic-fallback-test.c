#define main unused_rpc_test_main
#include "reclaim-rpc-test.c"
#undef main
#define GEN "/sys/kernel/mm/lru_gen/enabled"
static unsigned long val(const char *path) {
 long n; FILE *f=fopen(path,"r");
 if(!f||fscanf(f,"%li",&n)!=1)die(path);
 fclose(f);return n;
}
static unsigned long metric(const char *path,const char *key) {
 char k[128];unsigned long n;FILE *f=fopen(path,"r");if(!f)die(path);
 while(fscanf(f,"%127s %lu",k,&n)==2){if(!strcmp(k,key)){fclose(f); return n;}}
 fclose(f);fprintf(stderr,"Missing %s in %s\n",key,path);exit(2);
}
static void disable(void) {
 send_text(GEN,"0");
 if(val(GEN)!=0){fprintf(stderr,"MGLRU enabled after transition\n");exit(2);}
}
int main(int argc,char **argv) {
 const int pressure=argc==2 && !strcmp(argv[1],"pressure");
 const char *mode=pressure?"pressure":"transition";
 if(prctl(PR_SET_NAME,"upager-test"))die("comm");
 if(!pressure&&!(val(GEN)&1)) {fprintf(stderr,"MGLRU not enabled initially\n");return 2;}
 if(pressure){disable();send_text(CG "/memory.max","25165824");}
 struct statrow a=stats();
 unsigned long scan=metric(CG "/memory.stat","pgscan"), steal=metric(CG "/memory.stat","pgsteal");
 unsigned long max=metric(CG "/memory.events","max"), oom=metric(CG "/memory.events","oom_kill");
 int live[2],done[2];if(pipe(live)||pipe(done))die("pipe");
 unsigned char *area=mmap(NULL,N*P,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(area==MAP_FAILED)die("mmap");
 if(madvise(area,N*P,MADV_NOHUGEPAGE)&&errno!=EINVAL)die("madvise");
 pid_t child=fork();if(child<0)die("fork");char ch;
 if(!child){
  close(live[0]);close(done[1]);send_text(CG "/cgroup.procs","0");
  for(unsigned i=0;i<N;i++)memset(area+i*P,tag(i),P);
  if(write(live[1],"R",1)!=1||read(done[0],&ch,1)!=1)_exit(3);
  for(unsigned i=0;i<N;i++)for(unsigned j=0;j<P;j++)if(area[i*P+j]!=tag(i))_exit(4);
  _exit(0);
 }
 close(live[1]);close(done[0]);
 if(read(live[0],&ch,1)!=1)die("wait for child allocation");
 if(!pressure){
  disable();
  int fd=open(CG "/memory.reclaim",O_WRONLY|O_CLOEXEC);if(fd<0)die("memory.reclaim");
  const char *s="4M swappiness=max";
  for(int i=0;i<3 && metric(CG "/memory.stat","pgsteal")==steal;i++)
   if(write(fd,s,strlen(s))<0&&errno!=EAGAIN)die("reclaim");
  close(fd);
 }
 char path[96];snprintf(path,sizeof path,"/proc/%d/pagemap",child);
 int pg=open(path,O_RDONLY|O_CLOEXEC);if(pg<0)die("pagemap");
 unsigned swapped=0;
 for(unsigned i=0;i<N;i++)swapped+=(entry(pg,area+i*P)>>62)&1;
 close(pg);
 unsigned long ds=metric(CG "/memory.stat","pgscan")-scan, dt=metric(CG "/memory.stat","pgsteal")-steal;
 unsigned long dm=metric(CG "/memory.events","max")-max, od=metric(CG "/memory.events","oom_kill")-oom;
 struct statrow b=stats();
 int rpc=a.offers!=b.offers||a.honored!=b.honored||a.fallback!=b.fallback||a.invalid!=b.invalid||a.reclaimed!=b.reclaimed;
 if(pressure)send_text(CG "/memory.max","max");
 if(write(done[1],"F",1)!=1)die("release child");
 int st=1;
 if(waitpid(child,&st,0)<0)die("waitpid");
 printf("CLASSIC mode=%s lru_gen=%lu pgscan=%lu pgsteal=%lu max_events=%lu oom_kill=%lu swapped=%u rpc_changed=%d data_ok=%d\n",mode,val(GEN),ds,dt,dm,od,swapped,rpc,st==0);
 return !(val(GEN)==0&&ds&&dt&&swapped&&!rpc&&!od&&st==0&&(!pressure||dm));
}
