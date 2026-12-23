/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include "tgc.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

static void set(const char *mod,const char *key,const char *value){
    assert(tgc_cfg_set(mod,1,&key,&value,NULL,NULL,0)==0);
}
static void check(const char *mod,const char *key,const char *expected){
    char value[128];assert(tgc_cfg_get(mod,key,value,sizeof value)>=0);
    assert(!strcmp(value,expected));
}
int main(int argc,char **argv){
    assert(argc==2);assert(!setenv("TG_ROOT",argv[1],1));
    char dir[TGC_PATH_MAX],path[TGC_PATH_MAX],text[8192];
    tgc_path(dir,sizeof dir,TG_PATH_CURRENT);assert(!tgc_mkdirs(dir,0755));
    tgc_join(path,sizeof path,TG_PATH_CURRENT,TG_FILE_SETTINGS);
    assert(!tgc_write_str(path,
        "bool\tmsx_logcontrol\tdisable_log_camera\t0\tCamera\n"
        "live\tmsx_logcontrol\tdisable_log_camera\n"
        "bool\tmsx_logcontrol\tdisable_log_kernel\t0\tKernel\n"
        "live\tmsx_logcontrol\tdisable_log_kernel\n"
        "enum\tmsx_logcontrol\tclean_request\tOff\tClean\tOff|Now|After Next Start|After Each Start\n"
        "live\tmsx_logcontrol\tclean_request\n"
        "bool\texample\ton\t0\tOn\n"
        "live\texample\ton\n"));
    set("msx_logcontrol","disable_log_camera","1");
    check("msx_logcontrol","#lc-rev.disable_log_camera","1");
    set("msx_logcontrol","disable_log_camera","0");
    set("msx_logcontrol","disable_log_camera","1");
    check("msx_logcontrol","disable_log_camera","1");
    check("msx_logcontrol","#lc-rev.disable_log_camera","3");
    set("msx_logcontrol","disable_log_camera","1");
    check("msx_logcontrol","#lc-rev.disable_log_camera","3");
    set("msx_logcontrol","disable_log_kernel","1");
    check("msx_logcontrol","#lc-rev.disable_log_kernel","1");
    check("msx_logcontrol","#lc-rev.disable_log_camera","3");
    set("msx_logcontrol","clean_request","Now");
    set("msx_logcontrol","clean_request","Off");
    set("msx_logcontrol","clean_request","Now");
    check("msx_logcontrol","#lc-rev.clean_request","3");
    tgc_join(path,sizeof path,TG_PATH_CONFIG,"msx_logcontrol.conf");
    assert(tgc_read(path,text,sizeof text)>0);
    strcat(text,"#lc-clean-state=waiting\n#lc-clean-schedule=00000000-0000-0000-0000-000000000001:2:3\n");assert(!tgc_write_str(path,text));
    set("msx_logcontrol","disable_log_kernel","0");
    check("msx_logcontrol","#lc-clean-state","waiting");
    check("msx_logcontrol","#lc-clean-schedule","00000000-0000-0000-0000-000000000001:2:3");
    check("msx_logcontrol","#lc-rev.disable_log_kernel","2");
    /* Origin and revision must share the same atomic config replacement. */
    char bootpath[TGC_PATH_MAX];
    tgc_path(bootpath,sizeof bootpath,"/blackbox/info");assert(!tgc_mkdirs(bootpath,0755));
    tgc_join(bootpath,sizeof bootpath,"/blackbox/info","boot_index");
    assert(!setenv("TG_TEST_BOOT_ID","00000000-0000-0000-0000-000000000001",1));
    const char *ck="clean_request",*cv="After Next Start";
    char bad[128]="sentinel";
    assert(tgc_cfg_set("msx_logcontrol",1,&ck,&cv,NULL,bad,sizeof bad)<0);
    assert(errno==EAGAIN&&!bad[0]);
    const char *unknown="not_a_setting";
    assert(tgc_cfg_set("msx_logcontrol",1,&unknown,&cv,NULL,bad,sizeof bad)<0);
    assert(errno==ENOENT&&!strcmp(bad,unknown));
    check("msx_logcontrol","clean_request","Now");
    check("msx_logcontrol","#lc-rev.clean_request","3");
    assert(!tgc_write_str(bootpath,"127\n"));
    set("msx_logcontrol",ck,cv);
    check("msx_logcontrol","#lc-clean-origin","00000000-0000-0000-0000-000000000001:127:4");
    set("msx_logcontrol",ck,cv);
    check("msx_logcontrol","#lc-clean-origin","00000000-0000-0000-0000-000000000001:127:4");
    set("msx_logcontrol",ck,"Off");
    tgc_join(path,sizeof path,TG_PATH_CONFIG,"msx_logcontrol.conf");
    assert(tgc_read(path,text,sizeof text)>0&&!strstr(text,"#lc-clean-origin="));
    set("example","on","1");
    tgc_join(path,sizeof path,TG_PATH_CONFIG,"example.conf");
    assert(tgc_read(path,text,sizeof text)>0&&!strstr(text,"#lc-rev."));
    tgc_join(path,sizeof path,TG_PATH_CONFIG,".lock");
    assert(!unlink(path));assert(!mkdir(path,0755));
    const char *key="disable_log_camera",*value="0";
    assert(tgc_cfg_set("msx_logcontrol",1,&key,&value,NULL,NULL,0)<0);
    check("msx_logcontrol","disable_log_camera","1");
    assert(!rmdir(path));
    puts("PASS actual shared config writer: per-key revisions, hidden transitions, no-op saves, lock refusal, results preserved and other mods unchanged.");
    return 0;
}
