/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "tg.h"
#include "tg_contract.h"
#include "emmc_health.h"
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
#include <inttypes.h>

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
    if (ok) {
        char dir[PATH_MAX]; snprintf(dir,sizeof dir,"%s",path);
        char *slash=strrchr(dir,'/'); if(slash)*slash=0;
        int dfd=open(slash?dir:".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
        ok=dfd>=0&&!fsync(dfd); if(dfd>=0)close(dfd);
    }
    if (!ok) unlink(tmp);
    return ok;
}
/* Values and revisions are read from a single atomic configuration image.
 * The shared writer records only effective changes in #lc-rev.<key>. */
#define SERVICE_COUNT (sizeof targets / sizeof targets[0])
#define CONTROL_COUNT (SERVICE_COUNT + 3)
#define ALL_CONTROLS ((1u << CONTROL_COUNT) - 1u)
#define STABLE_MS 3000
#define BOOT_SETTLE_MS 8000
#define MAX_ATTEMPTS 3
#define RETRY_MS 3000
#define RESTORE_READ_RETRY_MS 60000
#define CFG_LIMIT 8190
enum { CLEAN_OFF, CLEAN_NOW, CLEAN_NEXT, CLEAN_EACH };
static const char *clean_labels[]={"Off","Now","After Next Start","After Each Start"};
static const char clean_state_key[]="#lc-clean-state";
static const char clean_schedule_key[]="#lc-clean-schedule";
typedef struct {
    unsigned mask;
    uint64_t rev[CONTROL_COUNT],clean_rev;
    int clean;
    char result[32],schedule[80],origin[96];
} lc_snapshot;
static const char *control_key(size_t i) {
    if(i<SERVICE_COUNT)return targets[i].setting;
    if(i<SERVICE_COUNT+2)return kernel_targets[i-SERVICE_COUNT].setting;
    return "disable_log_icc";
}
/* 1 found, 0 absent, -1 ambiguous or invalid; never truncate. */
static int cfg_value(const char *text,const char *key,char *buf,size_t cap) {
    size_t k=strlen(key);int found=0;
    for(const char *p=text;*p;){
        const char *e=strchr(p,'\n');if(!e)e=p+strlen(p);
        if((size_t)(e-p)>k&&!memcmp(p,key,k)&&p[k]=='='){
            const char *v=p+k+1,*z=e;
            if(z>v&&z[-1]=='\r')--z;
            size_t n=z-v;if(found||n>=cap)return -1;
            memcpy(buf,v,n);buf[n]=0;found=1;
        }
        p=*e?e+1:e;
    }
    return found;
}
static int cfg_revision(const char *text,const char *key,uint64_t *rev) {
    char name[96],v[32],*end;
    int n=snprintf(name,sizeof name,"#lc-rev.%s",key);
    if(n<0||n>=(int)sizeof name)return 0;
    int r=cfg_value(text,name,v,sizeof v);*rev=0;
    if(r<=0)return r==0;
    errno=0;uintmax_t value=strtoumax(v,&end,10);
    if(errno||*end||end==v||v[0]<'0'||v[0]>'9'||value>UINT64_MAX)return 0;
    *rev=(uint64_t)value;return 1;
}
static int parse_snapshot(const char *text,lc_snapshot *snap) {
    memset(snap,0,sizeof *snap);char v[64];
    for(size_t i=0;i<CONTROL_COUNT;++i){
        const char *key=control_key(i);
        int r=cfg_value(text,key,v,sizeof v);
        if(r<0||!cfg_revision(text,key,&snap->rev[i]))return 0;
        if(r&&(!strcmp(v,"1")||!strcmp(v,"true")||!strcmp(v,"on")))snap->mask|=1u<<i;
    }
    int r=cfg_value(text,"clean_request",v,sizeof v);
    if(r<0||!cfg_revision(text,"clean_request",&snap->clean_rev))return 0;
    if(r)for(int i=0;i<4;i++)if(!strcmp(v,clean_labels[i]))snap->clean=i;
    return cfg_value(text,clean_state_key,snap->result,sizeof snap->result)>=0&&
        cfg_value(text,clean_schedule_key,snap->schedule,sizeof snap->schedule)>=0&&
        cfg_value(text,"#lc-clean-origin",snap->origin,sizeof snap->origin)>=0;
}
static int config_path(const tg_host *h,char *path) {
    return h->path&&h->path(TG_PATH_KIND_CONFIG,NULL,path,PATH_MAX)>0;
}
static int config_lock(const tg_host *h,int mode) {
    char path[PATH_MAX]={0},lock[PATH_MAX];
    if(!config_path(h,path))return -1;
    char *slash=strrchr(path,'/');
    if(!slash||snprintf(lock,sizeof lock,"%.*s/.lock",(int)(slash-path),path)>=(int)sizeof lock)return -1;
    int fd=open(lock,O_RDONLY|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0644);
    if(fd<0)return -1;
    if(flock(fd,mode)){close(fd);return -1;}
    return fd;
}
static void release_config(int *fd) {
    if(fd&&*fd>=0){close(*fd);*fd=-1;}
}
static int read_snapshot(const tg_host *h,lc_snapshot *snap) {
    char path[PATH_MAX]={0};lc_file f;
    if(!config_path(h,path))return 0;
    if(!lc_read(path,&f)){
        struct stat st;
        if(!lstat(path,&st)||errno!=ENOENT)return 0;
        memset(snap,0,sizeof *snap);return 1;
    }
    int ok=f.n<=CFG_LIMIT&&strlen(f.p)==f.n&&parse_snapshot(f.p,snap);
    lc_free(&f);return ok;
}
/* Compare request AND revision while holding the same lock as settings saves.
 * For a one-shot, mark prepared and consume the choice in one durable rename.
 * Do not change the user's newer choice when recording a result. */
static int record_cleanup_ex(const tg_host *h,int request,uint64_t revision,
                          int consume,const char *expected,const char *result,const char *schedule) {
    char path[PATH_MAX]={0};
    if(!config_path(h,path))return 0;
    int fd=config_lock(h,LOCK_EX);
    if(fd<0)return 0;
    lc_file f;
    if(!lc_read(path,&f)){close(fd);return 0;}
    lc_snapshot snap;
    int ok=f.n<=CFG_LIMIT&&strlen(f.p)==f.n&&parse_snapshot(f.p,&snap)&&
        (request<0||(snap.clean==request&&snap.clean_rev==revision))&&
        (!expected||!strcmp(snap.result,expected));
    if(ok){
        char *buf=malloc(f.n+256);size_t n=0;
        if(!buf)ok=0;
        else{
            for(const char *p=f.p;*p;){
                const char *e=strchr(p,'\n');if(e)++e;else e=p+strlen(p);
                if(strncmp(p,"#lc-clean-state=",16)&&(!consume||strncmp(p,"clean_request=",14))&&
                   (!schedule||strncmp(p,"#lc-clean-schedule=",19))){
                    size_t len=e-p;memcpy(buf+n,p,len);n+=len;
                }
                p=e;
            }
            if(n&&buf[n-1]!='\n')buf[n++]='\n';
            if(consume)n+=(size_t)sprintf(buf+n,"clean_request=Off\n");
            n+=(size_t)sprintf(buf+n,"%s=%s\n",clean_state_key,result);
            if(schedule)n+=(size_t)sprintf(buf+n,"%s=%s\n",clean_schedule_key,schedule);
            ok=n<=CFG_LIMIT&&lc_replace(path,&f,buf,n);
            free(buf);
        }
    }
    lc_free(&f);close(fd);return ok;
}
static int record_cleanup(const tg_host *h,int request,uint64_t revision,
                          int consume,const char *expected,const char *result) {
    return record_cleanup_ex(h,request,revision,consume,expected,result,NULL);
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
static int same_entry(int parent,const char *name,const struct stat *original) {
    struct stat s;
    return !fstatat(parent,name,&s,AT_SYMLINK_NOFOLLOW)&&
           s.st_dev==original->st_dev&&s.st_ino==original->st_ino&&
           (s.st_mode&S_IFMT)==(original->st_mode&S_IFMT);
}
static int clean_tree(int parent,const char *name,const char *path,dev_t dev,const lc_fds *fds,int depth) {
    struct stat s, pinned;
    if(depth>20||fstatat(parent,name,&s,AT_SYMLINK_NOFOLLOW)||s.st_dev!=dev)return 0;
    if(S_ISREG(s.st_mode))
        return !open_tree(fds,path,0)&&same_entry(parent,name,&s)&&!unlinkat(parent,name,0);
    if(!S_ISDIR(s.st_mode))return 0; /* never traverse or delete a symlink */
    int fd=openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return 0;
    if(fstat(fd,&pinned)||pinned.st_dev!=s.st_dev||pinned.st_ino!=s.st_ino){close(fd);return 0;}
    DIR *d=fdopendir(fd);if(!d){close(fd);return 0;}
    struct dirent *e;int ok=1;
    while(ok&&(e=lc_next_dir(d,&ok))) {
        if(!strcmp(e->d_name,".")||!strcmp(e->d_name,".."))continue;
        char child[PATH_MAX];int n=snprintf(child,sizeof child,"%s/%s",path,e->d_name);
        if(n<0||n>=(int)sizeof child||!same_entry(parent,name,&s)||
            !clean_tree(dirfd(d),e->d_name,child,dev,fds,depth+1))ok=0;
    }
    closedir(d);
    return ok&&same_entry(parent,name,&s)&&!unlinkat(parent,name,AT_REMOVEDIR);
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
static int stop_owned_guard(const tg_host *h,const char *service,int *guard) {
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
    release_config(guard); /* allow edits while init finishes */
    int ok=wait_service(service,"stopped");
    TG_LOG(h,ok?TG_INFO:TG_WARN,"%s: %s",service,ok?"verified stopped":"stop not verified");
    return ok;
}
static int stop_owned(const tg_host *h,const char *service){return stop_owned_guard(h,service,NULL);}
static int restore_owned_guard(const tg_host *h,const char *service,int *guard) {
    if(!owned(service))return 1;
    char state[PROP_VALUE_MAX];service_state(service,state);
    int ok=!strcmp(state,"running");
    if(!ok){
        int sent=!__system_property_set("ctl.start",service);
        release_config(guard);
        ok=sent&&wait_service(service,"running");
    }
    if(ok)unmark_owner(service);
    TG_LOG(h,ok?TG_INFO:TG_WARN,"%s: %s",service,ok?"verified running":"restore pending; power-cycle if needed");
    return ok;
}
static int restore_cleanup_blackbox(const tg_host *h);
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
    int rootfd=open(LC_ROOT,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(rootfd<0)goto done;
    struct stat pinnedroot;
    if(fstat(rootfd,&pinnedroot)||pinnedroot.st_ino!=root.st_ino||pinnedroot.st_dev!=root.st_dev){close(rootfd);goto done;}
    DIR *d=fdopendir(rootfd);if(!d){close(rootfd);goto done;}struct dirent *e;
    /* Preflight every earlier flight before deleting anything. */
    ok=1;
    while((e=lc_next_dir(d,&ok))) {
        int n=flight_name(e->d_name);if(!n||n>=plan->latest)continue;
        snprintf(path,sizeof path,LC_ROOT "/%s",e->d_name);
        struct stat s;
        if(fstatat(dirfd(d),e->d_name,&s,AT_SYMLINK_NOFOLLOW)||!S_ISDIR(s.st_mode)||s.st_dev!=root.st_dev||open_tree(&fds,path,1)){ok=0;break;}
    }
    if(latest_flight()!=plan->latest||!lc_unchanged(LC_ROOT "/info/boot_list.json",&boot)||
        !lc_unchanged(LC_ROOT "/info/log_list.json",&logs))ok=0;
    /* Persist the destructive phase before touching a session. A power cut
     * during the earlier prepared phase cannot have deleted any files. */
    if(ok&&!record_cleanup(h,-1,0,0,"prepared","deleting"))ok=0;
    rewinddir(d);
    while(ok&&(e=lc_next_dir(d,&ok))) {
        int n=flight_name(e->d_name);if(!n||n>=plan->latest)continue;
        snprintf(path,sizeof path,LC_ROOT "/%s",e->d_name);
        __system_property_get("init.svc." LC_BB,state);
        if(strcmp(state,"stopped")||latest_flight()!=plan->latest){ok=0;break;}
        if(!clean_tree(dirfd(d),e->d_name,path,root.st_dev,&fds,0))ok=0;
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
    if(!record_cleanup(h,-1,0,0,"deleting","indexes")){ok=0;goto done;}
    /* Files first: an interrupted operation may leave stale index entries,
     * but must never reference a different or active flight by renumbering. */
    if(strcmp(l,logs.p)&&!lc_replace(LC_ROOT "/info/log_list.json",&logs,l,strlen(l)))ok=0;
    if(ok&&strcmp(b,boot.p)&&!lc_replace(LC_ROOT "/info/boot_list.json",&boot,b,strlen(b)))ok=0;
    if(!ok)goto done;
    sync();
done:
    if((stopped_by_us||owned(LC_BB))&&!restore_cleanup_blackbox(h))ok=0;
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

static pthread_mutex_t ctrl_lock=PTHREAD_MUTEX_INITIALIZER;
static unsigned ctrl_wanted,ctrl_applied,ctrl_known,ctrl_pending;
static uint64_t ctrl_revision[CONTROL_COUNT];
static int64_t ctrl_due[CONTROL_COUNT],ctrl_boot_until;
static unsigned ctrl_attempt[CONTROL_COUNT];
static int ctrl_running,ctrl_restore_pending;
static int64_t ctrl_restore_due;

/* A cleanup restore must respect the current request even when all stop
 * verification attempts failed. Hold the config lock through dispatch, and
 * leave pending or newly edited settings to the normal debounced worker. */
static int restore_cleanup_blackbox(const tg_host *h) {
    pthread_mutex_lock(&ctrl_lock);
    int guard=config_lock(h,LOCK_SH);
    lc_snapshot snap;
    if(guard<0||!read_snapshot(h,&snap)){
        release_config(&guard);
        pthread_mutex_unlock(&ctrl_lock);
        TG_LOG(h,TG_WARN,"Cleanup restore deferred: config unavailable");
        return 0;
    }
    int defer=0;
    for(size_t i=0;i<SERVICE_COUNT;++i)if(!strcmp(targets[i].service,LC_BB)){
        unsigned bit=1u<<i;
        defer=!!(snap.mask&bit)||!!(ctrl_pending&bit)||
              !!((snap.mask^ctrl_wanted)&bit)||snap.rev[i]!=ctrl_revision[i];
        break;
    }
    pthread_mutex_unlock(&ctrl_lock);
    int ok=defer||restore_owned_guard(h,LC_BB,&guard);
    release_config(&guard);
    return ok;
}

/* Return success for exactly one operation. OFF for kernel traces releases
 * suppression only; restoring their stock state still requires a power cycle. */
static int apply_control(const tg_host *h,size_t i,int wanted,int *guard) {
    char dev[PROP_VALUE_MAX]={0};__system_property_get("ro.product.device",dev);
    if(strcmp(dev,"e3t_zv902"))return 0;
    if(i<SERVICE_COUNT)return wanted?stop_owned_guard(h,targets[i].service,guard):restore_owned_guard(h,targets[i].service,guard);
    if(!wanted)return 1;
    char perf[PROP_VALUE_MAX]={0};service_state("sys_perf_log",perf);
    if(!strcmp(perf,"running"))TG_LOG(h,TG_WARN,"Performance Log running; it may re-enable kernel tracing");
    return i<SERVICE_COUNT+2?stop_kernel_switch(h,i-SERVICE_COUNT):stop_icc(h);
}

/* Caller holds ctrl_lock. Revisions detect even changes which returned to
 * the previously observed value before the loader sampled the file. */
static void update_controls_locked(const lc_snapshot *snap,int64_t now,int initial) {
    if(initial){ctrl_known=0;ctrl_boot_until=now+BOOT_SETTLE_MS;}
    unsigned changed=initial?ALL_CONTROLS:(snap->mask^ctrl_wanted);
    ctrl_wanted=snap->mask;
    for(size_t i=0;i<CONTROL_COUNT;++i){
        unsigned bit=1u<<i;
        if(ctrl_revision[i]!=snap->rev[i])changed|=bit;
        ctrl_revision[i]=snap->rev[i];
        if(!(changed&bit))continue;
        ctrl_attempt[i]=0;
        if((ctrl_known&bit)&&!((ctrl_applied^ctrl_wanted)&bit)){
            ctrl_pending&=~bit;continue;
        }
        ctrl_pending|=bit;
        int64_t due=now+(initial?BOOT_SETTLE_MS:STABLE_MS);
        ctrl_due[i]=due>ctrl_boot_until?due:ctrl_boot_until;
    }
}
static int refresh_controls_locked(const tg_host *h,int64_t *now) {
    lc_snapshot snap;
    if(!read_snapshot(h,&snap)||(*now=monotonic_ms())<0)return 0;
    update_controls_locked(&snap,*now,0);return 1;
}
/* Caller holds ctrl_lock and has a fresh snapshot. */
static void schedule_cleanup_restore_locked(int64_t now) {
    if(!owned(LC_BB))return;
    for(size_t i=0;i<SERVICE_COUNT;++i)if(!strcmp(targets[i].service,LC_BB)){
        unsigned bit=1u<<i;
        if(!(ctrl_wanted&bit)){
            ctrl_known&=~bit;
            if(!(ctrl_pending&bit)){ctrl_pending|=bit;ctrl_attempt[i]=0;ctrl_due[i]=now+RETRY_MS;}
        }
        break;
    }
}
static int pending_blackbox_restore(void) {
    if(!owned(LC_BB))return 0;
    if(ctrl_restore_pending)return 1;
    for(size_t i=0;i<SERVICE_COUNT;++i)if(!strcmp(targets[i].service,LC_BB)){
        unsigned bit=1u<<i;
        return !!((ctrl_pending&~ctrl_wanted)&bit);
    }
    return 0;
}
static void *stop_worker(void *arg) {
    const tg_host *h=arg;
    unsigned read_attempts=0;
    int need_refresh=0;
    int64_t read_due=0;
    for(;;){
        pthread_mutex_lock(&ctrl_lock);
        if(!ctrl_pending&&!ctrl_restore_pending&&!need_refresh){ctrl_running=0;pthread_mutex_unlock(&ctrl_lock);return NULL;}
        int64_t due=ctrl_restore_pending?ctrl_restore_due:INT64_MAX;
        if(need_refresh&&read_due<due)due=read_due;
        for(size_t i=0;i<CONTROL_COUNT;++i)
            if((ctrl_pending&(1u<<i))&&ctrl_due[i]<due)due=ctrl_due[i];
        if(read_due>due)due=read_due;
        pthread_mutex_unlock(&ctrl_lock);
        if(!wait_until(due))break;
        int64_t wake=monotonic_ms();
        if(wake>=0&&wake<due)continue;
        pthread_mutex_lock(&maintenance_lock);
        pthread_mutex_lock(&ctrl_lock);
        int64_t now;
        /* Serialize the final decision and dispatch against configuration saves.
         * Release the file lock before waiting for a service to settle. */
        int guard=config_lock(h,LOCK_SH);
        if(guard<0||!refresh_controls_locked(h,&now)){
            release_config(&guard);
            int64_t retry_now=monotonic_ms();
            if(retry_now<0||++read_attempts>=MAX_ATTEMPTS){
                if(retry_now>=0&&pending_blackbox_restore()){
                    read_attempts=0;
                    read_due=retry_now+RESTORE_READ_RETRY_MS;
                    pthread_mutex_unlock(&ctrl_lock);pthread_mutex_unlock(&maintenance_lock);
                    TG_LOG(h,TG_WARN,"Blackbox restore config unavailable; retry in one minute");
                    continue;
                }
                ctrl_running=0;pthread_mutex_unlock(&ctrl_lock);pthread_mutex_unlock(&maintenance_lock);
                TG_LOG(h,TG_WARN,"Control config unavailable; toggle or reload to retry");return NULL;
            }
            read_due=retry_now+RETRY_MS;
            pthread_mutex_unlock(&ctrl_lock);pthread_mutex_unlock(&maintenance_lock);
            continue;
        }
        read_attempts=0;read_due=0;need_refresh=0;
        if(ctrl_restore_pending){
            ctrl_restore_pending=0;
            schedule_cleanup_restore_locked(now);
        }
        /* Select only ONE ready control, restoring in reverse service order.
         * Re-read the live settings again before selecting the next control. */
        size_t selected=CONTROL_COUNT;
        for(size_t j=CONTROL_COUNT;j>0;--j){
            size_t i=j-1;unsigned bit=1u<<i;
            if((ctrl_pending&bit)&&!(ctrl_wanted&bit)&&ctrl_due[i]<=now){selected=i;break;}
        }
        if(selected==CONTROL_COUNT)for(size_t i=0;i<CONTROL_COUNT;++i){
            unsigned bit=1u<<i;
            if((ctrl_pending&ctrl_wanted&bit)&&ctrl_due[i]<=now){selected=i;break;}
        }
        if(selected==CONTROL_COUNT){
            release_config(&guard);
            pthread_mutex_unlock(&ctrl_lock);pthread_mutex_unlock(&maintenance_lock);continue;
        }
        size_t i=selected;unsigned bit=1u<<i;int wanted=!!(ctrl_wanted&bit);
        uint64_t rev=ctrl_revision[i];
        ctrl_known&=~bit; /* physical state can now change */
        pthread_mutex_unlock(&ctrl_lock);
        int ok=apply_control(h,i,wanted,&guard);
        release_config(&guard);
        pthread_mutex_lock(&ctrl_lock);
        int fresh=refresh_controls_locked(h,&now);
        int same=ctrl_revision[i]==rev&&!!(ctrl_wanted&bit)==wanted;
        if(ok){
            ctrl_applied=(ctrl_applied&~bit)|(wanted?bit:0);
            ctrl_known|=bit;
        }
        if(same){
            if(ok){ctrl_pending&=~bit;ctrl_attempt[i]=0;}
            else if(++ctrl_attempt[i]>=MAX_ATTEMPTS){
                ctrl_pending&=~bit;
                TG_LOG(h,TG_WARN,"%s: failed after %u attempts; toggle or reload to retry",control_key(i),MAX_ATTEMPTS);
            }else {int64_t retry_now=monotonic_ms();ctrl_due[i]=(retry_now<0?now:retry_now)+RETRY_MS;}
        }
        /* A superseding request keeps its independent deadline. A failed
         * action must never set the applied bit or discard the new request. */
        if(!fresh){
            int64_t retry_now=monotonic_ms();
            if(retry_now<0){ctrl_running=0;pthread_mutex_unlock(&ctrl_lock);pthread_mutex_unlock(&maintenance_lock);return NULL;}
            read_due=retry_now+RETRY_MS;need_refresh=1;
        }
        pthread_mutex_unlock(&ctrl_lock);
        pthread_mutex_unlock(&maintenance_lock);
    }
    pthread_mutex_lock(&ctrl_lock);ctrl_running=0;pthread_mutex_unlock(&ctrl_lock);
    TG_LOG(h,TG_WARN,"Control timer failed; no further changes applied");return NULL;
}
static void start_controls_locked(const tg_host *h) {
    if((ctrl_pending||ctrl_restore_pending)&&!ctrl_running){
        pthread_t tid;ctrl_running=1;
        if(pthread_create(&tid,NULL,stop_worker,(void *)h)){ctrl_running=0;TG_LOG(h,TG_WARN,"Control worker creation failed");}
        else pthread_detach(tid);
    }
}
static void queue_controls(const tg_host *h,int initial) {
    int64_t now;lc_snapshot snap;
    pthread_mutex_lock(&ctrl_lock);
    if(!read_snapshot(h,&snap)||(now=monotonic_ms())<0){
        pthread_mutex_unlock(&ctrl_lock);TG_LOG(h,TG_WARN,"Control settings unavailable; no changes");return;
    }
    update_controls_locked(&snap,now,initial);
    start_controls_locked(h);
    pthread_mutex_unlock(&ctrl_lock);
}
/* Cleanup's temporary stop participates in the same bounded restore worker.
 * Only retry a service we own and which the user is not suppressing. */
static void retry_cleanup_restore(const tg_host *h) {
    pthread_mutex_lock(&ctrl_lock);
    int64_t now;
    if(owned(LC_BB)){
        if(refresh_controls_locked(h,&now))schedule_cleanup_restore_locked(now);
        else if((now=monotonic_ms())>=0){
            /* Keep an obligation to read, not an unverified request to start. */
            ctrl_restore_pending=1;ctrl_restore_due=now+RETRY_MS;
        }
        start_controls_locked(h);
    }
    pthread_mutex_unlock(&ctrl_lock);
}

static const tg_host *mod_host;
static int last_clean;
static uint64_t last_clean_rev;
/* /tmp identifies the first mod start of a boot. A durable, revision-bound
 * waiting record identifies an already claimed scheduled cleanup across UI
 * reloads. The selection-bound boot counter guards unclaimed one-shots. */
#ifndef LC_BOOT_MARKER
#define LC_BOOT_MARKER "/tmp/msx-logcontrol-v040.boot"
#endif
#define LC_BOOT_ID "/proc/sys/kernel/random/boot_id"
static int boot_marker_state(void) {
    struct stat st;
    if(lstat(LC_BOOT_MARKER,&st))return errno==ENOENT?0:-1;
    return S_ISREG(st.st_mode)&&st.st_uid==getuid()?1:-1;
}
static int mark_boot(void) {
    int fd=open(LC_BOOT_MARKER,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return errno==EEXIST&&boot_marker_state()==1;
    close(fd);return 1;
}
static int boot_id(char *id) {
    if(read_switch(LC_BOOT_ID,id,64)<0||strlen(id)!=36)return 0;
    for(size_t i=0;i<36;++i)
        if((i==8||i==13||i==18||i==23)?id[i]!='-':!isxdigit((unsigned char)id[i]))return 0;
    return 1;
}

/* Returns 1 for the exact following boot, 0 for the selection boot, and
 * -1 for a missed or unverifiable boot. Legacy unbound requests fail closed. */
static int next_boot_match(const lc_snapshot *snap,const char *id) {
    char v[32],*end;
    if(strlen(snap->origin)<38||snap->origin[36]!=':')return -1;
    const char *p=snap->origin;
    for(size_t i=0;i<36;++i)
        if((i==8||i==13||i==18||i==23)?p[i]!='-':!isxdigit((unsigned char)p[i]))return -1;
    p+=37;
    if(*p<'0'||*p>'9')return -1;
    errno=0;uintmax_t prior=strtoumax(p,&end,10);
    if(errno||!prior||prior>=UINT32_MAX||*end!=':')return -1;
    p=end+1;
    if(*p<'0'||*p>'9')return -1;
    errno=0;uintmax_t rev=strtoumax(p,&end,10);
    if(errno||*end||rev!=snap->clean_rev)return -1;
    if(!strncmp(snap->origin,id,36))return 0;
    if(read_switch(TG_PATH_BLACKBOX_BOOT_INDEX,v,sizeof v)<0||!numeric(v))return -1;
    errno=0;uintmax_t current=strtoumax(v,&end,10);
    return !errno&&!*end&&current==prior+1?1:-1;
}

static pthread_mutex_t clean_job_lock=PTHREAD_MUTEX_INITIALIZER;
static int clean_pending,clean_queued,clean_cancel_pending,clean_initial_unreadable;
static uint64_t clean_revision,clean_cancel_rev;
static int64_t clean_due;
static void *clean_worker(void *arg);
static void queue_clean_locked(const tg_host *h,int request,uint64_t rev,int64_t now) {
    if(now<0)return;
    clean_queued=request;clean_revision=rev;
    clean_due=now+(request==CLEAN_NOW?STABLE_MS:18000);
    if(clean_pending)return;
    pthread_t tid;clean_pending=1;
    if(pthread_create(&tid,NULL,clean_worker,(void *)h)){
        clean_pending=0;clean_queued=CLEAN_OFF;TG_LOG(h,TG_WARN,"Cleanup worker creation failed");
    }else pthread_detach(tid);
}
/* A lost Now job may be cancelled, never replayed. A newer revision
 * remains eligible for its own full debounce interval. */
static void cancel_lost_now_locked(const tg_host *h,const lc_snapshot *snap) {
    if(!clean_cancel_pending&&!clean_initial_unreadable)return;
    if(snap->clean==CLEAN_NOW&&
       (clean_initial_unreadable||snap->clean_rev==clean_cancel_rev)){
        last_clean=snap->clean;last_clean_rev=snap->clean_rev;
        clean_queued=CLEAN_OFF;
        clean_cancel_pending=1;clean_cancel_rev=snap->clean_rev;
        if(record_cleanup(h,CLEAN_NOW,snap->clean_rev,1,NULL,"cancelled-preflight")){
            last_clean=CLEAN_OFF;clean_cancel_pending=0;
        }
    }else clean_cancel_pending=0;
    clean_initial_unreadable=0;
}
static void observe_clean_locked(const tg_host *h,const lc_snapshot *snap,int64_t now) {
    int changed=last_clean!=snap->clean||last_clean_rev!=snap->clean_rev;
    last_clean=snap->clean;last_clean_rev=snap->clean_rev;
    if(changed&&snap->clean==CLEAN_NOW)queue_clean_locked(h,CLEAN_NOW,snap->clean_rev,now);
    else if(changed)clean_queued=CLEAN_OFF;
}
static void *clean_worker(void *arg) {
    const tg_host *h=arg;
    for(;;){
        pthread_mutex_lock(&clean_job_lock);
        if(!clean_queued){clean_pending=0;pthread_mutex_unlock(&clean_job_lock);return NULL;}
        int64_t due=clean_due;
        pthread_mutex_unlock(&clean_job_lock);
        if(!wait_until(due))break;
        int64_t wake=monotonic_ms();if(wake>=0&&wake<due)continue;
        pthread_mutex_lock(&maintenance_lock);
        pthread_mutex_lock(&clean_job_lock);
        int64_t now;lc_snapshot snap;
        if(!read_snapshot(h,&snap)||(now=monotonic_ms())<0){
            if(clean_queued==CLEAN_NOW){clean_cancel_pending=1;clean_cancel_rev=clean_revision;}
            clean_pending=0;clean_queued=CLEAN_OFF;
            pthread_mutex_unlock(&clean_job_lock);pthread_mutex_unlock(&maintenance_lock);
            TG_LOG(h,TG_WARN,"Cleanup config/clock unavailable; nothing deleted");
            /* Retry only the cancellation record, never the lost destructive job. */
            for(unsigned attempt=0;attempt<MAX_ATTEMPTS;attempt++){
                pthread_mutex_lock(&clean_job_lock);
                if(!clean_cancel_pending){pthread_mutex_unlock(&clean_job_lock);break;}
                if(read_snapshot(h,&snap))cancel_lost_now_locked(h,&snap);
                int pending=clean_cancel_pending;
                pthread_mutex_unlock(&clean_job_lock);
                if(!pending)break;
                if(attempt+1<MAX_ATTEMPTS)sleep(RETRY_MS/1000);
            }
            return NULL;
        }
        observe_clean_locked(h,&snap,now);
        int request=clean_queued;
        int run=request&&now>=clean_due;
        if(run){
            int consume=request!=CLEAN_EACH;
            uint64_t rev=clean_revision;
            clean_queued=CLEAN_OFF;
            run=record_cleanup(h,request,rev,consume,request==CLEAN_NOW?NULL:"waiting","prepared");
            if(run&&consume)last_clean=CLEAN_OFF;
            if(!run){
                TG_LOG(h,TG_WARN,"Cleanup request changed or could not be recorded; nothing deleted");
                if(request==CLEAN_NOW){
                    clean_cancel_pending=1;clean_cancel_rev=rev;
                    lc_snapshot current;
                    if(read_snapshot(h,&current))cancel_lost_now_locked(h,&current);
                }
            }
        }
        pthread_mutex_unlock(&clean_job_lock);
        if(run){
            int ok=clean_blackbox(h);
            lc_snapshot result;
            if(!read_snapshot(h,&result)||
                !record_cleanup(h,-1,0,0,result.result,ok?"complete":
                    !strcmp(result.result,"prepared")?"refused-before-delete":
                    !strcmp(result.result,"indexes")?"incomplete-indexes":"incomplete-deleting"))
                TG_LOG(h,TG_WARN,"Cleanup completion could not be recorded; inspect before retrying");
            retry_cleanup_restore(h);
        }
        pthread_mutex_unlock(&maintenance_lock);
    }
    pthread_mutex_lock(&clean_job_lock);clean_pending=0;clean_queued=CLEAN_OFF;pthread_mutex_unlock(&clean_job_lock);
    TG_LOG(h,TG_WARN,"Cleanup timer failed; nothing deleted");return NULL;
}
__attribute__((visibility("default"))) void tg_mod_changed(int what) {
    if(!mod_host||!(what&TG_CHANGED_CONFIG))return;
    const tg_host *h=mod_host;
    pthread_mutex_lock(&clean_job_lock);
    lc_snapshot snap;int64_t now;
    if(read_snapshot(h,&snap)&&(now=monotonic_ms())>=0){
        int stale=snap.clean==CLEAN_NOW&&(clean_initial_unreadable||
                   (clean_cancel_pending&&snap.clean_rev==clean_cancel_rev));
        cancel_lost_now_locked(h,&snap);
        if(!stale)observe_clean_locked(h,&snap,now);
    }
    pthread_mutex_unlock(&clean_job_lock);
    queue_controls(h,0);
}
__attribute__((visibility("default"))) int tg_mod_init(const tg_host *h) {
    char device[PROP_VALUE_MAX]={0};__system_property_get("ro.product.device",device);
    if(strcmp(device,"e3t_zv902"))return 0;
    mod_host=h;
    (void)lc_health_publish(h,TG_LC_EMMC_LIFE_PATH,TG_LC_EMMC_EOL_PATH);
    lc_snapshot snap;int64_t now;
    int seen=boot_marker_state();
    /* Mark before reading settings: if the first read fails, a later selection
     * of After Each Start must not be mistaken for an existing boot schedule.
     * Only a previously persisted same-boot claim may resume. */
    if(seen==0&&!mark_boot())seen=-1;
    clean_initial_unreadable=1;
    if(read_snapshot(h,&snap)&&(now=monotonic_ms())>=0){
        clean_initial_unreadable=0;
        last_clean=snap.clean;last_clean_rev=snap.clean_rev;
        const char *interrupted=!strcmp(snap.result,"prepared")?"interrupted-before-delete":
            !strcmp(snap.result,"deleting")?"interrupted-deleting":
            !strcmp(snap.result,"indexes")?"interrupted-indexes":NULL;
        if(interrupted){
            TG_LOG(h,TG_WARN,"Previous cleanup %s; inspect before requesting cleanup again",interrupted);
            if(!record_cleanup(h,-1,0,0,snap.result,interrupted))
                TG_LOG(h,TG_WARN,"Could not record interrupted cleanup");
        }
        if(seen>=0){
            if(last_clean==CLEAN_NEXT||last_clean==CLEAN_EACH){
                char id[64],claim[80],suffix[32];
                int n=snprintf(suffix,sizeof suffix,":%d:%" PRIu64,last_clean,last_clean_rev);
                if(n>0&&n<(int)sizeof suffix&&boot_id(id)){
                    snprintf(claim,sizeof claim,"%.36s%s",id,suffix);
                    size_t len=strlen(snap.schedule),tail=strlen(suffix);
                    int waiting=!strcmp(snap.result,"waiting")&&len==36+tail&&
                                !strcmp(snap.schedule+36,suffix);
                    int same_boot=waiting&&!strcmp(snap.schedule,claim);
                    int next=last_clean==CLEAN_NEXT?next_boot_match(&snap,id):0;
                    if(last_clean==CLEAN_NEXT&&(next<0||(waiting&&!same_boot))){
                        /* Never execute a one-shot on a later or unverifiable boot. */
                        if(record_cleanup(h,last_clean,last_clean_rev,1,NULL,"cancelled-missed-boot")){
                            last_clean=CLEAN_OFF;
                            TG_LOG(h,TG_WARN,"Missed one-shot cleanup cancelled; nothing deleted");
                        }else TG_LOG(h,TG_WARN,"Missed cleanup could not be cancelled; nothing deleted");
                    }else if ((last_clean==CLEAN_NEXT&&next==1) ||
                               (last_clean==CLEAN_EACH&&(same_boot||!seen))) {
                        if(same_boot||record_cleanup_ex(h,last_clean,last_clean_rev,0,NULL,"waiting",claim)){
                            pthread_mutex_lock(&clean_job_lock);
                            queue_clean_locked(h,last_clean,last_clean_rev,now);
                            pthread_mutex_unlock(&clean_job_lock);
                        }else TG_LOG(h,TG_WARN,"Cleanup schedule could not be recorded; nothing deleted");
                    }
                }else{
                    /* Without a boot identity a one-shot cannot be safely
                     * associated with its intended boot. Fail closed. */
                    if(last_clean==CLEAN_NEXT&&
                       record_cleanup(h,last_clean,last_clean_rev,1,NULL,"cancelled-no-boot-id"))
                        last_clean=CLEAN_OFF;
                    TG_LOG(h,TG_WARN,"Cleanup boot identity unavailable; nothing deleted");
                }
            }else {
                if(last_clean==CLEAN_NOW){
                    if(record_cleanup(h,last_clean,last_clean_rev,1,NULL,"cancelled-on-restart"))last_clean=CLEAN_OFF;
                    else {clean_cancel_pending=1;clean_cancel_rev=last_clean_rev;}
                }
            }
        }
    }else if(seen==0){
        TG_LOG(h,TG_WARN,"Startup cleanup configuration or clock unavailable; unclaimed After Each Start skipped for this boot");
    }
    queue_controls(h,1);
    return 0;
}
