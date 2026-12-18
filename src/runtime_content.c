/* Offline AppContent provider. Only local, extracted add-ons are listed. */
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#endif
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define INVALID_ID ((int32_t)0x805a1000)
#define NOT_LOADED ((int32_t)0x805a1001)
#define PARAMETER ((int32_t)0x80d90002)
#define BUSY ((int32_t)0x80d90003)
static unsigned refs, initialized, configured;
static uint32_t parameters[5];
static unsigned queries, lists;
void runtime_content_configure(const uint32_t values[5]) {
    if (refs || initialized || (values[0]!=1 && values[0]!=3)) {
        fputs("ERROR: invalid or late content profile\n",stderr); exit(1);
    }
    memcpy(parameters,values,sizeof(parameters)); configured=1;
}
static void require_provider(void) {
    if (!configured) { fputs("STOP: AppContent needs --content-profile\n",stderr); exit(21); }
}
/* System modules: every library this eboot imports is provided by the host
 * runtime, so loading one only tracks a reference count. AppContent (0xb4)
 * additionally requires the configured content profile. */
static unsigned module_refs[0x10000];
static ABI int32_t module_load(uint16_t id) {
    if (!id) return INVALID_ID;
    if (id==0xb4) require_provider();
    if (module_refs[id]==UINT32_MAX) { fputs("STOP: module reference overflow\n",stderr); exit(21); }
    ++module_refs[id];
    if (id==0xb4) { refs=module_refs[id]; printf("Runtime: AppContent host provider loaded; references=%u\n",refs); }
    else printf("Runtime: system module 0x%x loaded (host implementation)\n",id);
    return 0;
}
static ABI int32_t module_loaded(uint16_t id) {
    if (!id) return INVALID_ID;
    return module_refs[id] ? 0 : NOT_LOADED;
}
static ABI int32_t module_unload(uint16_t id) {
    int32_t result=module_loaded(id);
    if (result) return result;
    --module_refs[id];
    if (id==0xb4) { refs=module_refs[id]; if (!refs) initialized=0; }
    return 0;
}
static void require_loaded(void) {
    require_provider();
    if (!refs) { fputs("STOP: AppContent called before module load\n",stderr); exit(21); }
}
typedef struct { char label[20]; uint32_t status; } Addon;
_Static_assert(sizeof(Addon)==24,"AppContent ABI");
static Addon addons[16];
static unsigned count;
static char root[512];
static void scan_addons(void) {
#ifndef _WIN32
    count=0;
    if (!getenv("BB_ELDEN_SAVE_100") ||
        runtime_file_translate("/app0/addcont",root,sizeof root)) return;
    struct stat st;
    if (lstat(root,&st) || !S_ISDIR(st.st_mode)) return;
    DIR *dir=opendir(root);
    if (!dir) return;
    struct dirent *item;
    while(count<16 && (item=readdir(dir))) {
        const char *label=item->d_name;
        if(strlen(label)!=16 || strspn(label,"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=16)continue;
        char path[600];
        snprintf(path,sizeof path,"%s/%.16s",root,label);
        if(lstat(path,&st)||!S_ISDIR(st.st_mode))continue;
        snprintf(path,sizeof path,"%s/%.16s/.er-incomplete",root,label);
        if(!lstat(path,&st)||errno!=ENOENT)continue;
        snprintf(path,sizeof path,"%s/%.16s/sce_sys/param.sfo",root,label);
        if(lstat(path,&st)||!S_ISREG(st.st_mode)||!st.st_size)continue;
        unsigned n=count++;
        while(n && strcmp(addons[n-1].label,label)>0){addons[n]=addons[n-1];--n;}
        addons[n]=(Addon){.status=4};
        memcpy(addons[n].label,label,16);
    }
    closedir(dir);
#endif
}
static ABI int32_t content_init(const unsigned char *init,unsigned char *boot) {
    require_loaded();
    if (!init || !boot) return PARAMETER;
    if (initialized) return BUSY;
    /* Only the reserved-zero init profile is implemented. */
    for (unsigned i=0;i<32;++i) if (init[i]) return PARAMETER;
    memset(boot,0,40); initialized=1;
    scan_addons();
    printf("Runtime: AppContent initialized, local add-ons=%u\n",count);
    return 0;
}
static void require_initialized(void) {
    require_loaded();
    if (!initialized) { fputs("STOP: AppContent query before initialization\n",stderr); exit(21); }
}
static ABI int32_t param_int(uint32_t id,int32_t *out) {
    require_initialized();
    if (id>4 || !out) return PARAMETER;
    memcpy(out,&parameters[id],4); ++queries;
    printf("Runtime: AppContent parameter %u = %d\n",id,*out);
    return 0;
}
static ABI int32_t addon_list(uint32_t service,void *list,uint32_t capacity,uint32_t *hits) {
    require_initialized();
    if(service || ((!capacity || !list) && !hits))return PARAMETER;
    unsigned n=list && capacity && capacity<count ? capacity : count;
    if(list && capacity && n)memcpy(list,addons,sizeof(Addon)*n);
    if(hits)*hits=n;
    ++lists;
    return 0;
}
static int lookup_addon(const char *label) {
    for(unsigned i=0;i<count;i++)if(!strncmp(label,addons[i].label,17))return (int)i;
    return -1;
}
static ABI int32_t addon_info(uint32_t service,const char *label,Addon *out) {
    require_initialized();
    if(service||!label||!out)return PARAMETER;
    int index=lookup_addon(label);
    if(index<0)return (int32_t)0x80d90007;
    memcpy(out,addons+index,sizeof *out);
    return 0;
}
static ABI int32_t addon_mount(uint32_t service,const char *label,char *out) {
    require_initialized();
    if(service||!label||!out)return PARAMETER;
    int index=lookup_addon(label);
    if(index<0)return (int32_t)0x80d90007;
    char host[550],guest[16]={0};
    snprintf(host,sizeof host,"%s/%.16s",root,addons[index].label);
    snprintf(guest,sizeof guest,"/addcont%02u",(unsigned)index%100);
    if(runtime_file_mount_mode(guest,host,1))return BUSY;
    memcpy(out,guest,sizeof guest);
    return 0;
}
static ABI int32_t addon_unmount(const char *path) {
    require_initialized();
    if(!path)return PARAMETER;
    for(unsigned i=0;i<count;i++){
        char guest[16];
        snprintf(guest,sizeof guest,"/addcont%02u",i%100);
        if(!strncmp(path,guest,sizeof guest)){runtime_file_unmount(guest);return 0;}
    }
    return PARAMETER;
}
uintptr_t runtime_content_resolve(const char *name) {
    if (!strcmp(name,"g8cM39EUZ6o#M#N")) return (uintptr_t)module_load;
    if (!strcmp(name,"fMP5NHUOaMk#M#N")) return (uintptr_t)module_loaded;
    if (!strcmp(name,"eR2bZFAAU0Q#M#N")) return (uintptr_t)module_unload;
    if (!strcmp(name,"R9lA82OraNs#c#d")) return (uintptr_t)content_init;
    if (!strcmp(name,"99b82IKXpH4#c#d")) return (uintptr_t)param_int;
    if (!strcmp(name,"VANhIWcqYak#c#d")) return (uintptr_t)addon_mount;
    if (!strcmp(name,"3rHWaV-1KC4#c#d")) return (uintptr_t)addon_unmount;
    if (!strcmp(name,"m47juOmH0VE#c#d")) return (uintptr_t)addon_info;
    if (!strcmp(name,"xnd8BJzAxmk#c#d")) return (uintptr_t)addon_list;
    return 0;
}
void runtime_content_report(void) {
    printf("Runtime: AppContent references=%u, initialized=%u, parameter queries=%u, list queries=%u\n",refs,initialized,queries,lists);
}
