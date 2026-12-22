#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
static int fake_create(pthread_t*,const pthread_attr_t*,void *(*)(void*),void*);
static int fake_detach(pthread_t);
static unsigned int fake_sleep(unsigned int s);
static int fake_clock_gettime(clockid_t,struct timespec*);
static int fake_nanosleep(const struct timespec*,struct timespec*);
static int fake_open(const char *p,int flags,...);
static ssize_t fake_read(int fd,void *b,size_t n);
static ssize_t fake_write(int fd,const void *b,size_t n);
static int fake_close(int fd);
#define LC_OWNER_PREFIX "test-owner-"
#define LC_ROOT "nonexistent-blackbox"
#define sleep fake_sleep
#define open fake_open
#define read fake_read
#define write fake_write
#define close fake_close
#define pthread_create fake_create
#define pthread_detach fake_detach
#define clock_gettime fake_clock_gettime
#define nanosleep fake_nanosleep
#include "../logcontrol.c"
#undef pthread_create
#undef pthread_detach
#undef clock_gettime
#undef nanosleep
#undef sleep
#undef open
#undef read
#undef write
#undef close
#define N (sizeof targets/sizeof targets[0])
static const tg_host *host;
static unsigned mask;
static int running[N], stops[N], starts[N], reject_start=-1, device_ok=1, marker=1, kernel_calls, icc_calls;
static int alternate_request;
static int64_t now_ms,stop_at[N],start_at[N];
static int64_t event_at;
static void (*event_fn)(void);
static void event_in(int ms,void (*fn)(void)){assert(!event_fn);event_at=now_ms+ms;event_fn=fn;}

static const char *kv[2]={"1\n","ENABLE\n"};
static char cfgpath[PATH_MAX];
static int clean_created,control_created;
static void *(*clean_fn)(void*), *(*ctrl_fn)(void*);
static void *clean_arg,*ctrl_arg;
static int fake_create(pthread_t *tid,const pthread_attr_t*a,void *(*fn)(void*),void *arg){
    (void)a;*tid=pthread_self();
    if(fn==clean_worker){clean_fn=fn;clean_arg=arg;clean_created++;}
    else{assert(fn==stop_worker);ctrl_fn=fn;ctrl_arg=arg;control_created++;}
    return 0;
}
static int fake_detach(pthread_t t){(void)t;return 0;}
static void pump_clean(void){assert(clean_fn);void *(*fn)(void*)=clean_fn;clean_fn=NULL;fn(clean_arg);}
static void pump_controls(void){assert(ctrl_fn);void *(*fn)(void*)=ctrl_fn;ctrl_fn=NULL;fn(ctrl_arg);}
static void settings(const char *clean){
    FILE *f=fopen(cfgpath,"w");assert(f);fprintf(f,"clean_request=%s\nother=keep\n",clean);assert(!fclose(f));
}
static int cfg(const char *mod,const char *key,char *out,int n){
    (void)mod;
    for(size_t i=0;i<N;i++)if(!strcmp(key,targets[i].setting))return snprintf(out,n,"%d",!!(mask&(1u<<i)));
    for(size_t i=0;i<2;i++)if(!strcmp(key,kernel_targets[i].setting))return snprintf(out,n,"%d",!!(mask&(1u<<(N+i))));
    if(!strcmp(key,"disable_log_icc"))return snprintf(out,n,"%d",!!(mask&(1u<<(N+2))));
    FILE *f=fopen(cfgpath,"r");if(!f)return -1;
    char line[256];int rc=-1;size_t l=strlen(key);
    while(fgets(line,sizeof line,f))if(!strncmp(line,key,l)&&line[l]=='='){
        line[strcspn(line,"\r\n")]=0;rc=snprintf(out,n,"%s",line+l+1);break;
    }
    fclose(f);return rc;
}
static int path_cb(int kind,const char *m,char *out,int cap){(void)m;assert(kind==TG_PATH_KIND_CONFIG);return snprintf(out,cap,"%s",cfgpath);}
static unsigned int fake_sleep(unsigned int s){now_ms+=1000*s;return 0;}
static int fake_clock_gettime(clockid_t c,struct timespec *t){
    assert(c==CLOCK_MONOTONIC);t->tv_sec=now_ms/1000;t->tv_nsec=(now_ms%1000)*1000000;return 0;
}
static int fake_nanosleep(const struct timespec *t,struct timespec *remaining){
    (void)remaining;
    int64_t end=now_ms+1000*t->tv_sec+t->tv_nsec/1000000;
    if(event_fn&&event_at<=end){
        now_ms=event_at;void(*fn)(void)=event_fn;event_fn=NULL;fn();errno=EINTR;return -1;
    }
    now_ms=end;
    if(alternate_request){alternate_request=0;settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);}
    return 0;
}
static int fake_open(const char *p,int flags,...){
    if(!strcmp(p,"/tmp/msx-logcontrol-v040.boot")){if(!marker){marker=1;return 10003;}errno=EEXIST;return -1;}
    for(int i=0;i<2;i++)if(!strcmp(p,kernel_targets[i].path))return 10000+i;
    if(!strcmp(p,"/proc/driver/icc"))return 10002;
    if(flags&O_CREAT){va_list v;va_start(v,flags);mode_t mode=va_arg(v,int);va_end(v);return open(p,flags,mode);}
    return open(p,flags);
}
static ssize_t fake_read(int fd,void *b,size_t n){
    if(fd<10000)return read(fd,b,n);
    const char *v=kv[fd-10000];
    size_t l=strlen(v);assert(l<=n);memcpy(b,v,l);return l;
}
static ssize_t fake_write(int fd,const void *b,size_t n){
    if(fd<10000)return write(fd,b,n);
    if(fd==10002){assert(n==strlen("monitor stop")&&!memcmp(b,"monitor stop",n));icc_calls++;return n;}
    assert(fd==10000||fd==10001);assert(n==1&&!memcmp(b,"0",1));kv[fd-10000]=fd==10000?"0\n":"DISABLE\n";kernel_calls++;return n;
}
static int fake_close(int fd){return fd>=10000?0:close(fd);}
static int target_index(const char *v){for(size_t i=0;i<N;i++)if(!strcmp(v,targets[i].service))return i;return -1;}
int __system_property_set(const char *key,const char *val){
    int i=target_index(val);assert(i>=0);
    if(!strcmp(key,"ctl.stop")){running[i]=0;stops[i]++;stop_at[i]=now_ms;return 0;}
    assert(!strcmp(key,"ctl.start"));starts[i]++;start_at[i]=now_ms;
    if(i==reject_start)return -1;
    running[i]=1;return 0;
}
int __system_property_get(const char *key,char *out){
    if(!strcmp(key,"ro.product.device"))return sprintf(out,"%s",device_ok?"e3t_zv902":"other");
    assert(!strncmp(key,"init.svc.",9));int i=target_index(key+9);assert(i>=0);return sprintf(out,"%s",running[i]?"running":"stopped");
}
static void apply_now(void){apply_controls(host,mask,ALL_CONTROLS);}
static void flip_back(void){mask=0;tg_mod_changed(TG_CHANGED_CONFIG);}
static void add_second(void){mask|=2;tg_mod_changed(TG_CHANGED_CONFIG);}
static void flip_on_again(void){mask=1;tg_mod_changed(TG_CHANGED_CONFIG);}
static void bounce_off_then_on(void){mask=0;tg_mod_changed(TG_CHANGED_CONFIG);event_in(500,flip_on_again);}
static void change_to_off(void){settings("Off");tg_mod_changed(TG_CHANGED_CONFIG);}
static void logger(char level,const char *component,const char *fmt,...){(void)level;(void)component;(void)fmt;}
int main(void){
    char dir[]="/tmp/lc051-fixture-XXXXXX";assert(mkdtemp(dir));assert(!chdir(dir));snprintf(cfgpath,sizeof cfgpath,"%s/settings",dir);
    tg_host h={.mod_id="msx_logcontrol",.cfg_get=cfg,.path=path_cb,.log=logger};host=&h;
    settings("Off");
    for(size_t i=0;i<N;i++)running[i]=1;
    assert(N==14);
    apply_now();for(size_t i=0;i<N;i++)assert(!stops[i]&&!starts[i]);
    for(size_t i=0;i<N;i++){
        mask=1u<<i;apply_now();assert(!running[i]&&stops[i]==1&&owned(targets[i].service));
        for(size_t j=0;j<N;j++)if(i!=j)assert(running[j]);
        mask=0;apply_now();assert(running[i]&&starts[i]==1&&!owned(targets[i].service));
    }
    running[0]=0;mask=1;apply_now();mask=0;apply_now();assert(!running[0]&&starts[0]==1);running[0]=1;
    mask=1;apply_now();mask=0;reject_start=0;apply_now();assert(owned(targets[0].service)&&!running[0]);
    reject_start=-1;apply_now();assert(running[0]&&!owned(targets[0].service));
    device_ok=0;mask=1;int old=stops[0];apply_now();assert(stops[0]==old);device_ok=1;
    mask=1u<<N;apply_now();assert(kernel_calls==1&&!strcmp(kv[0],"0\n")&&!strcmp(kv[1],"ENABLE\n"));
    mask=1u<<(N+1);apply_now();assert(kernel_calls==2&&!strcmp(kv[1],"DISABLE\n"));
    mask=1u<<(N+2);apply_now();assert(icc_calls==1);
    mask=0;apply_now();assert(icc_calls==1&&kernel_calls==2);
    mask=(1u<<(N+3))-1;apply_now();for(size_t i=0;i<N;i++)assert(!running[i]);mask=0;apply_now();
    puts("PASS 17 independent controls, stop ownership, no starting externally stopped services, recovery retry, device guard, exact ICC command.");
    marker=0;assert(!tg_mod_init(host));assert(control_created==1);pump_controls();
    assert(now_ms==BOOT_SETTLE_MS);
    int prior=stops[0];mask=1;tg_mod_changed(TG_CHANGED_CONFIG);
    event_in(500,flip_back);pump_controls();assert(running[0]&&stops[0]==prior&&!ctrl_pending);
    int64_t chosen=now_ms;
    mask=1;tg_mod_changed(TG_CHANGED_CONFIG);
    event_in(500,bounce_off_then_on);pump_controls();
    assert(event_fn&&running[0]);now_ms=event_at;void(*fn)(void)=event_fn;event_fn=NULL;fn();pump_controls();
    assert(!running[0]&&stops[0]==prior+1&&stop_at[0]==chosen+4000);
    mask=0;tg_mod_changed(TG_CHANGED_CONFIG);pump_controls();
    chosen=now_ms;
    mask=1;tg_mod_changed(TG_CHANGED_CONFIG);
    event_in(1000,add_second);pump_controls();
    assert(!running[0]&&!running[1]&&stop_at[0]==chosen+3000&&stop_at[1]==chosen+4000);
    chosen=now_ms;mask=0;tg_mod_changed(TG_CHANGED_CONFIG);pump_controls();
    assert(running[0]&&running[1]&&start_at[0]==chosen+3000&&start_at[1]==chosen+3000);
    puts("PASS independent 3-second stability windows, cancellation on return to applied state, exact stop/start delay.");
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==1);
    event_in(1000,change_to_off);pump_clean();assert(clean_choice(host)==CLEAN_OFF&&!clean_pending);
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);chosen=now_ms;pump_clean();
    assert(now_ms>=chosen+3000&&clean_choice(host)==CLEAN_OFF&&last_clean==CLEAN_OFF&&!clean_pending);
    settings("After Each Start");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==2);
    marker=0;assert(!tg_mod_init(host));pump_controls();assert(clean_created==3);
    chosen=now_ms;alternate_request=1;pump_clean();assert(now_ms==chosen+3100&&clean_choice(host)==CLEAN_OFF&&last_clean==CLEAN_OFF&&!clean_pending);
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==4);pump_clean();
    assert(clean_choice(host)==CLEAN_OFF&&last_clean==CLEAN_OFF);
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==5);pump_clean();
    assert(clean_choice(host)==CLEAN_OFF&&!clean_pending);
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);marker=0;
    assert(!tg_mod_init(host));pump_controls();assert(clean_created==6);pump_clean();assert(clean_choice(host)==CLEAN_OFF);
    lc_file config;assert(lc_read(cfgpath,&config)&&strstr(config.p,"other=keep"));lc_free(&config);
    puts("PASS cleanup debounce, cancellation, pending Now replacement, repeated Now, next start consumption.");
    unlink(cfgpath);unlink(".lock");assert(!chdir("/"));assert(!rmdir(dir));
}
