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
#define LC_BOOT_MARKER "test-boot-marker"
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
static int running[N], stops[N], starts[N], reject_start=-1, device_ok=1, kernel_calls, icc_calls;
static int alternate_request,config_unavailable,boot_generation=1,boot_id_unavailable;
static void new_boot(void){unlink(LC_BOOT_MARKER);++boot_generation;}
static void config_recovers(void){config_unavailable=0;}

static int reject_stop=-1, fail_start_left, fail_stop_left, fail_trace_left;
static int delayed_stop=-1, wait_stop=-1, unverified_stop=-1;
static int64_t generation[CONTROL_COUNT],clean_generation;
static unsigned saved_mask;
static char saved_clean[64]="Off";
static int64_t now_ms,stop_at[N],start_at[N];
static int64_t event_at;
static void (*event_fn)(void);
static void event_in(int ms,void (*fn)(void)){assert(!event_fn);event_at=now_ms+ms;event_fn=fn;}

static const char *kv[2]={"1\n","ENABLE\n"};
static char cfgpath[PATH_MAX];
static int clean_created,control_created;
static void *(*clean_fn)(void*), *(*ctrl_fn)(void*);
static void *clean_arg,*ctrl_arg;
static void restart_ui(void){
    clean_pending=clean_queued=clean_cancel_pending=clean_initial_unreadable=0;clean_fn=NULL;
    ctrl_pending=ctrl_running=ctrl_restore_pending=0;ctrl_fn=NULL;
    last_clean=CLEAN_OFF;last_clean_rev=0;
}
static int fake_create(pthread_t *tid,const pthread_attr_t*a,void *(*fn)(void*),void *arg){
    (void)a;*tid=pthread_self();
    if(fn==clean_worker){clean_fn=fn;clean_arg=arg;clean_created++;}
    else{assert(fn==stop_worker);ctrl_fn=fn;ctrl_arg=arg;control_created++;}
    return 0;
}
static int fake_detach(pthread_t t){(void)t;return 0;}
static void pump_clean(void){assert(clean_fn);void *(*fn)(void*)=clean_fn;clean_fn=NULL;fn(clean_arg);}
static void pump_controls(void){assert(ctrl_fn);void *(*fn)(void*)=ctrl_fn;ctrl_fn=NULL;fn(ctrl_arg);}
static void save_settings(const char *clean) {
    char prev[32]="",schedule[80]="",origin[96]="";lc_snapshot before;
    if(read_snapshot(host,&before)){
        snprintf(prev,sizeof prev,"%s",before.result);
        snprintf(schedule,sizeof schedule,"%s",before.schedule);
        snprintf(origin,sizeof origin,"%s",before.origin);
        snprintf(saved_clean,sizeof saved_clean,"%s",clean_labels[before.clean]);
        clean_generation=before.clean_rev;
    }
    for(size_t i=0;i<CONTROL_COUNT;++i)if((saved_mask^mask)&(1u<<i))++generation[i];
    saved_mask=mask;
    if(strcmp(saved_clean,clean)){
        ++clean_generation;origin[0]=0;
        if(!strcmp(clean,"After Next Start"))
            snprintf(origin,sizeof origin,"00000000-0000-0000-0000-%012d:%d:%" PRId64,boot_generation,boot_generation,clean_generation);
    }
    snprintf(saved_clean,sizeof saved_clean,"%s",clean);
    FILE *f=fopen(cfgpath,"w");assert(f);
    for(size_t i=0;i<CONTROL_COUNT;++i)fprintf(f,"%s=%d\n#lc-rev.%s=%" PRId64 "\n",
        control_key(i),!!(mask&(1u<<i)),control_key(i),generation[i]);
    fprintf(f,"clean_request=%s\n#lc-rev.clean_request=%" PRId64 "\nother=keep\n",clean,clean_generation);
    if(*prev)fprintf(f,"%s=%s\n",clean_state_key,prev);
    if(*schedule)fprintf(f,"%s=%s\n",clean_schedule_key,schedule);
    if(*origin)fprintf(f,"#lc-clean-origin=%s\n",origin);
    assert(!fclose(f));
}
static void settings(const char *clean){save_settings(clean);}
static void save_controls(void){
    lc_snapshot before;assert(read_snapshot(host,&before));
    save_settings(clean_labels[before.clean]);
}
static int clean_choice(const tg_host *h){lc_snapshot snap;assert(read_snapshot(h,&snap));return snap.clean;}
static int cfg(const char *mod,const char *key,char *out,int n){(void)mod;(void)key;(void)out;(void)n;return -1;}
static int path_cb(int kind,const char *m,char *out,int cap){(void)m;if(kind==TG_PATH_KIND_RUN)return -1;assert(kind==TG_PATH_KIND_CONFIG);return config_unavailable?-1:snprintf(out,cap,"%s",cfgpath);}
static unsigned int fake_sleep(unsigned int s){
    now_ms+=1000*s;
    if(wait_stop>=0){running[wait_stop]=0;wait_stop=-1;}
    if(event_fn&&event_at<=now_ms){void(*fn)(void)=event_fn;event_fn=NULL;fn();}
    return 0;
}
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
    if(!strcmp(p,TG_PATH_BLACKBOX_BOOT_INDEX))return 10004;
    if(!strcmp(p,LC_BOOT_ID)){if(boot_id_unavailable){errno=EACCES;return -1;}return 10003;}
    for(int i=0;i<2;i++)if(!strcmp(p,kernel_targets[i].path))return 10000+i;
    if(!strcmp(p,"/proc/driver/icc"))return 10002;
    if(flags&O_CREAT){va_list v;va_start(v,flags);mode_t mode=va_arg(v,int);va_end(v);return open(p,flags,mode);}
    return open(p,flags);
}
static ssize_t fake_read(int fd,void *b,size_t n){
    if(fd<10000)return read(fd,b,n);
    if(fd==10004){char counter[32];int l=snprintf(counter,sizeof counter,"%d\n",boot_generation);assert(l>0&&(size_t)l<=n);memcpy(b,counter,(size_t)l);return l;}
    if(fd==10003){char id[64];int l=snprintf(id,sizeof id,"00000000-0000-0000-0000-%012d\n",boot_generation);assert(l>0&&(size_t)l<=n);memcpy(b,id,(size_t)l);return l;}
    const char *v=kv[fd-10000];
    size_t l=strlen(v);assert(l<=n);memcpy(b,v,l);return l;
}
static ssize_t fake_write(int fd,const void *b,size_t n){
    if(fd<10000)return write(fd,b,n);
    if(fd==10002){if(fail_trace_left>0){--fail_trace_left;errno=EIO;return -1;}assert(n==strlen("monitor stop")&&!memcmp(b,"monitor stop",n));icc_calls++;return n;}
    assert(fd==10000||fd==10001);assert(n==1&&!memcmp(b,"0",1));kv[fd-10000]=fd==10000?"0\n":"DISABLE\n";kernel_calls++;return n;
}
static int fake_close(int fd){return fd>=10000?0:close(fd);}
static int target_index(const char *v){for(size_t i=0;i<N;i++)if(!strcmp(v,targets[i].service))return i;return -1;}
int __system_property_set(const char *key,const char *val){
    int i=target_index(val);assert(i>=0);
    if(!strcmp(key,"ctl.stop")){
        stops[i]++;stop_at[i]=now_ms;
        if(i==reject_stop)return -1;
        if(fail_stop_left>0){--fail_stop_left;return -1;}
        if(i==unverified_stop)return 0;
        if(i==delayed_stop){wait_stop=i;delayed_stop=-1;}else running[i]=0;
        return 0;
    }
    assert(!strcmp(key,"ctl.start"));starts[i]++;start_at[i]=now_ms;
    if(i==reject_start)return -1;
    if(fail_start_left>0){--fail_start_left;return -1;}
    running[i]=1;return 0;
}
int __system_property_get(const char *key,char *out){
    if(!strcmp(key,"ro.product.device"))return sprintf(out,"%s",device_ok?"e3t_zv902":"other");
    assert(!strncmp(key,"init.svc.",9));int i=target_index(key+9);assert(i>=0);return sprintf(out,"%s",running[i]?"running":"stopped");
}
static void apply_now(void){for(size_t i=0;i<CONTROL_COUNT;++i)apply_control(host,i,!!(mask&(1u<<i)),NULL);}
static void controls_changed(void){save_controls();tg_mod_changed(TG_CHANGED_CONFIG);}
static void flip_back(void){mask=0;controls_changed();}
static void add_second(void){mask|=2;controls_changed();}
static void flip_on_again(void){mask=1;controls_changed();}
static void bounce_off_then_on(void){mask=0;controls_changed();event_in(500,flip_on_again);}
static void recover_with_suppression(void){config_unavailable=0;mask=1u<<target_index(LC_BB);save_controls();}
static void change_to_off(void){settings("Off");tg_mod_changed(TG_CHANGED_CONFIG);}
static void logger(char level,const char *component,const char *fmt,...){(void)level;(void)component;(void)fmt;}
int main(void){
    char dir[]="/tmp/lc060-fixture-XXXXXX";assert(mkdtemp(dir));assert(!chdir(dir));snprintf(cfgpath,sizeof cfgpath,"%s/settings",dir);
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
    new_boot();assert(!tg_mod_init(host));assert(control_created==1);pump_controls();
    assert(now_ms==BOOT_SETTLE_MS);
    int prior=stops[0];mask=1;controls_changed();
    event_in(500,flip_back);pump_controls();assert(running[0]&&stops[0]==prior&&!ctrl_pending);
    int64_t chosen=now_ms;
    mask=1;controls_changed();
    event_in(500,bounce_off_then_on);pump_controls();
    assert(event_fn&&running[0]);now_ms=event_at;void(*fn)(void)=event_fn;event_fn=NULL;fn();pump_controls();
    assert(!running[0]&&stops[0]==prior+1&&stop_at[0]==chosen+4000);
    mask=0;controls_changed();pump_controls();
    chosen=now_ms;
    mask=1;controls_changed();
    event_in(1000,add_second);pump_controls();
    assert(!running[0]&&!running[1]&&stop_at[0]==chosen+3000&&stop_at[1]==chosen+4000);
    chosen=now_ms;mask=0;controls_changed();pump_controls();
    assert(running[0]&&running[1]&&start_at[0]==chosen+3000&&start_at[1]==chosen+3000);
    puts("PASS independent 3-second stability windows, cancellation on return to applied state, exact stop/start delay.");
    /* Rejected starts/stops and trace writes must retry, then stop after a bound.
     * Failed operations are not reported as applied. */
    mask=1;fail_stop_left=1;prior=stops[0];controls_changed();pump_controls();
    assert(stops[0]==prior+2&&!running[0]&&(ctrl_known&ctrl_applied&1));
    mask=0;fail_start_left=1;prior=starts[0];controls_changed();pump_controls();
    assert(starts[0]==prior+2&&running[0]&&(ctrl_known&1)&&!(ctrl_applied&1));
    reject_stop=0;mask=1;prior=stops[0];controls_changed();pump_controls();
    assert(stops[0]==prior+MAX_ATTEMPTS&&running[0]&&!(ctrl_known&1)&&!ctrl_pending);
    reject_stop=-1;mask=0;controls_changed();pump_controls();
    mask=1u<<(N+2);fail_trace_left=1;prior=icc_calls;controls_changed();pump_controls();
    assert(icc_calls==prior+1&&!ctrl_pending&&(ctrl_known&ctrl_applied&mask));
    mask=0;controls_changed();pump_controls();
    /* A second service is cancelled while the first waits for init. */
    mask=3;controls_changed();prior=stops[1];delayed_stop=0;
    event_in(3500,flip_on_again);pump_controls();
    assert(!running[0]&&running[1]&&stops[1]==prior);
    mask=0;controls_changed();pump_controls();
    puts("PASS verified outcomes, bounded retry, superseded service stop, kernel retry.");
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==1);
    event_in(1000,change_to_off);pump_clean();assert(clean_choice(host)==CLEAN_OFF&&!clean_pending);
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);chosen=now_ms;pump_clean();
    assert(now_ms>=chosen+3000&&clean_choice(host)==CLEAN_OFF&&last_clean==CLEAN_OFF&&!clean_pending);
    settings("After Each Start");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==2);
    new_boot();assert(!tg_mod_init(host));pump_controls();assert(clean_created==3);
    chosen=now_ms;alternate_request=1;pump_clean();assert(now_ms==chosen+3100&&clean_choice(host)==CLEAN_OFF&&last_clean==CLEAN_OFF&&!clean_pending);
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==4);pump_clean();
    assert(clean_choice(host)==CLEAN_OFF&&last_clean==CLEAN_OFF);
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_created==5);pump_clean();
    assert(clean_choice(host)==CLEAN_OFF&&!clean_pending);
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();
    assert(!tg_mod_init(host));pump_controls();assert(clean_created==6);pump_clean();assert(clean_choice(host)==CLEAN_OFF);
    /* Hidden Off -> Now between loader callbacks must get a fresh deadline. */
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);chosen=now_ms;
    now_ms+=2500;settings("Off");settings("Now"); /* no callback */
    pump_clean();assert(now_ms>=chosen+5500&&clean_choice(host)==CLEAN_OFF);
    /* Hidden switch edits also cannot reuse old deadline. */
    mask=1;controls_changed();chosen=now_ms;
    now_ms+=2500;mask=0;save_controls();mask=1;save_controls(); /* no callback */
    pump_controls();assert(!running[0]&&stop_at[0]>=chosen+5500);
    mask=0;controls_changed();pump_controls();
    /* A stale revision must not consume a later request. Durable one-shot result. */
    settings("Now");lc_snapshot snap;assert(read_snapshot(host,&snap));uint64_t stale=snap.clean_rev;
    settings("Off");settings("Now");
    assert(!record_cleanup(host,CLEAN_NOW,stale,1,NULL,"prepared"));
    assert(read_snapshot(host,&snap)&&snap.clean==CLEAN_NOW);
    assert(record_cleanup(host,CLEAN_NOW,snap.clean_rev,1,NULL,"prepared"));
    assert(read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&!strcmp(snap.result,"prepared"));
    new_boot();assert(!tg_mod_init(host));pump_controls();
    assert(read_snapshot(host,&snap)&&!strcmp(snap.result,"interrupted-before-delete"));
    assert(record_cleanup(host,-1,0,0,"interrupted-before-delete","deleting"));
    new_boot();assert(!tg_mod_init(host));pump_controls();
    assert(read_snapshot(host,&snap)&&!strcmp(snap.result,"interrupted-deleting"));
    assert(record_cleanup(host,-1,0,0,"interrupted-deleting","indexes"));
    new_boot();assert(!tg_mod_init(host));pump_controls();
    assert(read_snapshot(host,&snap)&&!strcmp(snap.result,"interrupted-indexes"));
    /* Cleanup's failed restore is retried by the regular worker, only if owned. */
    int bb=target_index(LC_BB);assert(bb>=0);running[bb]=0;assert(mark_owner(LC_BB));
    prior=starts[bb];retry_cleanup_restore(host);pump_controls();
    assert(running[bb]&&starts[bb]==prior+1&&!owned(LC_BB));
    /* Stop accepted but never verified: cleanup must not restart Blackbox. */
    unsigned bb_bit=1u<<bb;
    unverified_stop=bb;mask=bb_bit;prior=stops[bb];controls_changed();pump_controls();
    assert(stops[bb]==prior+MAX_ATTEMPTS&&owned(LC_BB)&&!(ctrl_known&bb_bit)&&!ctrl_pending);
    unverified_stop=-1;running[bb]=0;prior=starts[bb];
    assert(!clean_blackbox(host)); /* nonexistent fixture: exercises the done path */
    retry_cleanup_restore(host);
    assert(starts[bb]==prior&&!running[bb]&&owned(LC_BB)&&!ctrl_pending);
    mask=0;chosen=now_ms;controls_changed();pump_controls();
    assert(running[bb]&&starts[bb]==prior+1&&start_at[bb]>=chosen+STABLE_MS&&!owned(LC_BB));
    /* A saved ON that the loader has not sampled also suppresses restoration. */
    running[bb]=0;assert(mark_owner(LC_BB));prior=starts[bb];
    mask=bb_bit;save_controls();assert(!(ctrl_wanted&bb_bit));
    assert(restore_cleanup_blackbox(host)&&starts[bb]==prior&&owned(LC_BB));
    retry_cleanup_restore(host);
    /* A hidden OFF must not bypass the ordinary debounce interval. */
    mask=0;save_controls();chosen=now_ms;
    assert(restore_cleanup_blackbox(host)&&starts[bb]==prior&&owned(LC_BB));
    retry_cleanup_restore(host);pump_controls();
    assert(running[bb]&&starts[bb]==prior+1&&start_at[bb]>=chosen+STABLE_MS&&!owned(LC_BB));
    /* A failed config read during cleanup and retry scheduling must not lose
     * the recovery obligation, or use stale settings to issue ctl.start. */
    running[bb]=0;assert(mark_owner(LC_BB));prior=starts[bb];
    config_unavailable=1;
    assert(!restore_cleanup_blackbox(host));
    chosen=now_ms;retry_cleanup_restore(host);
    event_in(RETRY_MS+500,config_recovers);pump_controls();
    assert(running[bb]&&starts[bb]==prior+1&&start_at[bb]>=chosen+2*RETRY_MS&&!owned(LC_BB));
    running[bb]=0;assert(mark_owner(LC_BB));prior=starts[bb];
    config_unavailable=1;retry_cleanup_restore(host);
    event_in(RETRY_MS+500,recover_with_suppression);pump_controls();
    assert(!running[bb]&&starts[bb]==prior&&owned(LC_BB));
    mask=0;controls_changed();pump_controls();
    assert(running[bb]&&starts[bb]==prior+1&&!owned(LC_BB));
    running[bb]=0;assert(mark_owner(LC_BB));prior=starts[bb];
    config_unavailable=1;chosen=now_ms;retry_cleanup_restore(host);
    event_in(MAX_ATTEMPTS*RETRY_MS+RESTORE_READ_RETRY_MS-500,config_recovers);
    pump_controls();
    assert(start_at[bb]>=chosen+MAX_ATTEMPTS*RETRY_MS+RESTORE_READ_RETRY_MS&&
           running[bb]&&starts[bb]==prior+1&&!owned(LC_BB));
    puts("PASS bounded config-read recovery, live suppression check, no start during unreadable config.");
    /* Reconstruct only the claimed scheduled request within the same boot.
     * A later boot must cancel a missed one-shot, not delete newer sessions. */
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();
    assert(!tg_mod_init(host));assert(read_snapshot(host,&snap)&&!strcmp(snap.result,"waiting"));
    now_ms+=4000;restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_fn);pump_clean();
    assert(read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&strcmp(snap.result,"waiting"));
    int count=clean_created;restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_created==count);
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();
    assert(!tg_mod_init(host));assert(clean_fn);
    restart_ui();new_boot();count=clean_created;assert(!tg_mod_init(host));pump_controls();
    assert(clean_created==count&&read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&!strcmp(snap.result,"cancelled-missed-boot"));
    settings("After Each Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();
    assert(!tg_mod_init(host));restart_ui();assert(!tg_mod_init(host));pump_controls();pump_clean();
    count=clean_created;restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_created==count);
    new_boot();restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_created==count+1);pump_clean();
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);
    restart_ui();count=clean_created;assert(!tg_mod_init(host));pump_controls();assert(clean_created==count);
    new_boot();restart_ui();assert(!tg_mod_init(host));assert(clean_fn);
    /* A new revision saved after the claim must wait for the next boot. */
    settings("Off");settings("After Next Start");restart_ui();count=clean_created;
    assert(!tg_mod_init(host));pump_controls();assert(clean_created==count&&clean_choice(host)==CLEAN_NEXT);
    new_boot();restart_ui();assert(!tg_mod_init(host));pump_controls();pump_clean();
    assert(clean_choice(host)==CLEAN_OFF);
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();restart_ui();count=clean_created;
    boot_id_unavailable=1;assert(!tg_mod_init(host));pump_controls();
    assert(clean_created==count&&read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&!strcmp(snap.result,"cancelled-no-boot-id"));
    boot_id_unavailable=0;restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_created==count);
    /* A boot entirely missed by the loader must never execute a one-shot. */
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();restart_ui();config_unavailable=1;
    count=clean_created;assert(!tg_mod_init(host)&&clean_created==count);
    config_unavailable=0;new_boot();restart_ui();assert(!tg_mod_init(host));pump_controls();
    assert(clean_created==count&&read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&!strcmp(snap.result,"cancelled-missed-boot"));
    /* The intended boot reads the request but cannot persist the waiting claim. */
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();restart_ui();
    assert(!unlink(".lock")&&!mkdir(".lock",0700));
    count=clean_created;assert(!tg_mod_init(host)&&clean_created==count);
    /* Remove the forced lock failure before pumping the control worker. */
    assert(!rmdir(".lock"));pump_controls();
    new_boot();restart_ui();assert(!tg_mod_init(host));pump_controls();
    assert(clean_created==count&&read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&!strcmp(snap.result,"cancelled-missed-boot"));
    /* Selecting during a boot whose initial read failed still waits for the next boot. */
    new_boot();restart_ui();config_unavailable=1;assert(!tg_mod_init(host));config_unavailable=0;
    settings("After Next Start");tg_mod_changed(TG_CHANGED_CONFIG);restart_ui();
    assert(!tg_mod_init(host));pump_controls();assert(clean_created==count&&clean_choice(host)==CLEAN_NEXT);
    new_boot();restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_fn);pump_clean();
    assert(clean_choice(host)==CLEAN_OFF);
    /* An unreadable startup cannot distinguish an existing recurring request
     * from a newly selected one. Fail closed for this boot and resume next boot. */
    settings("After Each Start");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();restart_ui();
    config_unavailable=1;count=clean_created;assert(!tg_mod_init(host));
    config_unavailable=0;tg_mod_changed(TG_CHANGED_CONFIG);if(ctrl_fn)pump_controls();
    restart_ui();assert(!tg_mod_init(host));pump_controls();
    assert(clean_created==count&&clean_choice(host)==CLEAN_EACH);
    new_boot();restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_created==count+1);pump_clean();
    settings("Off");tg_mod_changed(TG_CHANGED_CONFIG);new_boot();restart_ui();
    config_unavailable=1;count=clean_created;assert(!tg_mod_init(host));
    config_unavailable=0;settings("After Each Start");tg_mod_changed(TG_CHANGED_CONFIG);if(ctrl_fn)pump_controls();
    restart_ui();assert(!tg_mod_init(host));pump_controls();
    assert(clean_created==count&&clean_choice(host)==CLEAN_EACH);
    new_boot();restart_ui();assert(!tg_mod_init(host));pump_controls();assert(clean_created==count+1);pump_clean();
    settings("Off");tg_mod_changed(TG_CHANGED_CONFIG);
    puts("PASS unreadable startup skips unclaimed recurring cleanup, including newly selected requests; next boot resumes.");
    /* A Now abandoned during the debounce is cancelled, not replayed. */
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_fn);
    restart_ui();count=clean_created;assert(!tg_mod_init(host));pump_controls();
    assert(clean_created==count&&read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&!strcmp(snap.result,"cancelled-on-restart"));
    settings("Now");tg_mod_changed(TG_CHANGED_CONFIG);assert(clean_fn);
    config_unavailable=1;event_in(STABLE_MS+500,config_recovers);pump_clean();
    assert(read_snapshot(host,&snap)&&snap.clean==CLEAN_OFF&&!strcmp(snap.result,"cancelled-preflight"));
    puts("PASS abandoned Now cancels after read recovery; no destructive replay.");
    puts("PASS scheduled cleanup resumes on same-boot UI restart, cancels missed one-shot (including failed initial read), preserves new revisions and once-per-boot execution.");
    puts("PASS cleanup preserves requested Blackbox suppression after unverified stops and hidden edits; OFF remains debounced.");
    puts("PASS unseen edits, request revision guard, durable interruption state, cleanup restore retry.");
    lc_file config;assert(lc_read(cfgpath,&config)&&strstr(config.p,"other=keep"));lc_free(&config);
    puts("PASS cleanup debounce, cancellation, pending Now replacement, repeated Now, next start consumption.");
    unlink(cfgpath);unlink(".lock");unlink(LC_BOOT_MARKER);assert(!chdir("/"));assert(!rmdir(dir));
}
