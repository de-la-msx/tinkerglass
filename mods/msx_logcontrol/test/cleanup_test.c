#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../logcontrol.c"
int __system_property_set(const char *k,const char *v){(void)k;(void)v;return 0;}
int __system_property_get(const char *k,char *v){(void)k;strcpy(v,"stopped");return 7;}
static lc_file literal(char *s){return(lc_file){.p=s,.n=strlen(s)};}
static char cfgpath[PATH_MAX];
static int cfg_get(const char*m,const char*k,char*out,int cap){(void)m;(void)k;return snprintf(out,cap,"Now");}
static int path_get(int kind,const char*m,char*out,int cap){(void)m;assert(kind==TG_PATH_KIND_CONFIG);return snprintf(out,cap,"%s",cfgpath);}
static void write_file(const char *p,const char *s){FILE *f=fopen(p,"wb");assert(f);assert(fputs(s,f)>=0);assert(!fclose(f));}
int main(int argc,char **argv){
    assert(argc==2);lc_file logs={0};assert(lc_read(argv[1],&logs));
    lc_file boots=literal("{\"boot_list\":[{\"boot_index\":200,\"latest_flight\":1},{\"boot_index\":201,\"latest_flight\":40},{\"boot_index\":202,\"latest_flight\":41},{\"boot_index\":203,\"latest_flight\":42,\"export_boot_index\":204},{\"boot_index\":204,\"latest_flight\":43},{\"boot_index\":205,\"latest_flight\":44,\"boot_index_sync\":[205]}],\"other\":123}");
    lc_plan plan={.latest=44};char *b=NULL,*l=NULL;assert(build_indexes(&boots,&logs,&plan,&b,&l));assert(plan.n==5);assert(!strstr(b,"\"boot_index\":201")&&strstr(b,"\"other\":123"));assert(!strstr(l,"/blackbox/flight0040/")&&!strstr(l,"/blackbox/flight0043/")&&strstr(l,"/blackbox/flight0044/")&&strstr(l,"/blackbox/system/"));
    lc_file bb=literal(b),ll=literal(l);assert(jarray(&bb,"boot_list").a&&jarray(&ll,"log_list").a);
    free(b);free(l);b=l=NULL;
    boots=literal("{\"boot_list\":[{\"boot_index\":201,\"latest_flight\":40},{\"boot_index\":205,\"latest_flight\":44,\"boot_index_sync\":[201,205]}]}");
    plan=(lc_plan){.latest=44};assert(!build_indexes(&boots,&logs,&plan,&b,&l));free(b);free(l);
    lc_free(&logs);
    assert(flight_name("flight0044")==44&&!flight_name("flight0044.old")&&!flight_name("flight_latest"));
    char dir[]="/tmp/lc-fixture-XXXXXX";assert(mkdtemp(dir));
    snprintf(cfgpath,sizeof cfgpath,"%s/settings",dir);
    write_file(cfgpath,"enabled=1\nclean_request=Now\nstop_logd=1\n");
    tg_host h={.cfg_get=cfg_get,.path=path_get};assert(record_cleanup(&h,CLEAN_NOW,0,1,NULL,"running"));
    lc_file cfg;assert(lc_read(cfgpath,&cfg));assert(!strcmp(cfg.p,"enabled=1\nstop_logd=1\nclean_request=Off\n#lc-clean-state=running\n"));lc_free(&cfg);unlink(cfgpath);
    char old[PATH_MAX],empty[PATH_MAX],openfile[PATH_MAX],closed[PATH_MAX],index[PATH_MAX];snprintf(old,sizeof old,"%s/old",dir);assert(!mkdir(old,0700));
    snprintf(empty,sizeof empty,"%s/empty",dir);assert(!mkdir(empty,0700));
    snprintf(openfile,sizeof openfile,"%s/old/busy.log",dir);snprintf(closed,sizeof closed,"%s/closed.log.1",dir);snprintf(index,sizeof index,"%s/flight_latest",dir);
    write_file(openfile,"busy");write_file(closed,"closed");write_file(index,"1");struct stat st;assert(!stat(dir,&st));
    char *open[]={openfile};lc_fds fds={.v=open,.n=1};
    assert(open_tree(&fds,old,1)&&open_tree(&fds,openfile,0));
    int parent=openat(AT_FDCWD,dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC);assert(parent>=0);
    assert(!clean_tree(parent,"old",old,st.st_dev,&fds,0));assert(!access(old,F_OK));
    assert(clean_tree(parent,"empty",empty,st.st_dev,&fds,0));assert(access(empty,F_OK)<0);
    assert(!access(openfile,F_OK)&&!access(closed,F_OK)&&!access(index,F_OK));
    char linkpath[PATH_MAX];snprintf(linkpath,sizeof linkpath,"%s/linked",dir);
    assert(!symlink(old,linkpath));
    assert(!clean_tree(parent,"linked",linkpath,st.st_dev,&fds,0));
    assert(!access(openfile,F_OK)&&!unlink(linkpath));
    assert(!close(parent));
    unlink(openfile);assert(!rmdir(old));unlink(closed);unlink(index);
    char lock[PATH_MAX];snprintf(lock,sizeof lock,"%s/.lock",dir);unlink(lock);rmdir(dir);
    puts("PASS: synthetic log_list, stale IDs, preserved current/shared logs, retained-reference guard, config reset, open-file and index preservation.");
}
