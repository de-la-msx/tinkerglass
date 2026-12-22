#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
static int fake_create(pthread_t*,const pthread_attr_t*,void *(*)(void*),void*);
static int fake_detach(pthread_t);
static unsigned int fake_sleep(unsigned int s);
static int fake_open(const char *p,int flags,...);
static ssize_t fake_read(int fd,void *b,size_t n);
static ssize_t fake_write(int fd,const void *b,size_t n);
static int fake_close(int fd);
#define sleep fake_sleep
#define open fake_open
#define read fake_read
#define write fake_write
#define close fake_close
#define pthread_create fake_create
#define pthread_detach fake_detach
#define posix_spawn fake_spawn
#define waitpid fake_waitpid
#include "../logcontrol.c"
#undef pthread_create
#undef pthread_detach
#undef posix_spawn
#undef waitpid
#undef sleep
#undef open
#undef read
#undef write
#undef close
static int usb_calls=0, marker=1, clean_calls=0, scheduled=-1;
static int fake_create(pthread_t *tid,const pthread_attr_t*a,void *(*fn)(void*),void *arg){
    (void)a;assert(fn==clean_worker);clean_job *j=arg;scheduled=j->request;++clean_calls;free(j);*tid=pthread_self();return 0;
}
static int fake_detach(pthread_t t){(void)t;return 0;}
static void complete_mock(void){clean_pending=0;}

static const char *usb_live="live TinkerGlass USB",*usb_boot="Off";
static char last_arg[64];
int fake_spawn(pid_t *pid,const char *path,const posix_spawn_file_actions_t *fa,const posix_spawnattr_t *attrs,char *const argv[],char *const envp[]){(void)fa;(void)attrs;(void)envp;assert(!strcmp(path,"/vendor/tinkerglass/current/bin/tgd"));assert(!strcmp(argv[1],"usb"));strcpy(last_arg,argv[2]);usb_calls++;*pid=123;return 0;}
pid_t fake_waitpid(pid_t pid,int *status,int options){(void)options;*status=0;return pid;}
static int master=1, services=1, ktop=0, ddr=0, service_calls=0, kernel_calls=0, bad_write=0, bad_read=0;
static const char *device="e3t_zv902", *perf="stopped", *values[2]={"1\n","ENABLE\n"};
static unsigned int fake_sleep(unsigned int s){(void)s;return 0;}
static int fake_open(const char *p,int flags,...){if(!strcmp(p,"/tmp/msx-logcontrol-v040.boot")){if(!marker){marker=1;return 12;}errno=EEXIST;return -1;}for(int i=0;i<2;i++) if(!strcmp(p,kernel_targets[i].path)){ if(bad_read&&!(flags&O_WRONLY)){errno=EACCES;return -1;} return i+10;} assert(0);return -1;}
static ssize_t fake_read(int fd,void *b,size_t n){assert(fd==10||fd==11);size_t l=strlen(values[fd-10]);assert(l<=n);memcpy(b,values[fd-10],l);return l;}
static ssize_t fake_write(int fd,const void *b,size_t n){assert(fd==10||fd==11);assert(n==1&&!memcmp(b,"0",1));kernel_calls++;if(bad_write){errno=EIO;return -1;}values[fd-10]=(fd==10?"0\n":"DISABLE\n");return 1;}
static int fake_close(int fd){assert(fd==10||fd==11||fd==12);return 0;}
int __system_property_set(const char *key,const char *value){assert(!strcmp(key,"ctl.stop"));assert(value);service_calls++;return 0;}
int __system_property_get(const char *key,char *value){const char *v=!strcmp(key,"ro.product.device")?device:(!strcmp(key,"init.svc.sys_perf_log")?perf:"stopped");strcpy(value,v);return strlen(v);}
static int cfg(const char *mod,const char *key,char *out,int n){(void)mod;assert(n>=2);if(!strcmp(key,"usb_mode")||!strcmp(key,"clean_request")){const char *v=!strcmp(key,"usb_mode")?usb_live:usb_boot;size_t l=strlen(v);assert(l<(size_t)n);strcpy(out,v);return l;}int v=!strcmp(key,"enabled")?master:(!strcmp(key,"stop_ktop")?ktop:(!strcmp(key,"stop_ddr_trace")?ddr:services));out[0]=v?'1':'0';out[1]=0;return 1;}
static void logger(char level,const char *component,const char *fmt,...){(void)level;(void)component;(void)fmt;}
static void reset(void){master=1;services=1;ktop=0;ddr=0;service_calls=0;kernel_calls=0;bad_write=0;bad_read=0;device="e3t_zv902";perf="stopped";values[0]="1\n";values[1]="ENABLE\n";}
int main(void){tg_host h={.mod_id="msx_logcontrol",.cfg_get=cfg,.log=logger};
reset();master=0;ktop=ddr=1;stop_worker(&h);assert(!service_calls&&!kernel_calls);
reset();stop_worker(&h);assert(service_calls==8&&!kernel_calls);
reset();ktop=ddr=1;stop_worker(&h);assert(service_calls==8&&kernel_calls==2&&!strcmp(values[0],"0\n")&&!strcmp(values[1],"DISABLE\n"));
stop_kernel_tracing(&h);assert(kernel_calls==2);
reset();ktop=1;stop_kernel_tracing(&h);assert(kernel_calls==1&&!strcmp(values[1],"ENABLE\n"));
reset();ktop=ddr=1;device="other";stop_kernel_tracing(&h);assert(!kernel_calls);
reset();ktop=ddr=1;perf="running";stop_kernel_tracing(&h);assert(!kernel_calls);
reset();ktop=1;values[0]="unexpected\n";stop_kernel_tracing(&h);assert(!kernel_calls);
reset();ddr=1;bad_write=1;stop_kernel_tracing(&h);assert(kernel_calls==1&&!strcmp(values[1],"ENABLE\n"));
reset();ddr=1;bad_read=1;stop_kernel_tracing(&h);assert(!kernel_calls);
reset();master=0;usb_live="live TinkerGlass USB";usb_boot="Off";assert(!tg_mod_init(&h)&&!usb_calls);
tg_mod_changed(TG_CHANGED_CONFIG);assert(!usb_calls);
usb_live="always DJI USB / OTG";tg_mod_changed(TG_CHANGED_CONFIG);assert(usb_calls==1&&!strcmp(last_arg,"mode-always-stock"));
usb_live="live DJI USB / OTG";tg_mod_changed(TG_CHANGED_CONFIG);assert(usb_calls==2&&!strcmp(last_arg,"mode-live-stock"));
tg_mod_changed(TG_CHANGED_CONFIG);assert(usb_calls==2);
usb_live="live TinkerGlass USB";tg_mod_changed(TG_CHANGED_CONFIG);assert(usb_calls==3&&!strcmp(last_arg,"mode-live-tg"));
usb_live="always TinkerGlass USB";tg_mod_changed(TG_CHANGED_CONFIG);assert(usb_calls==4&&!strcmp(last_arg,"mode-always-tg"));
device="other";usb_live="live TinkerGlass USB";tg_mod_changed(TG_CHANGED_CONFIG);assert(usb_calls==4);
puts("PASS: existing 8 services, kernel controls, unified USB menu.");
device="e3t_zv902";master=0;usb_boot="After Each Start";tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_calls==0&&clean_choice(&h)==CLEAN_EACH);
marker=0;assert(!tg_mod_init(&h)&&clean_calls==1&&scheduled==CLEAN_EACH);complete_mock();
assert(!tg_mod_init(&h)&&clean_calls==1); /* reload is not a reboot */
marker=0;assert(!tg_mod_init(&h)&&clean_calls==2&&scheduled==CLEAN_EACH);complete_mock();
usb_boot="Off";tg_mod_changed(TG_CHANGED_CONFIG);marker=0;assert(!tg_mod_init(&h)&&clean_calls==2);
usb_boot="After Next Start";tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_calls==2&&clean_choice(&h)==CLEAN_NEXT);
marker=0;assert(!tg_mod_init(&h)&&clean_calls==3&&scheduled==CLEAN_NEXT);complete_mock();
assert(!tg_mod_init(&h)&&clean_calls==3);
usb_boot="Now";tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_calls==4&&scheduled==CLEAN_NOW);complete_mock();
tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_calls==4);
puts("PASS: recurring cleanup schedules only once per boot, one-shot next start, immediate and off.");}
