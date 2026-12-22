#ifndef MOCK_TGD_H
#define MOCK_TGD_H
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#define TG_PATH_STATE "/state"
#define TG_PATH_RUN "/run"
#define TG_PATH_BOOT_RC "/vendor/tinkerglass/boot.rc"
#define TG_FILE_USB_MODE "usb_mode"
#define TG_USB_CONFIG_MODE "tinkerglass"
#define TG_USB_CONFIG_STOCK "rndis,mass_storage,bulk,acm"
#define TG_USB_CONFIG_ADB "acm,adb"
#define TG_USB_FUNCTIONS_CONTROL0 "tgc0"
#define TG_USB_FUNCTIONS_CONTROL1 "tgc1"
#define TG_USB_FUNCTIONS_VIDEO "tgv"
#define TGC_PATH_MAX 512
#define P(buf, abs) tgc_path((buf), sizeof(buf), (abs))
void tgc_join(char *,size_t,const char*,const char*);
void tgc_path(char*,size_t,const char*);
long tgc_read(const char*,char*,size_t);
int tgc_write_atomic(const char*,const void*,size_t,mode_t);
int tgc_exists(const char*);
void tgc_log(char,const char*,const char*,...);
void tgc_sleep_ms(int);
int64_t tgc_mono_ms(void);
int plat_prop_get(const char*,char*,size_t);
int plat_prop_set(const char*,const char*);
int plat_service(const char*,int);
int plat_service_state(const char*,char*,size_t);
int tgd_fail(const char*,...);
#endif
