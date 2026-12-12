#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE=4096, N=128, COLD=64 };
static unsigned char pattern(unsigned i) { return (unsigned char)(1+i%251); }
static int pebs(unsigned char *base, int emit_trace) {
    const char *a="/sys/bus/event_source/devices/cpu/events/mem-loads";
    char s[256]={0};
    FILE *f=fopen(a,"r");
    if (!f || !fgets(s,sizeof s,f)) { if(f) fclose(f); puts("PEBS unavailable: guest does not expose CPU mem-loads alias"); return 1; }
    fclose(f);
    unsigned event=0, umask=0, ldlat=0;
    char *save=NULL;
    for(char *p=strtok_r(s,",\n",&save);p;p=strtok_r(NULL,",\n",&save)) {
        if (!strncmp(p,"event=",6)) event=strtoul(p+6,NULL,0);
        else if(!strncmp(p,"umask=",6)) umask=strtoul(p+6,NULL,0);
        else if(!strncmp(p,"ldlat=",6)) ldlat=strtoul(p+6,NULL,0);
    }
    struct perf_event_attr att={0};
    att.type=PERF_TYPE_RAW;att.size=sizeof att;att.config=event|((uint64_t)umask<<8);
    att.config1=ldlat;att.sample_period=emit_trace ? 97 : 257;att.sample_type=PERF_SAMPLE_ADDR|PERF_SAMPLE_DATA_SRC;
    att.precise_ip=2;att.disabled=1;att.exclude_kernel=1;att.exclude_hv=1;
    const int fd=syscall(SYS_perf_event_open,&att,0,-1,-1,0);
    if(fd<0){printf("PEBS unavailable: perf_event_open: %s\n",strerror(errno));return 1;}
    const size_t bytes=(emit_trace ? 257 : 9)*PAGE;
    struct perf_event_mmap_page *m=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    if(m==MAP_FAILED){perror("PEBS mmap");close(fd);return 1;}
    volatile unsigned char *p=base;
    volatile unsigned long sum=0;
    syscall(SYS_ioctl,fd,PERF_EVENT_IOC_ENABLE,0);
    uint32_t rng=0x13579bdfu;
    for(unsigned i=0;i<(emit_trace ? 6000000u : 220000u);i++) {
        rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;
        size_t o=(emit_trace ? COLD+rng%COLD : i%N)*PAGE;
        // Deliberately force latency for this capability probe, not as a replacement benchmark.
        __asm__ volatile("clflush (%0)\n\tmfence"::"r"(p+o):"memory");
        sum+=p[o];
    }
    syscall(SYS_ioctl,fd,PERF_EVENT_IOC_DISABLE,0);
    uint64_t tail=m->data_tail, head=__atomic_load_n(&m->data_head,__ATOMIC_ACQUIRE);
    size_t area=m->data_size;const unsigned char *buf=(const unsigned char*)m+m->data_offset;
    unsigned total=0, in_test=0, lost=0;
    if(area && head-tail<=area) while(head-tail>=sizeof(struct perf_event_header)) {
        struct perf_event_header h; unsigned char *out=(void*)&h;
        for(size_t j=0;j<sizeof h;j++)out[j]=buf[(tail+j)%area];
        if(h.size<sizeof h || h.size>head-tail)break;
        if(h.type==PERF_RECORD_SAMPLE && h.size>=sizeof h+16) {
            uint64_t addr=0;
            for(unsigned j=0;j<8;j++)addr|=(uint64_t)buf[(tail+sizeof h+j)%area]<<(8*j);
            total++;
            if(addr>=(uintptr_t)base && addr<(uintptr_t)base+N*PAGE) {
                in_test++;
                if(emit_trace) printf("sample %u\n",(unsigned)((addr-(uintptr_t)base)/PAGE));
            }
        } else if(h.type==PERF_RECORD_LOST)lost++;
        tail+=h.size;
    }
    __atomic_store_n(&m->data_tail,tail,__ATOMIC_RELEASE);
    printf("PEBS records=%u in_test_mapping=%u lost_records=%u checksum=%lu\n",total,in_test,lost,sum);
    munmap(m,bytes);close(fd);return !in_test;
}
static uint64_t pte(int fd, unsigned char *p) {
    uint64_t v;off_t n=(off_t)((uintptr_t)p/PAGE)*sizeof v;
    if(pread(fd,&v,sizeof v,n)!=sizeof v){perror("pagemap");exit(2);}return v;
}
int main(int argc,char **argv) {
    if(sysconf(_SC_PAGESIZE)!=PAGE)return 1;
    unsigned char *p=mmap(NULL,N*PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(p==MAP_FAILED)return 2;
    if(madvise(p,N*PAGE,MADV_NOHUGEPAGE)){perror("nohugepage");return 2;}
    for(unsigned i=0;i<N;i++)memset(p+i*PAGE,pattern(i),PAGE);
    if(argc>1 && !strcmp(argv[1],"--native-trace"))return pebs(p,1);
    int pmu=pebs(p,0);
    const char *trace_path="/native-trace.txt";
    int replay=access(trace_path,R_OK)==0;
    printf("INPUT_FOR_POLICY=%s PEBS_CAPABILITY_PROBE=%s\n",
      replay?"host_pebs_replay":"synthetic_reference_trace",pmu?"unavailable_or_no_address":"address_verified");
    fflush(stdout);
    int link[2];if(pipe2(link,O_CLOEXEC)){perror("pipe2");return 2;}
    pid_t workload=getpid(), daemon=fork();
    if(daemon<0){perror("fork");return 2;}
    if(daemon==0) {
        close(link[1]);
        // Drop inherited aliases: only the workload owns the test mapping.
        if(munmap(p,N*PAGE))_exit(12);
        int control=syscall(SYS_pidfd_open,workload,0);
        if(control<0){perror("pidfd_open");_exit(13);}
        unsigned generations[N]={0};
        for (;;) {
            unsigned record[2];
            ssize_t n=read(link[0],record,sizeof record);
            if(n==0)break;
            if(n<0 && errno==EINTR)continue;
            if(n!=sizeof record || record[0]>=N)_exit(14);
            generations[record[0]]=record[1];
        }
        struct iovec cold[N];unsigned count=0;
        for(unsigned i=0;i<N;i++)if(!generations[i])
            cold[count++]=(struct iovec){.iov_base=p+i*PAGE,.iov_len=PAGE};
        // This calibration has an explicit expected reclaim budget.
        // A sparse/ambiguous stream must not authorize a larger reclaim.
        if(count!=COLD) {
            printf("DAEMON_WITHHELD unknown=%u fixture_budget=%u\n",count,COLD);
            fflush(stdout);_exit(20);
        }
        const ssize_t accepted=syscall(SYS_process_madvise,control,cold,count,MADV_PAGEOUT,0);
        if(accepted<0){perror("process_madvise");_exit(15);}
        printf("DAEMON_SELECTED=%u accepted_advice_bytes=%zd workload_pid=%d daemon_pid=%d\n",count,accepted,workload,getpid());
        fflush(stdout);
        _exit(count!=COLD || accepted!=COLD*PAGE);
    }
    close(link[0]);volatile unsigned char *v=p;volatile unsigned sum=0;
    if(replay) {
        FILE *trace=fopen(trace_path,"r");unsigned page,counts[N]={0};int rc;
        if(!trace)return 16;
        while((rc=fscanf(trace,"%u",&page))==1) {
            if(page>=N){fclose(trace);return 17;}++counts[page];
        }
        fclose(trace);
        if(rc!=EOF)return 18;
        unsigned missing=0,unexpected=0;
        for(unsigned i=0;i<N;i++){
            if(i<COLD)unexpected+=!!counts[i];else missing+=!counts[i];
            if(counts[i]){
                unsigned record[2]={i,1};
                if(write(link[1],record,sizeof record)!=sizeof record)return 19;
            }
        }
        printf("NATIVE_TRACE hot_missing=%u unexpected_cold_samples=%u\n",missing,unexpected);
    } else for(unsigned epoch=1;epoch<5;epoch++)for(unsigned i=COLD;i<N;i++){
        unsigned record[2]={i,epoch};
        sum+=v[i*PAGE];
        if(write(link[1],record,sizeof record)!=sizeof record){perror("trace pipe");return 2;}
    }
    close(link[1]);
    int status=0;
    if(waitpid(daemon,&status,0)!=daemon || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr,"PAGER_DAEMON_ERROR wait_status=%d\n",status);return 3;
    }
    int fd=open("/proc/self/pagemap",O_RDONLY);if(fd<0)return 4;
    unsigned cold_swap=0,hot_swap=0;
    for(unsigned i=0;i<N;i++){unsigned swapped=(pte(fd,p+i*PAGE)>>62)&1;if(i<COLD)cold_swap+=swapped;else hot_swap+=swapped;}
    for(unsigned i=0;i<N;i++)for(unsigned j=0;j<PAGE;j++)if(p[i*PAGE+j]!=pattern(i)){fprintf(stderr,"DATA_MISMATCH %u:%u\n",i,j);return 5;}
    printf("PAGER_VERIFY selected=%u cold_swapped=%u hot_swapped=%u refault_data_verified=%u checksum=%u\n",COLD,cold_swap,hot_swap,N,sum);
    return cold_swap!=COLD || hot_swap!=0;
}
