/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "tg.h"
#include <pthread.h>
#include <spawn.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <sys/system_properties.h>
#include <unistd.h>

TG_MOD("msx_logcontrol");

static const struct { const char *service; const char *setting; } targets[] = {
    {"cam_logcat", "stop_cam_logcat"},
    {"kernel_log", "stop_kernel_log"},
    {"system_log", "stop_system_log"},
    {"upgrade_log", "stop_upgrade_log"},
    {"sys_perf_log", "stop_sys_perf_log"},
    {"dji_blackbox_v2", "stop_dji_blackbox_v2"},
    {"logd", "stop_logd"},
    {"dji_sdrs_agent", "stop_dji_sdrs_agent"},
};

static int on(const tg_host *h, const char *key) {
    char value[8] = {0};
    return h->cfg_get(NULL, key, value, sizeof value) > 0 && value[0] == '1';
}

/* The e3t/zv902 paths and exact zero values were verified on firmware 01.00.1600.
 * DJI sys_perf_exit also writes these values. Do not touch ICC or cpumon/act. */
static const struct { const char *setting, *path, *label, *running, *off; } kernel_targets[] = {
    {"stop_ktop", "/sys/kernel/debug/cpumon/ktop_enable", "KTOP", "1", "0"},
    {"stop_ddr_trace", "/sys/devices/platform/soc/f8100000.apb/f5f0f000.ddr_trace/status", "DDR trace", "ENABLE", "DISABLE"},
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

/* LogControl: conservative maintenance, independent of service-stop master.
 * Never remove an active flight, indexes/counters, mountpoints, firmware,
 * calibration, or open files. The export list is derived by DJI's exporter. */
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
    char path[PATH_MAX]={0}, value[96]={0};
    if (!h->path||h->cfg_get(NULL,key,value,sizeof value)<0||strcmp(value,from)||
        h->path(TG_PATH_KIND_CONFIG,NULL,path,sizeof path)<=0) return 0;
    lc_file f;
    if (!lc_read(path,&f)) return 0;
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
    lc_free(&f); return ok;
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
static int scan_fds(lc_fds *f) {
    DIR *proc=opendir("/proc");if(!proc)return 0;struct dirent *pid;int ok=1;
    while(ok&&(pid=readdir(proc))) {
        if(!numeric(pid->d_name))continue;
        char dir[PATH_MAX];snprintf(dir,sizeof dir,"/proc/%s/fd",pid->d_name);
        DIR *d=opendir(dir);
        if(!d){if(errno!=ENOENT&&errno!=ESRCH)ok=0;continue;}
        struct dirent *e;
        while(ok&&(e=readdir(d))) {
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
static int log_filename(const char *name) {
    size_t n=strlen(name);
    if(n>=4&&!strcmp(name+n-4,".log"))return 1;
    if(!strcmp(name,"log.tar.gz"))return 1;
    const char *p=strstr(name,".log.");return p&&numeric(p+5);
}
static int clean_tree(const char *path,dev_t dev,const lc_fds *fds,int whole,int depth) {
    struct stat s;
    if(depth>20||lstat(path,&s)||s.st_dev!=dev)return 0;
    if(!whole&&!strcmp(path,LC_ROOT "/system/sys_perf")) {
        char k[64],ddr[64];
        if(read_switch(kernel_targets[0].path,k,sizeof k)<0||strcmp(k,"0")||
           read_switch(kernel_targets[1].path,ddr,sizeof ddr)<0||strcmp(ddr,"DISABLE"))
            return 1; /* kernel threads can write without user-space FDs */
    }
    if(!S_ISDIR(s.st_mode)) {
        if(whole) return !open_tree(fds,path,0)&&!unlink(path);
        if(S_ISREG(s.st_mode)&&log_filename(strrchr(path,'/')+1)&&!open_tree(fds,path,0))
            return !unlink(path);
        return 1;
    }
    DIR *d=opendir(path);if(!d)return 0;struct dirent *e;int ok=1;
    while((e=readdir(d))) {
        if(!strcmp(e->d_name,".")||!strcmp(e->d_name,".."))continue;
        char child[PATH_MAX];int n=snprintf(child,sizeof child,"%s/%s",path,e->d_name);
        if(n<0||n>=(int)sizeof child||!clean_tree(child,dev,fds,whole,depth+1))ok=0;
    }
    closedir(d);if(whole&&ok)ok=!rmdir(path);return ok;
}
static int latest_flight(void) {
    char v[32];if(read_switch(LC_ROOT "/flight_latest",v,sizeof v)<0||!numeric(v))return 0;
    long n=strtol(v,NULL,10);return n>0&&n<=9999?(int)n:0;
}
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
        if(__system_property_set("ctl.stop",LC_BB))goto done;
        stopped_by_us=1;
        for(int i=0;i<8;i++){sleep(1);__system_property_get("init.svc." LC_BB,state);if(!strcmp(state,"stopped"))break;}
        if(strcmp(state,"stopped"))goto done;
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
    while((e=readdir(d))) {
        int n=flight_name(e->d_name);if(!n||n>=plan->latest)continue;
        snprintf(path,sizeof path,LC_ROOT "/%s",e->d_name);
        struct stat s;
        if(lstat(path,&s)||!S_ISDIR(s.st_mode)||s.st_dev!=root.st_dev||open_tree(&fds,path,1)){ok=0;break;}
    }
    if(latest_flight()!=plan->latest||!lc_unchanged(LC_ROOT "/info/boot_list.json",&boot)||
        !lc_unchanged(LC_ROOT "/info/log_list.json",&logs))ok=0;
    rewinddir(d);
    while(ok&&(e=readdir(d))) {
        int n=flight_name(e->d_name);if(!n||n>=plan->latest)continue;
        snprintf(path,sizeof path,LC_ROOT "/%s",e->d_name);
        __system_property_get("init.svc." LC_BB,state);
        if(strcmp(state,"stopped")||latest_flight()!=plan->latest){ok=0;break;}
        if(!clean_tree(path,root.st_dev,&fds,1,0))ok=0;
    }
    if(ok) {
        rewinddir(d);
        while((e=readdir(d))) {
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
    /* Refresh FD snapshot before optional system cleanup. Only regular
     * known log filenames, confined to these two same-device trees. */
    free_fds(&fds);fds=(lc_fds){0};
    if(scan_fds(&fds)) {
        const char *folders[]={LC_ROOT "/system",LC_ROOT "/camera"};
        for(size_t i=0;i<2;i++)if(!clean_tree(folders[i],root.st_dev,&fds,0,0))
            TG_LOG(h,TG_WARN,"Some closed logs skipped: %s",folders[i]);
    } else TG_LOG(h,TG_WARN,"System/camera cleanup skipped: incomplete FD scan");
    sync();
done:
    if(stopped_by_us&&!(on(h,"enabled")&&on(h,"stop_dji_blackbox_v2"))) {
        if(__system_property_set("ctl.start",LC_BB))TG_LOG(h,TG_WARN,"Blackbox restart request failed");
    }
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

static void stop_kernel_tracing(const tg_host *h) {
    unsigned selected = 0, verified = 0;
    if (!on(h, "enabled")) return;
    if (!on(h, "stop_ktop") && !on(h, "stop_ddr_trace")) return;
    char device[PROP_VALUE_MAX] = {0}, perf[PROP_VALUE_MAX] = {0};
    __system_property_get("ro.product.device", device);
    __system_property_get("init.svc.sys_perf_log", perf);
    if (strcmp(device, "e3t_zv902") || strcmp(perf, "stopped")) {
        TG_LOG(h, TG_WARN, "Kernel controls skipped: device=%s sys_perf_log=%s", device, perf);
        return;
    }
    for (size_t i = 0; i < sizeof kernel_targets / sizeof kernel_targets[0]; ++i) {
        if (!on(h, "enabled")) break;
        if (!on(h, kernel_targets[i].setting)) continue;
        ++selected;
        verified += stop_kernel_switch(h, i);
    }
    TG_LOG(h, selected == verified ? TG_INFO : TG_WARN,
           "kernel_selected=%u kernel_verified_off=%u; one-shot", selected, verified);
}

static void *stop_worker(void *arg) {
    const tg_host *h = arg;
    unsigned selected = 0, accepted = 0, stopped = 0;
    unsigned char requested[sizeof targets / sizeof targets[0]] = {0};
    /* Wait until the stock UI has had time to come up. No UI-thread delay. */
    sleep(8);
    if (!on(h, "enabled")) return NULL;
    pthread_mutex_lock(&maintenance_lock);
    for (size_t i = 0; i < sizeof targets / sizeof targets[0]; ++i) {
        if (!on(h, "enabled")) break;
        if (!on(h, targets[i].setting)) continue;
        requested[i] = 1;
        ++selected;
        int rc = __system_property_set("ctl.stop", targets[i].service);
        if (!rc) ++accepted;
        TG_LOG(h, rc ? TG_WARN : TG_INFO, "ctl.stop %s: %s", targets[i].service,
               rc ? "request failed" : "request accepted");
    }
    sleep(2);
    for (size_t i = 0; i < sizeof targets / sizeof targets[0]; ++i) {
        if (!requested[i]) continue;
        char key[96], value[PROP_VALUE_MAX] = {0};
        snprintf(key, sizeof key, "init.svc.%s", targets[i].service);
        __system_property_get(key, value);
        int ok = !strcmp(value, "stopped");
        stopped += ok;
        TG_LOG(h, ok ? TG_INFO : TG_WARN, "%s: %s", targets[i].service, *value ? value : "unknown");
    }
    TG_LOG(h, stopped == selected ? TG_INFO : TG_WARN,
           "selected=%u accepted=%u observed_stopped=%u; one-shot, no live retry", selected, accepted, stopped);
    stop_kernel_tracing(h);
    pthread_mutex_unlock(&maintenance_lock);
    return NULL;
}

/* Four explicit USB choices. Both live choices restore TG boot mode. */
static const tg_host *usb_host;
static int last_usb, last_clean;
static const char *usb_labels[] = {"live DJI USB / OTG","live TinkerGlass USB","always DJI USB / OTG","always TinkerGlass USB"};
static const char *usb_args[] = {"mode-live-stock","mode-live-tg","mode-always-stock","mode-always-tg"};
static int usb_choice(const tg_host *h) {
    char v[64]={0};
    if(h->cfg_get(NULL,"usb_mode",v,sizeof v)>0)
        for(int i=0;i<4;i++)if(!strcmp(v,usb_labels[i]))return i;
    return 1;
}
enum { CLEAN_OFF, CLEAN_NOW, CLEAN_NEXT, CLEAN_EACH };
static const char *clean_labels[]={"Off","Now","After Next Start","After Each Start"};
static int clean_choice(const tg_host *h) {
    char v[64]={0};
    if(h->cfg_get(NULL,"clean_request",v,sizeof v)>0)
        for(int i=0;i<4;i++)if(!strcmp(v,clean_labels[i]))return i;
    return 0;
}
/* /tmp is the goggles' tmpfs. Marker lasts across UI reloads, not boots.
 * Never repeat a previous Live request merely on a mod/UI restart. */
static int first_start_this_boot(void) {
    int fd=open("/tmp/msx-logcontrol-v040.boot",O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return 0;
    close(fd);return 1;
}

static int usb_command(const tg_host *h, const char *arg) {
    char device[PROP_VALUE_MAX] = {0};
    __system_property_get("ro.product.device", device);
    if (strcmp(device, "e3t_zv902")) {
        TG_LOG(h, TG_WARN, "USB request refused for device %s", device);
        return 0;
    }
    const char *binary = "/vendor/tinkerglass/current/bin/tgd";
    char *const argv[] = {(char *)binary, "usb", (char *)arg, NULL};
    /* No LD_PRELOAD or device-supplied command string inherited from the UI. */
    char *const envp[] = {"PATH=/system/bin:/vendor/bin", "ANDROID_ROOT=/system",
                           "ANDROID_DATA=/data", NULL};
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc) {
        TG_LOG(h, TG_WARN, "USB spawn setup failed: %s", strerror(rc));
        return 0;
    }
    rc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!rc) rc = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (!rc) rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    if (!rc) rc = posix_spawn(&pid, binary, &actions, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&actions);
    if (rc) {
        TG_LOG(h, TG_WARN, "USB %s spawn failed: %s", arg, strerror(rc));
        return 0;
    }
    int status;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    int ok = waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    TG_LOG(h, ok ? TG_INFO : TG_WARN, "USB request %s: %s; consult usb runtime log for actual result",
           arg, ok ? "accepted" : "failed");
    return ok;
}

typedef struct {const tg_host *h;int request;} clean_job;
static pthread_mutex_t clean_job_lock=PTHREAD_MUTEX_INITIALIZER;
static int clean_pending;
static void *clean_worker(void *arg) {
    clean_job job=*(clean_job *)arg;free(arg);
    if(job.request==CLEAN_NEXT||job.request==CLEAN_EACH)sleep(18);
    pthread_mutex_lock(&maintenance_lock);
    if(clean_choice(job.h)==job.request) {
        /* Consume the scheduled one-shot before deleting, rather than risk
         * re-running it every boot if the setting cannot be reset. */
        if(job.request==CLEAN_NEXT&&!lc_cfg_replace(job.h,"clean_request",clean_labels[CLEAN_NEXT],clean_labels[CLEAN_OFF]))
            TG_LOG(job.h,TG_WARN,"After Next Start not consumed; nothing deleted. Check config.");
        else if(clean_blackbox(job.h)&&job.request==CLEAN_NOW) {
            if(!lc_cfg_replace(job.h,"clean_request",clean_labels[CLEAN_NOW],clean_labels[CLEAN_OFF]))
                TG_LOG(job.h,TG_WARN,"Cleanup ran; cannot reset menu to Off. Select Off manually.");
        }
    }
    pthread_mutex_unlock(&maintenance_lock);
    pthread_mutex_lock(&clean_job_lock);clean_pending=0;pthread_mutex_unlock(&clean_job_lock);
    return NULL;
}
static void queue_clean(const tg_host *h,int request) {
    pthread_mutex_lock(&clean_job_lock);
    if(clean_pending){pthread_mutex_unlock(&clean_job_lock);TG_LOG(h,TG_WARN,"Cleanup already pending");return;}
    clean_job *job=malloc(sizeof *job);
    if(!job){pthread_mutex_unlock(&clean_job_lock);return;}
    *job=(clean_job){h,request};
    pthread_t tid;clean_pending=1;
    if(pthread_create(&tid,NULL,clean_worker,job)){clean_pending=0;free(job);TG_LOG(h,TG_WARN,"Cleanup worker creation failed");}
    else pthread_detach(tid);
    pthread_mutex_unlock(&clean_job_lock);
}
__attribute__((visibility("default"))) void tg_mod_changed(int what) {
    if (!usb_host || !(what & TG_CHANGED_CONFIG)) return;
    int mode=usb_choice(usb_host), clean=clean_choice(usb_host);
    int prev_usb=last_usb,prev_clean=last_clean;
    last_usb=mode;last_clean=clean;
    if(mode!=prev_usb)usb_command(usb_host,usb_args[mode]);
    if(clean!=prev_clean&&clean==CLEAN_NOW)queue_clean(usb_host,CLEAN_NOW);
}

__attribute__((visibility("default"))) int tg_mod_init(const tg_host *h) {
    usb_host=h;
    last_usb=usb_choice(h);last_clean=clean_choice(h);
    char device[PROP_VALUE_MAX]={0};
    __system_property_get("ro.product.device",device);
    int first=!strcmp(device,"e3t_zv902")&&first_start_this_boot();
    if(first) {
        /* Align saved boot setting on migration from 0.3.0; normal cases no-op. */
        usb_command(h,last_usb==2?"off":"on");
        if(last_usb==0) {
            if(lc_cfg_replace(h,"usb_mode",usb_labels[0],usb_labels[1]))last_usb=1;
            else TG_LOG(h,TG_WARN,"USB starts in TG mode; menu still shows previous live choice.");
        }
        if(last_clean==CLEAN_NEXT||last_clean==CLEAN_EACH)queue_clean(h,last_clean);
        else if(last_clean==CLEAN_NOW) {
            /* Now is never replayed at a later boot even after interruption. */
            if(lc_cfg_replace(h,"clean_request","Now","Off"))last_clean=0;
        }
    }
    if (!on(h, "enabled")) {
        TG_LOG(h, TG_INFO, "Disabled; no service changes");
        return 0;
    }
    pthread_t tid;
    if (pthread_create(&tid, NULL, stop_worker, (void *)h) != 0) {
        TG_LOG(h, TG_WARN, "Failed to create stop worker; no service changes");
        return 0;
    }
    pthread_detach(tid);
    return 0;
}
