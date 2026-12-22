#define _GNU_SOURCE
#include <assert.h>
#include <stdlib.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "tgd.h"
#include "usb.c"
static char root[100] = "/tmp/lc-usb-test.XXXXXX";
static char cfg[92], state[92], udc[64], svc[32], dev[32];
static const char *fail_bind, *fail_property;
static int endpoints, writes, fail_none_ack, fail_start;
static int64_t now;
void tgc_path(char *o,size_t n,const char *p){snprintf(o,n,"%s",p);}
void tgc_join(char *o,size_t n,const char *d,const char *f){snprintf(o,n,"%s%s/%s",root,d,f);}
long tgc_read(const char *p,char *o,size_t n){
    if (!strcmp(p,GADGET_UDC)){snprintf(o,n,"%s",udc);return (long)strlen(o);}
    int fd=open(p,O_RDONLY);if(fd<0)return -1;
    ssize_t r=read(fd,o,n-1);close(fd);if(r>=0)o[r]=0;return r;
}
int tgc_write_atomic(const char*p,const void*d,size_t n,mode_t m){
    int fd=open(p,O_WRONLY|O_CREAT|O_TRUNC,m);if(fd<0)return -1;
    ssize_t r=write(fd,d,n);close(fd);return r==(ssize_t)n?0:-1;
}
int tgc_exists(const char*p){if(!strncmp(p,FFS_DIR,strlen(FFS_DIR)))return endpoints||!strcmp(p,FFS_DIR TG_USB_FUNCTIONS_CONTROL0);return access(p,F_OK)==0;}
void tgc_log(char a,const char*b,const char*c,...){(void)a;(void)b;(void)c;}
void tgc_sleep_ms(int ms){now+=ms;}
int64_t tgc_mono_ms(void){return now;}
int plat_prop_get(const char*p,char*o,size_t n){
    const char *v=!strcmp(p,"ro.product.device")?dev:!strcmp(p,"sys.usb.config")?cfg:!strcmp(p,"sys.usb.state")?state:"1";
    snprintf(o,n,"%s",v);return strlen(o);
}
static void bound(const char*m){strcpy(cfg,m);strcpy(state,m);strcpy(udc,"f9100000.usb\n");}
int plat_prop_set(const char*p,const char*v){
    if(strcmp(p,"sys.usb.config"))return 0;
    writes++;
    if(fail_property&&!strcmp(fail_property,v))return -1;
    if(!strcmp(v,"none")){strcpy(cfg,v);if(!fail_none_ack)strcpy(state,v);strcpy(udc,"\n");}
    else if(fail_bind&&!strcmp(fail_bind,v)){strcpy(cfg,v);}
    else bound(v);
    return 0;
}
int plat_service(const char *n,int start){assert(!strcmp(n,SWITCH_SERVICE)&&start);if(fail_start)return -1;strcpy(svc,"running");return 0;}
int plat_service_state(const char *n,char*o,size_t z){assert(!strcmp(n,SWITCH_SERVICE));snprintf(o,z,"%s",svc);return strlen(o);}
int tgd_fail(const char *f,...){(void)f;return 1;}
static void reset(const char *m){
    bound(m);strcpy(svc,"stopped");strcpy(dev,"e3t_zv902");
    fail_bind=fail_property=NULL;writes=fail_none_ack=fail_start=0;endpoints=1;now=0;
    char p[512];request_path(p,sizeof p);unlink(p);setting_path(p,sizeof p);unlink(p);
}
int main(void){
    assert(mkdtemp(root));char p[512];
    snprintf(p,sizeof p,"%s/state",root);assert(!mkdir(p,0700));
    snprintf(p,sizeof p,"%s/run",root);assert(!mkdir(p,0700));
    reset(TG_USB_CONFIG_MODE);assert(live_switch(TG_USB_CONFIG_STOCK));assert(mode_bound(TG_USB_CONFIG_STOCK)&&writes==2);
    reset(TG_USB_CONFIG_STOCK);assert(live_switch(TG_USB_CONFIG_MODE));assert(mode_bound(TG_USB_CONFIG_MODE)&&writes==2);
    reset(TG_USB_CONFIG_ADB);assert(live_switch(TG_USB_CONFIG_STOCK));assert(mode_bound(TG_USB_CONFIG_STOCK));
    reset(TG_USB_CONFIG_MODE);assert(live_switch(TG_USB_CONFIG_MODE)&&writes==0);
    reset(TG_USB_CONFIG_MODE);fail_bind=TG_USB_CONFIG_STOCK;assert(!live_switch(TG_USB_CONFIG_STOCK));assert(mode_bound(TG_USB_CONFIG_MODE));
    reset(TG_USB_CONFIG_STOCK);fail_bind=TG_USB_CONFIG_MODE;assert(!live_switch(TG_USB_CONFIG_MODE));assert(mode_bound(TG_USB_CONFIG_STOCK));
    reset(TG_USB_CONFIG_MODE);fail_property=TG_USB_CONFIG_STOCK;assert(!live_switch(TG_USB_CONFIG_STOCK));assert(mode_bound(TG_USB_CONFIG_MODE));
    reset(TG_USB_CONFIG_MODE);fail_none_ack=1;assert(!live_switch(TG_USB_CONFIG_STOCK));assert(mode_bound(TG_USB_CONFIG_MODE));
    reset("unknown");assert(!live_switch(TG_USB_CONFIG_MODE)&&writes==0);
    reset(TG_USB_CONFIG_MODE);strcpy(dev,"other");assert(!live_switch(TG_USB_CONFIG_STOCK)&&writes==0);
    reset(TG_USB_CONFIG_STOCK);endpoints=0;assert(!live_switch(TG_USB_CONFIG_MODE)&&writes==0);
    reset(TG_USB_CONFIG_MODE);assert(!cmd_usb("live-stock"));assert(writes==0);assert(cmd_usb("live-tg"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_STOCK));
    reset(TG_USB_CONFIG_MODE);assert(cmd_usb_enter());assert(writes==0);
    reset(TG_USB_CONFIG_MODE);fail_start=1;assert(cmd_usb("live-stock"));assert(cmd_usb_enter());assert(writes==0);
    reset(TG_USB_CONFIG_STOCK);assert(!cmd_usb("off"));assert(!usb_mode_enabled());assert(cmd_usb("switch"));assert(!cmd_usb("live-tg"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_MODE)&&!usb_mode_enabled());
    reset(TG_USB_CONFIG_STOCK);assert(!cmd_usb("switch"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_MODE));
    reset(TG_USB_CONFIG_MODE);assert(!cmd_usb("mode-always-stock"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_STOCK)&&!usb_mode_enabled());
    strcpy(svc,"stopped");assert(!cmd_usb("mode-live-stock"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_STOCK)&&usb_mode_enabled());
    strcpy(svc,"stopped");assert(!cmd_usb("mode-live-tg"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_MODE)&&usb_mode_enabled());
    strcpy(svc,"stopped");assert(!cmd_usb("mode-always-stock"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_STOCK)&&!usb_mode_enabled());
    strcpy(svc,"stopped");assert(!cmd_usb("mode-always-tg"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_MODE)&&usb_mode_enabled());
    strcpy(svc,"stopped");assert(!cmd_usb("mode-always-stock"));assert(!cmd_usb_enter());assert(!usb_mode_enabled());
    strcpy(svc,"stopped");assert(!cmd_usb("mode-live-tg"));assert(!cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_MODE)&&usb_mode_enabled());
    reset(TG_USB_CONFIG_MODE);fail_bind=TG_USB_CONFIG_STOCK;assert(!cmd_usb("mode-always-stock"));assert(cmd_usb_enter());assert(mode_bound(TG_USB_CONFIG_MODE)&&!usb_mode_enabled());
    reset(TG_USB_CONFIG_MODE);strcpy(dev,"other");assert(!cmd_usb("mode-always-stock"));assert(cmd_usb_enter());assert(usb_mode_enabled()&&writes==0);
    reset(TG_USB_CONFIG_MODE);int fd=switch_lock();assert(fd>=0);assert(cmd_usb("live-stock"));close(fd);assert(writes==0);
    request_path(p,sizeof p);unlink(p);setting_path(p,sizeof p);unlink(p);
    tgc_join(p,sizeof p,TG_PATH_STATE,"usb-switch.lock");unlink(p);
    snprintf(p,sizeof p,"%s/state",root);rmdir(p);snprintf(p,sizeof p,"%s/run",root);rmdir(p);rmdir(root);
    puts("PASS: live stock/TG/ADB routes, same-mode no-op, both rollbacks, rejected property, missing acknowledgement, unknown device/mode, endpoints, init queue/busy/failure, boot independent, legacy switch, lock.");
}
