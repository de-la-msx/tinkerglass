/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "tg.h"
#include "tg_contract.h"
#include <sys/file.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <sys/system_properties.h>
#include <unistd.h>

TG_MOD("msx_logcontrol");

static const struct { const char *service; const char *setting; } targets[] = {
    {"dji_camera3", "disable_service_camera"},
    {"interconnect_service", "disable_service_interconnect"},
    {"dji_gfsk_agent", "disable_service_gfsk"},
    {"dji_dsp", "disable_service_dsp"},
    {"dji_upgrade", "disable_service_upgrade"},
    {"dji_sys", "disable_service_system"},
    {"dji_blackbox_v2", "disable_log_blackbox"},
    {"dji_sdrs_agent", "disable_log_sdr"},
    {"sys_perf_log", "disable_log_performance"},
    {"system_log", "disable_log_system"},
    {"logd", "disable_log_android"},
    {"kernel_log", "disable_log_kernel"},
    {"cam_logcat", "disable_log_camera"},
    {"upgrade_log", "disable_log_upgrade"},
};

static int on(const tg_host *h, const char *key) {
    char value[8] = {0};
    return h->cfg_get(NULL, key, value, sizeof value) > 0 && (!strcmp(value,"1")||!strcmp(value,"true"));
}

/* The e3t/zv902 paths and exact zero values were verified on firmware 01.00.1600.
 * DJI sys_perf_exit also writes these values. ICC stop was separately verified. Do not touch cpumon/act. */
static const struct { const char *setting, *path, *label, *running, *off; } kernel_targets[] = {
    {"disable_log_ktop", "/sys/kernel/debug/cpumon/ktop_enable", "KTOP", "1", "0"},
    {"disable_log_ddr", "/sys/devices/platform/soc/f8100000.apb/f5f0f000.ddr_trace/status", "DDR trace", "ENABLE", "DISABLE"},
};

static int read_switch(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n;
    do { n = read(fd, out, cap - 1); } while (n < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (n <= 0) { errno = n < 0 ? saved : EIO; return -1; }
    out[n] = '\0';
    while (n > 0 && isspace((unsigned char)out[n-1])) out[--n] = '\0';
    return 0;
}

/* LogControl: conservative maintenance, independent of individual service controls.
 * Remove only old sessions after stopping Blackbox and checking known open
 * references. Never delete shared logs, the active session, firmware or counters. */
#include <dirent.h>
#include <stddef.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <stdint.h>

#define LC_CAP (2U * 1024U * 1024U)
#ifndef LC_ROOT
#define LC_ROOT "/blackbox"
#endif
#define LC_BB "dji_blackbox_v2"
static pthread_mutex_t maintenance_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct { char *p; size_t n; struct stat st; } lc_file;
static void lc_free(lc_file *f) { free(f->p); f->p=NULL; }
static int lc_read(const char *path, lc_file *f) {
    memset(f,0,sizeof *f);
    FILE *in=fopen(path,"rb");
    if (!in) return 0;
    struct stat s;
    if (fstat(fileno(in),&s) || !S_ISREG(s.st_mode) || s.st_size<0 ||
        (uint64_t)s.st_size>LC_CAP) { fclose(in); return 0; }
    size_t cap=(size_t)s.st_size+1;
    char *p=malloc(cap);
    if (!p) { fclose(in); return 0; }
    size_t n=fread(p,1,cap-1,in);
    int ok=!ferror(in)&&n==cap-1&&fgetc(in)==EOF;
    fclose(in);
    if (!ok) { free(p); return 0; }
    p[n]=0; f->p=p; f->n=n; f->st=s;
    return 1;
}
static int lc_unchanged(const char *path,const lc_file *f) {
    struct stat s;
    return !lstat(path,&s)&&S_ISREG(s.st_mode)&&s.st_dev==f->st.st_dev&&
        s.st_ino==f->st.st_ino&&s.st_size==f->st.st_size&&
        s.st_mtim.tv_sec==f->st.st_mtim.tv_sec&&s.st_mtim.tv_nsec==f->st.st_mtim.tv_nsec;
}
static int lc_replace(const char *path,const lc_file *original,const char *p,size_t n) {
    char tmp[PATH_MAX];
    if (snprintf(tmp,sizeof tmp,"%s.lc-XXXXXX",path)>=(int)sizeof tmp) return 0;
    if (!lc_unchanged(path,original)) return 0;
    int fd=mkstemp(tmp);
    if (fd<0) return 0;
    struct stat s;
    int ok=!fstat(fd,&s);
    if (ok&&(s.st_uid!=original->st.st_uid||s.st_gid!=original->st.st_gid))
        ok=!fchown(fd,original->st.st_uid,original->st.st_gid);
    if (ok) ok=!fchmod(fd,original->st.st_mode&0777);
    FILE *out=fdopen(fd,"wb");
    if (!out) { close(fd); unlink(tmp); return 0; }
    if (ok) ok=fwrite(p,1,n,out)==n&&!fflush(out)&&!fsync(fd);
    if (fclose(out)) ok=0;
    if (ok) ok=lc_unchanged(path,original)&&!rename(tmp,path);
    if (!ok) unlink(tmp);
    return ok;
}
/* Own config, exact key/value only. Keep all other settings byte-for-byte. */
static int lc_cfg_replace(const tg_host *h,const char *key,const char *from,const char *to) {
    char path[PATH_MAX]={0}, lock[PATH_MAX];
    if (!h->path||h->path(TG_PATH_KIND_CONFIG,NULL,path,sizeof path)<=0) return 0;
    char *slash=strrchr(path,'/');
    if(!slash||snprintf(lock,sizeof lock,"%.*s/.lock",(int)(slash-path),path)>=(int)sizeof lock)return 0;
    int fd=open(lock,O_RDONLY|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0644);
    if(fd<0)return 0;
    if(flock(fd,LOCK_EX)){close(fd);return 0;}
    lc_file f;
    if (!lc_read(path,&f)){close(fd);return 0;}
    const char *hit=NULL,*end=NULL,*p=f.p;
    size_t k=strlen(key), matches=0;
    while (*p) {
        const char *e=strchr(p,'\n'); if (!e) e=p+strlen(p);
        if ((size_t)(e-p)>k&&!memcmp(p,key,k)&&p[k]=='=') {
            const char *v=p+k+1,*z=e;
            if (z>v&&z[-1]=='\r') --z;
            if ((size_t)(z-v)==strlen(from)&&!memcmp(v,from,z-v)) { hit=v;end=z; }
            ++matches;
        }
        p=*e?e+1:e;
    }
    int ok=0;
    if (matches==1&&hit) {
        size_t n=(hit-f.p)+strlen(to)+(f.p+f.n-end);
        char *buf=malloc(n+1);
        if (buf) {
            size_t prefix=hit-f.p;
            memcpy(buf,f.p,prefix); memcpy(buf+prefix,to,strlen(to));
            memcpy(buf+prefix+strlen(to),end,f.p+f.n-end);
            ok=lc_replace(path,&f,buf,n);
            free(buf);
        }
    }
    lc_free(&f); close(fd); return ok;
}

/* Small bounded JSON reader. Only top-level array objects are edited; all
 * other JSON members are copied unchanged. Reject malformed/unknown layouts. */
typedef struct { const char *a,*b; } js;
static const char *jws(const char *p,const char *end) { while(p<end&&isspace((unsigned char)*p)) ++p;return p; }
static const char *jstr(const char *p,const char *end) {
    if(p>=end||*p++!='"') return NULL;
    while(p<end) {
        unsigned char c=*p++;
        if(c=='"') return p;
        if(c<32) return NULL;
        if(c=='\\') {
            if(p>=end) return NULL;
            char q=*p++;
            if(q=='u') { for(int i=0;i<4;i++) if(p>=end||!isxdigit((unsigned char)*p++)) return NULL; }
            else if(!strchr("\"\\/bfnrt",q)) return NULL;
        }
    }
    return NULL;
}
static const char *jval(const char *p,const char *end,int depth) {
    p=jws(p,end); if(p>=end||depth>32)return NULL;
    if(*p=='"')return jstr(p,end);
    if(*p=='{'||*p=='[') {
        int obj=*p=='{'; char close=obj?'}':']'; ++p; p=jws(p,end);
        if(p<end&&*p==close)return p+1;
        for(;;) {
            if(obj) { p=jstr(p,end);if(!p)return NULL;p=jws(p,end);if(p>=end||*p++!=':')return NULL; }
            p=jval(p,end,depth+1);if(!p)return NULL;p=jws(p,end);
            if(p>=end)return NULL;
            if(*p==close)return p+1;
            if(*p++!=',')return NULL;
            p=jws(p,end);
        }
    }
    if(end-p>=4&&(!memcmp(p,"true",4)||!memcmp(p,"null",4)))return p+4;
    if(end-p>=5&&!memcmp(p,"false",5))return p+5;
    if(*p=='-')++p;
    if(p>=end||!isdigit((unsigned char)*p))return NULL;
    if(*p=='0')++p;else while(p<end&&isdigit((unsigned char)*p))++p;
    if(p<end&&*p=='.'){++p;if(p>=end||!isdigit((unsigned char)*p))return NULL;while(p<end&&isdigit((unsigned char)*p))++p;}
    if(p<end&&(*p=='e'||*p=='E')){++p;if(p<end&&(*p=='+'||*p=='-'))++p;if(p>=end||!isdigit((unsigned char)*p))return NULL;while(p<end&&isdigit((unsigned char)*p))++p;}
    return p;
}
static int jeq(js s,const char *str) {
    size_t n=strlen(str);return s.b-s.a==(ptrdiff_t)(n+2)&&*s.a=='"'&&!memcmp(s.a+1,str,n)&&s.b[-1]=='"';
}
static js jmember(js obj,const char *name) {
    const char *p=jws(obj.a,obj.b);js none={0};
    if(p>=obj.b||*p++!='{')return none;
    for(;;) {
        p=jws(p,obj.b);if(p>=obj.b||*p=='}')return none;
        const char *e=jstr(p,obj.b);if(!e)return none;js k={p,e};
        p=jws(e,obj.b);if(p>=obj.b||*p++!=':')return none;
        p=jws(p,obj.b);e=jval(p,obj.b,0);if(!e)return none;
        if(jeq(k,name))return (js){p,e};
        p=jws(e,obj.b);if(p>=obj.b||*p++!=',')return none;
    }
}
static int jnum(js s,int *out) {
    if(!s.a||s.a==s.b)return 0;
    unsigned n=0;
    for(const char *p=s.a;p<s.b;p++) {
        if(!isdigit((unsigned char)*p)||n>214748364U)return 0;
        n=n*10U+(unsigned)(*p-'0');if(n>2147483647U)return 0;
    }
    *out=(int)n;return 1;
}
static int jnext(js arr,const char **cursor,js *v) {
    const char *p=*cursor?*cursor:arr.a+1;p=jws(p,arr.b);
    if(p<arr.b&&*p==']')return 0;
    if(p>=arr.b)return -1;
    const char *e=jval(p,arr.b,0);if(!e)return -1;
    *v=(js){p,e};p=jws(e,arr.b);
    if(p>=arr.b||(*p!=','&&*p!=']'))return -1;
    *cursor=*p==','?p+1:p;return 1;
}
static js jarray(lc_file *f,const char *name) {
    js none={0};const char *e=jval(f->p,f->p+f->n,0);
    if(!e||jws(e,f->p+f->n)!=f->p+f->n)return none;
    js a=jmember((js){f->p,e},name);
    return a.a&&*a.a=='['?a:none;
}
typedef struct {int ids[4096];size_t n;int latest;} lc_plan;
static int old_id(const lc_plan *plan,int id) {
    for(size_t i=0;i<plan->n;i++)if(plan->ids[i]==id)return 1;
    return 0;
}
static int old_ref(js obj,const char *key,const lc_plan *plan) {
    js s=jmember(obj,key);if(!s.a)return 0;
    if(*s.a=='[') {
        const char *p=NULL;js v;int r;
        while((r=jnext(s,&p,&v))>0){int id;if(!jnum(v,&id)||old_id(plan,id))return 1;}
        return r<0;
    }
    int id;return !jnum(s,&id)||old_id(plan,id);
}
static int flight_name(const char *s) {
    if(strlen(s)!=10||memcmp(s,"flight",6))return 0;
    for(int i=6;i<10;i++)if(!isdigit((unsigned char)s[i]))return 0;
    return atoi(s+6);
}
static int flight_path(js s) {
    const char prefix[]=LC_ROOT "/";
    if(!s.a||*s.a!='"'||s.b-s.a< (ptrdiff_t)(sizeof prefix+11) ||
       memcmp(s.a+1,prefix,sizeof prefix-1))return 0;
    const char *p=s.a+sizeof prefix;
    if(p[10]!='/')return 0;
    char name[11];memcpy(name,p,10);name[10]=0;return flight_name(name);
}
static int build_indexes(lc_file *boot,lc_file *logs,lc_plan *plan,char **bout,char **lout) {
    js ba=jarray(boot,"boot_list"),la=jarray(logs,"log_list"),obj;
    if(!ba.a||!la.a)return 0;
    const char *p=NULL;int r,id,fl;
    while((r=jnext(ba,&p,&obj))>0) {
        if(!jnum(jmember(obj,"boot_index"),&id)||!jnum(jmember(obj,"latest_flight"),&fl))return 0;
        if(id<=0)return 0;
        if(fl>0&&fl<plan->latest) {
            if(plan->n==sizeof plan->ids/sizeof plan->ids[0])return 0;
            plan->ids[plan->n++]=id;
        }
    }
    if(r<0)return 0;
    for(int i=0;i<2;i++) {
        lc_file *f=i?logs:boot;js a=i?la:ba;
        char *b=malloc(f->n+1);if(!b)return 0;
        if(i)*lout=b;else *bout=b;
        size_t n=(size_t)(a.a-f->p)+1;memcpy(b,f->p,n);
        p=NULL;int kept=0;
        while((r=jnext(a,&p,&obj))>0) {
            if(!jnum(jmember(obj,"boot_index"),&id))return 0;
            int remove=old_id(plan,id);
            if(i) {
                fl=flight_path(jmember(obj,"path"));
                if(remove&&(!fl||fl>=plan->latest))return 0;
                if(fl>0&&fl<plan->latest)remove=1;
                if(!remove&&old_ref(obj,"trigger_index",plan))return 0;
            } else if(!remove&&(old_ref(obj,"boot_index_sync",plan)||old_ref(obj,"export_boot_index",plan)))return 0;
            if(remove)continue;
            if(kept++)b[n++]=',';
            size_t z=obj.b-obj.a;memcpy(b+n,obj.a,z);n+=z;
        }
        if(r<0)return 0;
        size_t tail=f->p+f->n-(a.b-1);memcpy(b+n,a.b-1,tail);b[n+tail]=0;
    }
    return 1;
}

typedef struct {char **v;size_t n;} lc_fds;
static void free_fds(lc_fds *f){for(size_t i=0;i<f->n;i++)free(f->v[i]);free(f->v);}
static int numeric(const char *p){if(!*p)return 0;for(;*p;p++)if(!isdigit((unsigned char)*p))return 0;return 1;}
static struct dirent *lc_next_dir(DIR *dir,int *ok) {
    errno=0;
    struct dirent *e=readdir(dir);
    if(!e&&errno)*ok=0;
    return e;
}
static int scan_fds(lc_fds *f) {
    DIR *proc=opendir("/proc");if(!proc)return 0;struct dirent *pid;int ok=1;
    while(ok&&(pid=lc_next_dir(proc,&ok))) {
        if(!numeric(pid->d_name))continue;
        char dir[PATH_MAX];snprintf(dir,sizeof dir,"/proc/%s/fd",pid->d_name);
        DIR *d=opendir(dir);
        if(!d){if(errno!=ENOENT&&errno!=ESRCH)ok=0;continue;}
        struct dirent *e;
        while(ok&&(e=lc_next_dir(d,&ok))) {
            if(!numeric(e->d_name))continue;
            char link[PATH_MAX],out[PATH_MAX];int z=snprintf(link,sizeof link,"%s/%s",dir,e->d_name);
            if(z<0||z>=(int)sizeof link){ok=0;break;}
            ssize_t n=readlink(link,out,sizeof out-1);
            if(n<0){if(errno!=ENOENT&&errno!=ESRCH)ok=0;continue;}
            if(n==(ssize_t)sizeof out-1){ok=0;break;}
            out[n]=0;
            if(strncmp(out,LC_ROOT "/",sizeof(LC_ROOT))!=0)continue;
            if(f->n>=8192){ok=0;break;}
            char **v=realloc(f->v,(f->n+1)*sizeof *v);
            if(!v){ok=0;break;}f->v=v;
            if(!(f->v[f->n]=strdup(out))){ok=0;break;}++f->n;
        }
        closedir(d);
    }
    closedir(proc);return ok;
}
static int open_tree(const lc_fds *f,const char *path,int tree) {
    size_t n=strlen(path);
    for(size_t i=0;i<f->n;i++)if(!strncmp(f->v[i],path,n)&&
        (!f->v[i][n]||(tree&&f->v[i][n]=='/')||!strcmp(f->v[i]+n," (deleted)")))return 1;
    return 0;
}
/* Only obsolete Blackbox session trees are eligible. No deletion of shared
 * system/camera logs: their writers cannot be excluded by an FD snapshot. */
static int clean_tree(const char *path,dev_t dev,const lc_fds *fds,int depth) {
    struct stat s;
    if(depth>20||lstat(path,&s)||s.st_dev!=dev)return 0;
    if(!S_ISDIR(s.st_mode)) return !open_tree(fds,path,0)&&!unlink(path);
    DIR *d=opendir(path);if(!d)return 0;struct dirent *e;int ok=1;
    while(ok&&(e=lc_next_dir(d,&ok))) {
        if(!strcmp(e->d_name,".")||!strcmp(e->d_name,".."))continue;
        char child[PATH_MAX];int n=snprintf(child,sizeof child,"%s/%s",path,e->d_name);
        if(n<0||n>=(int)sizeof child||!clean_tree(child,dev,fds,depth+1))ok=0;
    }
    closedir(d);if(ok)ok=!rmdir(path);return ok;
}
static int latest_flight(void) {
    char v[32];if(read_switch(LC_ROOT "/flight_latest",v,sizeof v)<0||!numeric(v))return 0;
    long n=strtol(v,NULL,10);return n>0&&n<=9999?(int)n:0;
}
#ifndef LC_OWNER_PREFIX
#define LC_OWNER_PREFIX "/tmp/msx-lc050-owner-"
#endif
static void service_state(const char *service,char *out) {
    char key[96];snprintf(key,sizeof key,"init.svc.%s",service);
    out[0]=0;__system_property_get(key,out);
}
static int wait_service(const char *service,const char *want) {
    char state[PROP_VALUE_MAX];
    for(int i=0;i<8;i++){service_state(service,state);if(!strcmp(state,want))return 1;sleep(1);}
    service_state(service,state);return !strcmp(state,want);
}
static int owner_path(const char *service,char *path,size_t cap) {
    int n=snprintf(path,cap,LC_OWNER_PREFIX "%s",service);
    return n>0&&(size_t)n<cap;
}
static int owned(const char *service) {
    char path[PATH_MAX];struct stat st;
    return owner_path(service,path,sizeof path)&&!lstat(path,&st)&&S_ISREG(st.st_mode)&&st.st_uid==getuid();
}
static int mark_owner(const char *service) {
    char path[PATH_MAX];
    if(!owner_path(service,path,sizeof path))return 0;
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return errno==EEXIST&&owned(service);
    close(fd);return 1;
}
static void unmark_owner(const char *service) {
    char path[PATH_MAX];if(owner_path(service,path,sizeof path))unlink(path);
}
static int stop_owned(const tg_host *h,const char *service) {
    char state[PROP_VALUE_MAX];service_state(service,state);
    if(!strcmp(state,"stopped"))return 1;
    if(strcmp(state,"running")&&strcmp(state,"restarting")) {
        TG_LOG(h,TG_WARN,"%s: unknown state %s; no stop",service,state);return 0;
    }
    int was=owned(service);
    if(!mark_owner(service)){TG_LOG(h,TG_WARN,"%s: cannot record ownership; no stop",service);return 0;}
    if(__system_property_set("ctl.stop",service)){
        if(!was)unmark_owner(service);
        TG_LOG(h,TG_WARN,"%s: stop rejected",service);return 0;
    }
    int ok=wait_service(service,"stopped");
    TG_LOG(h,ok?TG_INFO:TG_WARN,"%s: %s",service,ok?"verified stopped":"stop not verified");
    return ok;
}
static int restore_owned(const tg_host *h,const char *service) {
    if(!owned(service))return 1;
    char state[PROP_VALUE_MAX];service_state(service,state);
    int ok=!strcmp(state,"running");
    if(!ok)ok=!__system_property_set("ctl.start",service)&&wait_service(service,"running");
    if(ok)unmark_owner(service);
    TG_LOG(h,ok?TG_INFO:TG_WARN,"%s: %s",service,ok?"verified running":"restore pending; power-cycle if needed");
    return ok;
}
static int blackbox_suppressed(void);
static int clean_blackbox(const tg_host *h) {
    char device[PROP_VALUE_MAX]={0},before[PROP_VALUE_MAX]={0},state[PROP_VALUE_MAX]={0};
    __system_property_get("ro.product.device",device);
    if(strcmp(device,"e3t_zv902"))return 0;
    __system_property_get("init.svc." LC_BB,before);
    int stopped=!strcmp(before,"stopped"),restart=!strcmp(before,"running");
    if(!stopped&&!restart){TG_LOG(h,TG_WARN,"Cleanup refused: blackbox state %s",before);return 0;}
    int ok=0,stopped_by_us=0;lc_file boot={0},logs={0};char *b=NULL,*l=NULL;lc_fds fds={0};
    lc_plan *plan=calloc(1,sizeof *plan);if(!plan)return 0;
    if(restart){
        stopped_by_us=1;
        if(!stop_owned(h,LC_BB))goto done;
    }
    plan->latest=latest_flight();if(!plan->latest)goto done;
    struct stat root,active,fsroot;
    char path[PATH_MAX];
    snprintf(path,sizeof path,LC_ROOT "/flight%04d",plan->latest);
    if(lstat(LC_ROOT,&root)||lstat("/",&fsroot)||root.st_dev==fsroot.st_dev||lstat(path,&active)||!S_ISDIR(active.st_mode)||active.st_dev!=root.st_dev)goto done;
    if(!lc_read(LC_ROOT "/info/boot_list.json",&boot)||!lc_read(LC_ROOT "/info/log_list.json",&logs)||
       !build_indexes(&boot,&logs,plan,&b,&l)) { TG_LOG(h,TG_WARN,"Cleanup refused: unexpected index layout or retained references");goto done; }
    if(!scan_fds(&fds)){TG_LOG(h,TG_WARN,"Cleanup refused: incomplete open-file scan");goto done;}
    DIR *d=opendir(LC_ROOT);if(!d)goto done;struct dirent *e;
    /* Preflight every earlier flight before deleting anything. */
    ok=1;
    while((e=lc_next_dir(d,&ok))) {
        int n=flight_name(e->d_name);if(!n||n>=plan->latest)continue;
        snprintf(path,sizeof path,LC_ROOT "/%s",e->d_name);
        struct stat s;
        if(lstat(path,&s)||!S_ISDIR(s.st_mode)||s.st_dev!=root.st_dev||open_tree(&fds,path,1)){ok=0;break;}
    }
    if(latest_flight()!=plan->latest||!lc_unchanged(LC_ROOT "/info/boot_list.json",&boot)||
        !lc_unchanged(LC_ROOT "/info/log_list.json",&logs))ok=0;
    rewinddir(d);
    while(ok&&(e=lc_next_dir(d,&ok))) {
        int n=flight_name(e->d_name);if(!n||n>=plan->latest)continue;
        snprintf(path,sizeof path,LC_ROOT "/%s",e->d_name);
        __system_property_get("init.svc." LC_BB,state);
        if(strcmp(state,"stopped")||latest_flight()!=plan->latest){ok=0;break;}
        if(!clean_tree(path,root.st_dev,&fds,0))ok=0;
    }
    if(ok) {
        rewinddir(d);
        while((e=lc_next_dir(d,&ok))) {
            int n=flight_name(e->d_name);
            if(n>0&&n<plan->latest){ok=0;break;}
        }
    }
    closedir(d);
    if(!ok)goto done;
    /* Files first: an interrupted operation may leave stale index entries,
     * but must never reference a different or active flight by renumbering. */
    if(strcmp(l,logs.p)&&!lc_replace(LC_ROOT "/info/log_list.json",&logs,l,strlen(l)))ok=0;
    if(ok&&strcmp(b,boot.p)&&!lc_replace(LC_ROOT "/info/boot_list.json",&boot,b,strlen(b)))ok=0;
    if(!ok)goto done;
    sync();
done:
    if((stopped_by_us||owned(LC_BB))&&!blackbox_suppressed())
        if(!restore_owned(h,LC_BB))ok=0;
    TG_LOG(h,ok?TG_INFO:TG_WARN,"Clean All Logs: %s; preserved active flight %04d",ok?"old sessions cleaned":"incomplete or refused",plan->latest);
    free_fds(&fds);lc_free(&boot);lc_free(&logs);free(b);free(l);free(plan);
    return ok;
}

static int stop_kernel_switch(const tg_host *h, size_t i) {
    const char *path = kernel_targets[i].path, *label = kernel_targets[i].label;
    char value[64];
    if (read_switch(path, value, sizeof value) < 0) {
        TG_LOG(h, TG_WARN, "%s: read failed (%s); no write", label, strerror(errno));
        return 0;
    }
    if (!strcmp(value, kernel_targets[i].off)) {
        TG_LOG(h, TG_INFO, "%s: already off", label);
        return 1;
    }
    if (strcmp(value, kernel_targets[i].running)) {
        TG_LOG(h, TG_WARN, "%s: unexpected value '%s'; no write", label, value);
        return 0;
    }
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        TG_LOG(h, TG_WARN, "%s: open for write failed (%s)", label, strerror(errno));
        return 0;
    }
    ssize_t n;
    do { n = write(fd, "0", 1); } while (n < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (n != 1) {
        TG_LOG(h, TG_WARN, "%s: write failed (%s)", label, strerror(n < 0 ? saved : EIO));
        return 0;
    }
    if (read_switch(path, value, sizeof value) < 0) {
        TG_LOG(h, TG_WARN, "%s: verification read failed (%s)", label, strerror(errno));
        return 0;
    }
    int ok = !strcmp(value, kernel_targets[i].off);
    TG_LOG(h, ok ? TG_INFO : TG_WARN, "%s: %s (%s)", label, value, ok ? "verified off" : "NOT verified");
    return ok;
}

static int stop_icc(const tg_host *h) {
    const char *cmd="monitor stop";
    int fd=open("/proc/driver/icc",O_WRONLY|O_CLOEXEC);
    if(fd<0){TG_LOG(h,TG_WARN,"ICC Monitor: open failed: %s",strerror(errno));return 0;}
    ssize_t n;do{n=write(fd,cmd,strlen(cmd));}while(n<0&&errno==EINTR);
    close(fd);
    int ok=n==(ssize_t)strlen(cmd);
    TG_LOG(h,ok?TG_INFO:TG_WARN,"ICC Monitor: %s (verify via log growth)",ok?"stop accepted":"stop failed");
    return ok;
}
#define SERVICE_COUNT (sizeof targets / sizeof targets[0])
#define CONTROL_COUNT (SERVICE_COUNT + 3)
#define ALL_CONTROLS ((1u << CONTROL_COUNT) - 1u)
#define STABLE_MS 3000
#define BOOT_SETTLE_MS 8000

static unsigned controls_snapshot(const tg_host *h) {
    unsigned mask=0;size_t n=sizeof targets/sizeof targets[0];
    for(size_t i=0;i<n;i++)if(on(h,targets[i].setting))mask|=1u<<i;
    for(size_t i=0;i<sizeof kernel_targets/sizeof kernel_targets[0];i++)if(on(h,kernel_targets[i].setting))mask|=1u<<(n+i);
    if(on(h,"disable_log_icc"))mask|=1u<<(n+2);
    return mask;
}
/* Time since boot cannot jump when the clock is set. Each changed bit gets
 * its own deadline. A return to the applied state cancels its pending job. */
static int64_t monotonic_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static int wait_until(int64_t deadline) {
    int64_t now = monotonic_ms();
    if (now < 0) return 0;
    int64_t left = deadline - now;
    if (left <= 0) return 1;
    if (left > 100) left = 100; /* recheck requests; no idle polling */
    struct timespec t = { .tv_sec = left / 1000, .tv_nsec = (left % 1000) * 1000000 };
    return !nanosleep(&t, NULL) || errno == EINTR;
}

static pthread_mutex_t ctrl_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned ctrl_wanted, ctrl_applied, ctrl_known, ctrl_pending;
static int64_t ctrl_due[CONTROL_COUNT], ctrl_boot_until;
static int ctrl_running;

static int blackbox_suppressed(void) {
    pthread_mutex_lock(&ctrl_lock);
    int suppressed = 0;
    for (size_t i = 0; i < SERVICE_COUNT; ++i)
        if (!strcmp(targets[i].service, LC_BB))
            suppressed = !!(ctrl_applied & (1u << i));
    pthread_mutex_unlock(&ctrl_lock);
    return suppressed;
}

/* Caller holds maintenance_lock; only settled bits may affect services. */
static void apply_controls(const tg_host *h, unsigned mask, unsigned ready) {
    char dev[PROP_VALUE_MAX]={0};__system_property_get("ro.product.device",dev);
    if(strcmp(dev,"e3t_zv902"))return;
    for(size_t i=SERVICE_COUNT;i>0;i--)
        if((ready&(1u<<(i-1)))&&!(mask&(1u<<(i-1))))restore_owned(h,targets[i-1].service);
    for(size_t i=0;i<SERVICE_COUNT;i++)
        if((ready&mask)&(1u<<i))stop_owned(h,targets[i].service);
    unsigned traces = ready & mask & ~((1u << SERVICE_COUNT) - 1u);
    char perf[PROP_VALUE_MAX]={0};
    __system_property_get("init.svc.sys_perf_log",perf);
    if(traces&&!strcmp(perf,"running"))
        TG_LOG(h,TG_WARN,"Performance Log running; it may re-enable kernel tracing");
    for(size_t i=0;i<sizeof kernel_targets/sizeof kernel_targets[0];++i)
        if(traces&(1u<<(SERVICE_COUNT+i)))stop_kernel_switch(h,i);
    if(traces&(1u<<(SERVICE_COUNT+2)))stop_icc(h);
}

/* Caller holds ctrl_lock. Boot initialization waits eight seconds; edits
 * also have to remain untouched for their own full three-second interval. */
static void update_controls_locked(unsigned wanted, int64_t now, int initial) {
    unsigned changed = initial ? ALL_CONTROLS : (wanted ^ ctrl_wanted);
    if (initial) {
        ctrl_known = 0;
        ctrl_boot_until = now + BOOT_SETTLE_MS;
    }
    ctrl_wanted = wanted;
    for (size_t i=0;i<CONTROL_COUNT;++i) {
        unsigned bit=1u<<i;
        if (!(changed & bit)) continue;
        if ((ctrl_known & bit) && !((ctrl_applied ^ wanted) & bit)) {
            ctrl_pending &= ~bit;
            continue;
        }
        ctrl_pending |= bit;
        int64_t due=now+(initial?BOOT_SETTLE_MS:STABLE_MS);
        ctrl_due[i]=due>ctrl_boot_until?due:ctrl_boot_until;
    }
}

static void *stop_worker(void *arg) {
    const tg_host *h=arg;
    for (;;) {
        pthread_mutex_lock(&ctrl_lock);
        if (!ctrl_pending) { ctrl_running=0;pthread_mutex_unlock(&ctrl_lock);return NULL; }
        int64_t due=INT64_MAX;
        for (size_t i=0;i<CONTROL_COUNT;++i)
            if ((ctrl_pending&(1u<<i))&&ctrl_due[i]<due)due=ctrl_due[i];
        pthread_mutex_unlock(&ctrl_lock);
        if (!wait_until(due)) {
            pthread_mutex_lock(&ctrl_lock);ctrl_running=0;pthread_mutex_unlock(&ctrl_lock);
            TG_LOG(h,TG_WARN,"Control timer failed; no further changes applied");return NULL;
        }
        int64_t wake=monotonic_ms();
        if(wake>=0&&wake<due)continue;
        pthread_mutex_lock(&maintenance_lock);
        pthread_mutex_lock(&ctrl_lock);
        int64_t now=monotonic_ms();
        if (now<0) {
            ctrl_running=0;pthread_mutex_unlock(&ctrl_lock);pthread_mutex_unlock(&maintenance_lock);
            TG_LOG(h,TG_WARN,"Control clock unavailable");return NULL;
        }
        /* An edit can reach the config file before the loader callback. */
        update_controls_locked(controls_snapshot(h),now,0);
        unsigned ready=0;
        for (size_t i=0;i<CONTROL_COUNT;++i)
            if ((ctrl_pending&(1u<<i))&&ctrl_due[i]<=now)ready|=1u<<i;
        ctrl_applied=(ctrl_applied&~ready)|(ctrl_wanted&ready);
        ctrl_known|=ready;ctrl_pending&=~ready;
        unsigned applied=ctrl_applied;
        pthread_mutex_unlock(&ctrl_lock);
        if (ready) apply_controls(h,applied,ready);
        pthread_mutex_unlock(&maintenance_lock);
    }
}
static void queue_controls(const tg_host *h,int initial) {
    int64_t now=monotonic_ms();
    if(now<0){TG_LOG(h,TG_WARN,"Control clock unavailable; no changes");return;}
    pthread_mutex_lock(&ctrl_lock);
    update_controls_locked(controls_snapshot(h),now,initial);
    if(ctrl_pending&&!ctrl_running){
        pthread_t tid;ctrl_running=1;
        if(pthread_create(&tid,NULL,stop_worker,(void *)h)){ctrl_running=0;TG_LOG(h,TG_WARN,"Control worker creation failed");}
        else pthread_detach(tid);
    }
    pthread_mutex_unlock(&ctrl_lock);
}

static const tg_host *mod_host;
static int last_clean;
enum { CLEAN_OFF, CLEAN_NOW, CLEAN_NEXT, CLEAN_EACH };
static const char *clean_labels[]={"Off","Now","After Next Start","After Each Start"};
static int clean_choice(const tg_host *h) {
    char v[64]={0};
    if(h->cfg_get(NULL,"clean_request",v,sizeof v)>0)
        for(int i=0;i<4;i++)if(!strcmp(v,clean_labels[i]))return i;
    return 0;
}
/* /tmp is the goggles' tmpfs. Marker lasts across UI reloads, not boots.
 * Scheduled cleanup is only queued once per boot. */
static int first_start_this_boot(void) {
    int fd=open("/tmp/msx-logcontrol-v040.boot",O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return 0;
    close(fd);return 1;
}

static pthread_mutex_t clean_job_lock=PTHREAD_MUTEX_INITIALIZER;
static int clean_pending,clean_queued;
static int64_t clean_due;
static void *clean_worker(void *arg) {
    const tg_host *h=arg;
    for(;;){
        pthread_mutex_lock(&clean_job_lock);
        if(!clean_queued){clean_pending=0;pthread_mutex_unlock(&clean_job_lock);return NULL;}
        int64_t due=clean_due;
        pthread_mutex_unlock(&clean_job_lock);
        if(!wait_until(due)){
            pthread_mutex_lock(&clean_job_lock);clean_pending=0;pthread_mutex_unlock(&clean_job_lock);
            TG_LOG(h,TG_WARN,"Cleanup timer failed; nothing deleted");return NULL;
        }
        int64_t wake=monotonic_ms();
        if(wake>=0&&wake<due)continue;
        pthread_mutex_lock(&maintenance_lock);
        pthread_mutex_lock(&clean_job_lock);
        int64_t now=monotonic_ms();
        int request=clean_queued;
        int run=request&&now>=0&&now>=clean_due;
        if(run){
            clean_queued=CLEAN_OFF;
            run=clean_choice(h)==request;
            if(run&&(request==CLEAN_NEXT||request==CLEAN_NOW)){
                run=lc_cfg_replace(h,"clean_request",clean_labels[request],clean_labels[CLEAN_OFF]);
                if(run)last_clean=CLEAN_OFF;
                else TG_LOG(h,TG_WARN,"Cleanup request could not be consumed; nothing deleted.");
            }
        }
        if(now<0){clean_pending=0;pthread_mutex_unlock(&clean_job_lock);pthread_mutex_unlock(&maintenance_lock);return NULL;}
        pthread_mutex_unlock(&clean_job_lock);
        if(run)clean_blackbox(h);
        pthread_mutex_unlock(&maintenance_lock);
    }
}
/* Caller holds clean_job_lock. Every new Now starts a fresh stability window;
 * a pending scheduled request is replaced, not executed early. */
static void queue_clean_locked(const tg_host *h,int request) {
    int64_t now=monotonic_ms();
    if(now<0){TG_LOG(h,TG_WARN,"Cleanup clock unavailable; nothing deleted");return;}
    clean_queued=request;
    clean_due=now+(request==CLEAN_NOW?STABLE_MS:18000);
    if(clean_pending)return;
    pthread_t tid;clean_pending=1;
    if(pthread_create(&tid,NULL,clean_worker,(void *)h)){
        clean_pending=0;clean_queued=CLEAN_OFF;TG_LOG(h,TG_WARN,"Cleanup worker creation failed");
    }else pthread_detach(tid);
}
__attribute__((visibility("default"))) void tg_mod_changed(int what) {
    if(!mod_host||!(what&TG_CHANGED_CONFIG))return;
    const tg_host *h=mod_host;
    pthread_mutex_lock(&clean_job_lock);
    int clean=clean_choice(h),prev_clean=last_clean;
    last_clean=clean;
    if(clean!=prev_clean&&clean==CLEAN_NOW)queue_clean_locked(h,CLEAN_NOW);
    else if(clean!=prev_clean&&clean_queued)clean_queued=CLEAN_OFF;
    pthread_mutex_unlock(&clean_job_lock);
    queue_controls(h,0);
}
__attribute__((visibility("default"))) int tg_mod_init(const tg_host *h) {
    char device[PROP_VALUE_MAX]={0};__system_property_get("ro.product.device",device);
    if(strcmp(device,"e3t_zv902"))return 0;
    mod_host=h;
    last_clean=clean_choice(h);
    if(first_start_this_boot()){
        pthread_mutex_lock(&clean_job_lock);
        if(last_clean==CLEAN_NEXT||last_clean==CLEAN_EACH)queue_clean_locked(h,last_clean);
        else if(last_clean==CLEAN_NOW&&lc_cfg_replace(h,"clean_request","Now","Off"))last_clean=CLEAN_OFF;
        pthread_mutex_unlock(&clean_job_lock);
    }
    queue_controls(h,1);
    return 0;
}
