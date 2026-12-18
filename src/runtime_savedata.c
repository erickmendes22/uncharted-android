/* libSceSaveData on host directories:
 *   <user>/savedata/<user id>/<title id>/<dir name>/        files the game writes
 *   <user>/savedata/<user id>/<title id>/<dir name>.sce_sys/ param.bin, icon0.png
 *   <user>/savedata/<user id>/<title id>.memory/memory.dat  SaveDataMemory
 * A mounted directory appears to the guest as /savedata0../savedata15.
 * Metadata lives beside the directory so the guest's own files are untouched. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <ftw.h>
#else
#include <windows.h>
#endif

#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
#define ERR_NO_MEMORY ((int32_t)0x809F0002)
#define ERR_BUSY ((int32_t)0x809F0003)
#define ERR_NOT_MOUNTED ((int32_t)0x809F0004)
#define ERR_EXISTS ((int32_t)0x809F0007)
#define ERR_NOT_FOUND ((int32_t)0x809F0008)
#define ERR_INTERNAL ((int32_t)0x809F000B)
#define ERR_MOUNT_FULL ((int32_t)0x809F000C)
#define ERR_BAD_MOUNTED ((int32_t)0x809F000D)
#define ERR_INVALID_USER ((int32_t)0x809F0011)
#define ERR_MEMORY_NOT_READY ((int32_t)0x809F0012)
#define MODE_RDONLY 1
#define MODE_CREATE 4
#define MODE_COPY_ICON 16
#define MODE_CREATE2 32
#define SLOTS 16

typedef struct { char data[10]; char pad[6]; } TitleId;
typedef struct { char data[32]; } DirName;
typedef struct { char data[16]; } MountPoint;
typedef struct {
    char title[128], subtitle[128], detail[1024];
    uint32_t user_param; int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
} Param;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; const void *fingerprint;
                 uint64_t blocks; uint32_t mode; uint8_t reserved[32]; } Mount1;
typedef struct { int32_t user; int32_t pad; const DirName *dir; uint64_t blocks; uint32_t mode;
                 uint8_t reserved[32]; int32_t pad2; } Mount2;
typedef struct { MountPoint point; uint64_t required_blocks; uint32_t unused, status; uint8_t reserved[28]; int32_t pad; } MountResult;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t unused;
                 uint8_t reserved[32]; int32_t pad2; } Delete;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t key, order;
                 uint8_t reserved[32]; } SearchCond;
typedef struct { uint64_t blocks, free_blocks; uint8_t reserved[32]; } SearchInfo;
typedef struct { uint32_t hits; int32_t pad; DirName *names; uint32_t names_capacity, set_count;
                 Param *params; SearchInfo *infos; uint8_t reserved[12]; int32_t pad2; } SearchResult;
typedef struct { const void *buffer; uint64_t buffer_size, data_size; uint8_t reserved[32]; } Icon;
_Static_assert(sizeof(Param)==1328,"OrbisSaveDataParam layout");
_Static_assert(sizeof(Mount1)==80 && sizeof(Mount2)==64,"OrbisSaveDataMount layouts");
_Static_assert(sizeof(MountResult)==64,"OrbisSaveDataMountResult layout");
_Static_assert(sizeof(SearchCond)==64 && sizeof(SearchResult)==56,"dir name search layouts");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static atomic_int initialized;
static char title_id[16]="UNKNOWN";
static struct {
    int used, readonly, user;
    char host[700], meta[700];
    TitleId title;
    DirName dir;
} slots[SLOTS];
typedef struct MemorySlot {
    int32_t user;
    uint32_t slot;
    uint64_t size;
    char dir[650];
    struct MemorySlot *next;
} MemorySlot;
static MemorySlot *memory_slots;
static size_t mounts_done, memory_writes;

/* Bloodborne "sound hack" (rainvmaker, from the Diegolix29 shadPS4 fork): the game data
 * save carries a flag at 0x204E of userdata0010; with it clear, parts of the game's audio
 * (e.g. the player's weapon sounds) never play. It is set before the game reads the save.
 * BB_SOUND_HACK=0 leaves saves untouched. */
static void bloodborne_sound_hack(void) {
    static const char *const ids[]={"CUSA00207","CUSA00208","CUSA00299","CUSA00900","CUSA01363","CUSA03014","CUSA03023","CUSA03173"};
    const char *env=getenv("BB_SOUND_HACK");
    if (env && env[0]=='0') return;
    int bloodborne=0;
    for (size_t i=0;i<sizeof(ids)/sizeof(*ids);++i) if (!strcmp(title_id,ids[i])) bloodborne=1;
    if (!bloodborne) return;
    char users[700];
    snprintf(users,sizeof(users),"%s/savedata",runtime_file_user_dir());
    DIR *dir=opendir(users);
    if (!dir) return;
    for (struct dirent *e; (e=readdir(dir));) {
        if (e->d_name[0]=='.') continue;
        char path[1100];
        snprintf(path,sizeof(path),"%s/%s/%s/SPRJ0005/userdata0010",users,e->d_name,title_id);
        FILE *f=fopen(path,"r+b");
        if (!f) continue;
        int old=fseek(f,0x204E,SEEK_SET) ? EOF : fgetc(f);
        if (old!=EOF && old!=1 && !fseek(f,0x204E,SEEK_SET)) {
            fputc(1,f);
            printf("Runtime: Bloodborne sound flag set in %s (was %d)\n",path,old);
        }
        fclose(f);
    }
    closedir(dir);
}
void runtime_savedata_configure(const char *title) {
    if (title && *title) snprintf(title_id,sizeof(title_id),"%s",title);
    bloodborne_sound_hack();
}

static int make_dirs(const char *path) {
    char buffer[700];
    if ((size_t)snprintf(buffer,sizeof(buffer),"%s",path)>=sizeof(buffer)) return -1;
    for (char *p=buffer+1;*p;++p) if (*p=='/') { *p=0; mkdir(buffer,0755); *p='/'; }
    if (!mkdir(buffer,0755)) return 0;
    struct stat st;
    return errno==EEXIST && !stat(buffer,&st) && S_ISDIR(st.st_mode) ? 0 : -1;
}
static void root(int32_t user, const char *title, char *out, size_t size) {
    // Both Elden Ring releases use the same title ID. Keep the upgraded save in place.
    const char *profile=getenv("BB_ELDEN_SAVE_100");
    const char *folder=profile && !strcmp(profile,"1") ? "savedata-gr100" : "savedata";
    snprintf(out,size,"%s/%s/%d/%s",runtime_file_user_dir(),folder,user,title && *title ? title : title_id);
}
static int valid_name(const char *name, size_t max) {
    size_t n=strnlen(name,max);
    if (!n || n==max) return 0;
    for (size_t i=0;i<n;++i) if (name[i]=='/' || name[i]=='\\' || (name[i]=='.' && (i==0 || name[i-1]=='.'))) return 0;
    return 1;
}
static int write_bytes(const char *dir, const char *name, const void *data, size_t size) {
    char path[740], temp[750];
    if ((size_t)snprintf(path,sizeof(path),"%s/%s",dir,name)>=sizeof(path)) return -1;
    snprintf(temp,sizeof(temp),"%s.tmp",path);
    FILE *f=fopen(temp,"wb");
    if (!f) return -1;
    int failed=(size && fwrite(data,1,size,f)!=size) || fflush(f) || fsync(fileno(f));
    if (fclose(f)) failed=1;
#ifdef _WIN32
    if (!failed && !MoveFileExA(temp,path,MOVEFILE_REPLACE_EXISTING)) failed=1;
#else
    if (!failed && rename(temp,path)) failed=1;
#endif
    if (failed) remove(temp);
    return failed ? -1 : 0;
}
static int write_param(const char *meta, const Param *p) {
    Param copy=*p;
    copy.mtime=time(NULL);
    return write_bytes(meta,"param.bin",&copy,sizeof(copy));
}
static int read_param(const char *meta, Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    memset(p,0,sizeof(*p));
    FILE *f=fopen(path,"rb");
    if (!f) return -1;
    size_t n=fread(p,sizeof(*p),1,f); fclose(f);
    struct stat st;
    if (!stat(path,&st)) p->mtime=st.st_mtime;
    return n==1 ? 0 : -1;
}
#ifdef _WIN32
static void remove_tree(const char *path) { compat_remove_tree(path); }
#else
static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw; return remove(path);
}
static void remove_tree(const char *path) { nftw(path,remove_entry,16,FTW_DEPTH|FTW_PHYS); }
#endif

static size_t event_first, event_count;
static ABI int32_t save_initialize(const void *param) {
    (void)param;
    pthread_mutex_lock(&lock);
    initialized=1;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t save_terminate(void) {
    pthread_mutex_lock(&lock);
    if (!initialized) { pthread_mutex_unlock(&lock); return ERR_NOT_INITIALIZED; }
    for (int i=0;i<SLOTS;++i) {
        if (slots[i].used) { pthread_mutex_unlock(&lock); return ERR_BUSY; }
    }
    while (memory_slots) {
        MemorySlot *next=memory_slots->next;
        free(memory_slots);
        memory_slots=next;
    }
    event_first=event_count=0;
    initialized=0;
    pthread_mutex_unlock(&lock);
    return 0;
}
static int32_t mount(int32_t user, const char *title, const DirName *dir, uint32_t mode, MountResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (user<0) return ERR_INVALID_USER;
    if (!dir || !result || !valid_name(dir->data,sizeof(dir->data))) return ERR_PARAMETER;
    char base[600], host[640], meta[680];
    root(user,title,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,dir->data);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir->data);
    pthread_mutex_lock(&lock);
    if (!initialized) { pthread_mutex_unlock(&lock); return ERR_NOT_INITIALIZED; }
    struct stat st;
    int exists=!stat(host,&st) && S_ISDIR(st.st_mode);
    if ((mode & MODE_CREATE) && exists) { pthread_mutex_unlock(&lock); return ERR_EXISTS; }
    if (!(mode & (MODE_CREATE|MODE_CREATE2)) && !exists) { pthread_mutex_unlock(&lock); return ERR_NOT_FOUND; }
    int slot=-1;
    for (int i=0;i<SLOTS;++i) {
        if (slots[i].used && !strcmp(slots[i].host,host)) { pthread_mutex_unlock(&lock); return ERR_BAD_MOUNTED; }
        if (!slots[i].used && slot<0) slot=i;
    }
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_MOUNT_FULL; }
    if (!exists) {
        Param empty={0};
        if (make_dirs(host) || make_dirs(meta) || write_param(meta,&empty)) {
            rmdir(host);
            pthread_mutex_unlock(&lock);
            return ERR_INTERNAL;
        }
    } else if (!(mode & MODE_RDONLY) && make_dirs(meta)) {
        pthread_mutex_unlock(&lock);
        return ERR_INTERNAL;
    }
    char point[32];
    snprintf(point,sizeof(point),"/savedata%d",slot&15);
    if (runtime_file_mount_mode(point,host,(mode & MODE_RDONLY)!=0)) {
        pthread_mutex_unlock(&lock);
        return ERR_MOUNT_FULL;
    }
    slots[slot].used=1;
    slots[slot].readonly=(mode & MODE_RDONLY)!=0;
    slots[slot].user=user;
    slots[slot].dir=*dir;
    snprintf(slots[slot].title.data,sizeof(slots[slot].title.data),"%.9s",title ? title : title_id);
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",host);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",meta);
    memset(result,0,sizeof(*result));
    memcpy(result->point.data,point,strlen(point)+1);
    result->status=exists ? 0 : 1; /* CREATED */
    ++mounts_done;
    pthread_mutex_unlock(&lock);
    printf("Runtime: save data '%s' mounted at %s (%s%s)\n",dir->data,result->point.data,
           exists ? "existing" : "created",(mode & MODE_RDONLY) ? ", read-only" : "");
    return 0;
}
static ABI int32_t save_mount(const Mount1 *m, MountResult *result) {
    if (!m || (m->title && !valid_name(m->title->data,sizeof(m->title->data)))) return ERR_PARAMETER;
    return mount(m->user,m->title ? m->title->data : NULL,m->dir,m->mode,result);
}
static ABI int32_t save_mount2(const Mount2 *m, MountResult *result) {
    if (!m) return ERR_PARAMETER;
    return mount(m->user,NULL,m->dir,m->mode,result);
}
static int slot_of(const MountPoint *point) {
    if (!point || strncmp(point->data,"/savedata",9)) return -1;
    for (int i=0;i<SLOTS;++i) {
        char name[16];
        snprintf(name,sizeof(name),"/savedata%d",i);
        if (slots[i].used && !strncmp(point->data,name,sizeof(point->data))) return i;
    }
    return -1;
}
static ABI int32_t save_umount(const MountPoint *point) {
    pthread_mutex_lock(&lock);
    if (!initialized) { pthread_mutex_unlock(&lock); return ERR_NOT_INITIALIZED; }
    int slot=slot_of(point);
    if (slot>=0) { runtime_file_unmount(point->data); slots[slot].used=0; }
    pthread_mutex_unlock(&lock);
    return slot>=0 ? 0 : ERR_NOT_FOUND;
}
static ABI int32_t save_set_param(const MountPoint *point, uint32_t type, const void *buffer, uint64_t size) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_NOT_MOUNTED; }
    if (slots[slot].readonly) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
    Param p; read_param(slots[slot].meta,&p);
    switch (type) {
    case 0: if (size<sizeof(Param)) goto bad; memcpy(&p,buffer,sizeof(p)); break;     /* ALL */
    case 1: snprintf(p.title,sizeof(p.title),"%.*s",(int)(size<sizeof(p.title) ? size : sizeof(p.title)-1),(const char *)buffer); break;
    case 2: snprintf(p.subtitle,sizeof(p.subtitle),"%.*s",(int)(size<sizeof(p.subtitle) ? size : sizeof(p.subtitle)-1),(const char *)buffer); break;
    case 3: snprintf(p.detail,sizeof(p.detail),"%.*s",(int)(size<sizeof(p.detail) ? size : sizeof(p.detail)-1),(const char *)buffer); break;
    case 4: if (size<4) goto bad; memcpy(&p.user_param,buffer,4); break;
    default: goto bad;
    }
    int failed=write_param(slots[slot].meta,&p);
    pthread_mutex_unlock(&lock);
    return failed ? ERR_INTERNAL : 0;
bad:
    pthread_mutex_unlock(&lock);
    return ERR_PARAMETER;
}
static ABI int32_t save_icon(const MountPoint *point, const Icon *icon) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!icon || !icon->buffer || icon->data_size>icon->buffer_size) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    int32_t r=ERR_NOT_MOUNTED;
    if (slot>=0) {
        r=slots[slot].readonly ? ERR_PARAMETER :
          write_bytes(slots[slot].meta,"icon0.png",icon->buffer,icon->data_size) ? ERR_INTERNAL : 0;
    }
    pthread_mutex_unlock(&lock);
    return r;
}
static ABI int32_t save_delete(const Delete *d) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!d || !d->dir || !valid_name(d->dir->data,sizeof(d->dir->data)) ||
        (d->title && !valid_name(d->title->data,sizeof(d->title->data)))) return ERR_PARAMETER;
    if (d->user<0) return ERR_INVALID_USER;
    char base[600], host[640], meta[680];
    root(d->user,d->title ? d->title->data : NULL,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,d->dir->data);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,d->dir->data);
    struct stat st;
    pthread_mutex_lock(&lock);
    if (!initialized) { pthread_mutex_unlock(&lock); return ERR_NOT_INITIALIZED; }
    for (int i=0;i<SLOTS;++i) {
        if (slots[i].used && !strcmp(slots[i].host,host)) { pthread_mutex_unlock(&lock); return ERR_BUSY; }
    }
    if (stat(host,&st)) { pthread_mutex_unlock(&lock); return ERR_NOT_FOUND; }
    remove_tree(host);
    remove_tree(meta);
    int failed=!stat(host,&st) || !stat(meta,&st);
    pthread_mutex_unlock(&lock);
    printf("Runtime: save data '%s' deleted\n",d->dir->data);
    return failed ? ERR_INTERNAL : 0;
}
/* An existing slot of a save list (slots that do not exist are not listed, as on the console):
 * which = 0 first, 1 last, 2 latest written, 3 oldest, 4 the one named focus.
 * Returns 1 with the slot in out (and its parameters), or -1 when there is none. */
int runtime_savedata_pick(int32_t user, const char *title, const char (*names)[32], uint32_t count,
                          int which, const char *focus, char out[32], void *param_out) {
    char base[600];
    root(user,title,base,sizeof(base));
    int best=-1;
    Param p, best_param;
    memset(&best_param,0,sizeof(best_param));
    for (uint32_t i=0;names && i<count;++i) {
        char name[33]; memcpy(name,names[i],32); name[32]=0;
        if (!valid_name(name,sizeof(name))) continue;
        char host[640], meta[680];
        snprintf(host,sizeof(host),"%s/%s",base,name);
        snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,name);
        struct stat st;
        if (stat(host,&st) || !S_ISDIR(st.st_mode)) continue;
        read_param(meta,&p);
        int better = which==0 ? best<0 : which==1 ? 1 : which==2 ? best<0 || p.mtime>best_param.mtime
                   : which==3 ? best<0 || p.mtime<best_param.mtime : focus && !strncmp(focus,name,32);
        if (better) { best=(int)i; best_param=p; }
    }
    if (best<0) return -1;
    memcpy(out,names[best],32);
    if (param_out) memcpy(param_out,&best_param,sizeof(best_param));
    return 1;
}
/* SQL-LIKE pattern: % any run, _ one character. */
static int like(const char *s, const char *p) {
    if (!*p) return !*s;
    if (*p=='%') { for (;;++s) { if (like(s,p+1)) return 1; if (!*s) return 0; } }
    return *s && (*p=='_' || *p==*s) && like(s+1,p+1);
}
typedef struct { char name[32]; Param param; } Entry;
static uint32_t sort_key, sort_order;
static int compare(const void *a, const void *b) {
    const Entry *x=a, *y=b;
    int c = sort_key==1 ? (x->param.user_param>y->param.user_param)-(x->param.user_param<y->param.user_param)
          : sort_key==3 ? (x->param.mtime>y->param.mtime)-(x->param.mtime<y->param.mtime)
          : strcmp(x->name,y->name);
    return sort_order ? -c : c;
}
static ABI int32_t save_search(const SearchCond *cond, SearchResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!cond || !result || (cond->title && !valid_name(cond->title->data,sizeof(cond->title->data))) ||
        (cond->dir && strnlen(cond->dir->data,sizeof(cond->dir->data))==sizeof(cond->dir->data))) return ERR_PARAMETER;
    if (cond->user<0) return ERR_INVALID_USER;
    char base[600];
    root(cond->user,cond->title ? cond->title->data : NULL,base,sizeof(base));
    Entry *entries=NULL; size_t count=0, capacity=0;
    DIR *d=opendir(base);
    for (struct dirent *e; d && (e=readdir(d));) {
        size_t n=strlen(e->d_name);
        if (e->d_name[0]=='.' || n>=32 || (n>8 && !strcmp(e->d_name+n-8,".sce_sys"))) continue;
        if (cond->dir && cond->dir->data[0] && !like(e->d_name,cond->dir->data)) continue;
        char host[640];
        struct stat st;
        snprintf(host,sizeof(host),"%s/%s",base,e->d_name);
        if (stat(host,&st) || !S_ISDIR(st.st_mode)) continue;
        if (count==capacity) {
            capacity=capacity ? capacity*2 : 16;
            Entry *grown=realloc(entries,capacity*sizeof(*entries));
            if (!grown) { free(entries); closedir(d); return ERR_NO_MEMORY; }
            entries=grown;
        }
        snprintf(entries[count].name,32,"%s",e->d_name);
        char meta[680]; snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,e->d_name);
        read_param(meta,&entries[count].param);
        ++count;
    }
    if (d) closedir(d);
    pthread_mutex_lock(&lock);
    sort_key=cond->key; sort_order=cond->order;
    if (count) qsort(entries,count,sizeof(*entries),compare);
    pthread_mutex_unlock(&lock);
    result->hits=(uint32_t)count;
    uint32_t set=count<result->names_capacity ? (uint32_t)count : result->names_capacity;
    for (uint32_t i=0;i<set;++i) {
        if (result->names) memcpy(result->names[i].data,entries[i].name,32);
        if (result->params) result->params[i]=entries[i].param;
        if (result->infos) { memset(&result->infos[i],0,sizeof(SearchInfo)); result->infos[i].blocks=32768; result->infos[i].free_blocks=16384; }
    }
    result->set_count=set;
    free(entries);
    return 0;
}
/* Slot zero keeps the on-disk path used by the original SaveDataMemory API. */
typedef struct { void *buffer; uint64_t size; int64_t offset; uint8_t reserved[40]; } MemoryData;
typedef struct {
    int32_t user, pad;
    const MemoryData *data;
    Param *param;
    Icon *icon;
    uint32_t slot;
    uint8_t reserved[28];
} MemoryGet;
typedef struct {
    int32_t user, pad;
    const MemoryData *data;
    const Param *param;
    const Icon *icon;
    uint32_t count, slot;
    uint8_t reserved[32];
} MemorySet;
typedef struct {
    uint32_t option;
    int32_t user;
    uint64_t size, icon_size;
    const Param *param;
    const Icon *icon;
    uint32_t slot;
    uint8_t reserved[20];
} MemorySetup;
typedef struct { uint64_t existed_size; uint8_t reserved[16]; } MemoryResult;
typedef struct { int32_t user; uint32_t slot, option; uint8_t reserved[28]; } MemorySync;
_Static_assert(sizeof(MemoryData)==64 && sizeof(MemoryGet)==64 && sizeof(MemorySet)==72,
               "Orbis SaveDataMemory2 request layouts");
_Static_assert(sizeof(MemorySetup)==64 && sizeof(MemoryResult)==24 && sizeof(MemorySync)==40,
               "Orbis SaveDataMemory2 setup and sync layouts");
_Static_assert(offsetof(MemorySetup,slot)==40 && offsetof(MemorySet,slot)==36,
               "Orbis SaveDataMemory2 slot offsets");

static MemorySlot *find_memory(int32_t user, uint32_t slot) {
    for (MemorySlot *m=memory_slots;m;m=m->next)
        if (m->user==user && m->slot==slot) return m;
    return NULL;
}
static int read_icon(const char *dir, Icon *icon, int report_full_size) {
    char path[740];
    snprintf(path,sizeof(path),"%s/icon0.png",dir);
    FILE *f=fopen(path,"rb");
    icon->data_size=0;
    if (!f) return errno==ENOENT ? 0 : -1;
    struct stat st;
    int failed=fstat(fileno(f),&st)!=0;
    if (!failed) {
        uint64_t actual=(uint64_t)st.st_size;
        size_t size=actual<icon->buffer_size ? (size_t)actual : (size_t)icon->buffer_size;
        if (size && fread((void *)icon->buffer,1,size,f)!=size) failed=1;
        if (!failed) icon->data_size=report_full_size ? actual : size;
    }
    if (fclose(f)) failed=1;
    return failed ? -1 : 0;
}
static int32_t setup_memory(const MemorySetup *request, MemoryResult *result, int legacy) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!request || (request->size==0 && legacy) || request->size>INT64_MAX ||
        (request->icon && request->icon->buffer_size && !request->icon->buffer)) return ERR_PARAMETER;
    if (request->user<0) return ERR_INVALID_USER;
    pthread_mutex_lock(&lock);
    if (!initialized) { pthread_mutex_unlock(&lock); return ERR_NOT_INITIALIZED; }

    MemorySlot *m=find_memory(request->user,request->slot);
    char base[600], dir[650], path[680];
    root(request->user,NULL,base,sizeof(base));
    if (request->slot) snprintf(dir,sizeof(dir),"%s.memory/%u",base,request->slot);
    else snprintf(dir,sizeof(dir),"%s.memory",base);
    snprintf(path,sizeof(path),"%s/memory.dat",dir);
    struct stat st;
    int exists=stat(path,&st)==0;
    uint64_t previous=exists ? (uint64_t)st.st_size : 0;
    uint64_t size=request->size>previous ? request->size : previous;
    int32_t status=ERR_INTERNAL;
    int new_file=0;
    MemorySlot *new_slot=NULL;
    if (!m) {
        new_slot=calloc(1,sizeof(*new_slot));
        if (!new_slot) { status=ERR_NO_MEMORY; goto out; }
    }
    if (make_dirs(dir)) goto out;
    FILE *f=fopen(path,"r+b");
    if (!f && errno==ENOENT) { f=fopen(path,"w+b"); new_file=f!=NULL; }
    if (!f) goto out;
#ifdef _WIN32
    int failed=size>previous && _chsize_s(fileno(f),size)!=0;
#else
    int failed=size>previous && ftruncate(fileno(f),(off_t)size)!=0;
#endif
    if (fclose(f)) failed=1;
    if (failed) goto out;

    if (new_file || (request->param && (legacy || (request->option & 1)))) {
        Param empty={0};
        if (write_param(dir,request->param ? request->param : &empty)) goto out;
    }
    if (new_file && request->icon &&
        write_bytes(dir,"icon0.png",request->icon->buffer,(size_t)request->icon->buffer_size)) goto out;

    if (new_slot) {
        m=new_slot;
        m->next=memory_slots;
        memory_slots=m;
        m->user=request->user;
        m->slot=request->slot;
        snprintf(m->dir,sizeof(m->dir),"%s",dir);
    }
    m->size=legacy ? request->size : size;
    if (result) *result=(MemoryResult){.existed_size=previous};
    status=0;
    printf("Runtime: save data memory ready user=%d slot=%u (%llu bytes, existing=%llu)\n",
           m->user,m->slot,(unsigned long long)m->size,(unsigned long long)previous);
out:
    if (status && new_file) remove(path);
    if (status) free(new_slot);
    pthread_mutex_unlock(&lock);
    return status;
}
static int memory_range_valid(const MemorySlot *m, const MemoryData *data) {
    return (data->buffer || !data->size) && data->offset>=0 &&
           (uint64_t)data->offset<=m->size && data->size<=m->size-(uint64_t)data->offset;
}
static int32_t memory_transfer(int32_t user, uint32_t slot, const MemoryData *data, uint32_t count,
                               Param *get_param, Icon *get_icon, const Param *set_param,
                               const Icon *set_icon, int writing) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (user<0) return ERR_INVALID_USER;
    if ((get_icon && get_icon->buffer_size && !get_icon->buffer) ||
        (set_icon && set_icon->buffer_size && !set_icon->buffer)) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    if (!initialized) { pthread_mutex_unlock(&lock); return ERR_NOT_INITIALIZED; }
    MemorySlot *m=find_memory(user,slot);
    if (!m) { pthread_mutex_unlock(&lock); return ERR_MEMORY_NOT_READY; }

    for (uint32_t i=0;i<count;++i) {
        if (!memory_range_valid(m,&data[i])) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
    }
    int failed=0;
    if (count) {
        char path[680];
        snprintf(path,sizeof(path),"%s/memory.dat",m->dir);
        FILE *f=fopen(path,writing ? "r+b" : "rb");
        if (!f) failed=1;
        for (uint32_t i=0;!failed && i<count;++i) {
            const MemoryData *part=&data[i];
            if (!part->size) continue;
#ifdef _WIN32
            failed=_fseeki64(f,part->offset,SEEK_SET)!=0;
#else
            failed=fseeko(f,(off_t)part->offset,SEEK_SET)!=0;
#endif
            if (!failed) {
                size_t n=writing ? fwrite(part->buffer,1,(size_t)part->size,f)
                                 : fread(part->buffer,1,(size_t)part->size,f);
                failed=n!=part->size;
            }
        }
        if (f && fclose(f)) failed=1;
    }
    if (!failed && get_param) failed=read_param(m->dir,get_param);
    if (!failed && get_icon) failed=read_icon(m->dir,get_icon,0);
    if (!failed && set_param) failed=write_param(m->dir,set_param);
    if (!failed && set_icon) failed=write_bytes(m->dir,"icon0.png",set_icon->buffer,(size_t)set_icon->buffer_size);
    if (!failed && writing) ++memory_writes;
    pthread_mutex_unlock(&lock);
    return failed ? ERR_INTERNAL : 0;
}
static ABI int32_t memory_setup(int32_t user, uint64_t size, const Param *param) {
    MemorySetup request={.user=user,.size=size,.param=param};
    return setup_memory(&request,NULL,1);
}
static ABI int32_t memory_setup2(const MemorySetup *request, MemoryResult *result) {
    return setup_memory(request,result,0);
}
static ABI int32_t memory_get(int32_t user, void *buffer, uint64_t size, int64_t offset) {
    MemoryData data={.buffer=buffer,.size=size,.offset=offset};
    return memory_transfer(user,0,&data,1,NULL,NULL,NULL,NULL,0);
}
static ABI int32_t memory_set(int32_t user, void *buffer, uint64_t size, int64_t offset) {
    MemoryData data={.buffer=buffer,.size=size,.offset=offset};
    return memory_transfer(user,0,&data,1,NULL,NULL,NULL,NULL,1);
}
static ABI int32_t memory_get2(const MemoryGet *request) {
    if (!request) return initialized ? ERR_PARAMETER : ERR_NOT_INITIALIZED;
    return memory_transfer(request->user,request->slot,request->data,request->data!=NULL,
                           request->param,request->icon,NULL,NULL,0);
}
static ABI int32_t memory_set2(const MemorySet *request) {
    if (!request) return initialized ? ERR_PARAMETER : ERR_NOT_INITIALIZED;
    uint32_t count=request->count ? request->count : 1;
    return memory_transfer(request->user,request->slot,request->data,request->data ? count : 0,
                           NULL,NULL,request->param,request->icon,1);
}

/* Backups live beside the saves and are published only once the copy is complete.
 * The operations finish synchronously on this host, then enqueue their PS4 events. */
enum { EVENT_UMOUNT_BACKUP=1, EVENT_BACKUP=2, EVENT_MEMORY_SYNC=3 };
typedef struct {
    int32_t user, pad;
    const TitleId *title;
    const DirName *dir;
    const void *fingerprint;
    uint8_t reserved[32];
} BackupRequest;
typedef struct {
    int32_t user, pad;
    const TitleId *title;
    const DirName *dir;
    Param *param;
    Icon *icon;
    uint8_t reserved[32];
} BackupCheck;
typedef struct {
    uint32_t type;
    int32_t error, user, pad;
    TitleId title;
    DirName dir;
    uint8_t reserved[40];
} SaveEvent;
_Static_assert(sizeof(BackupRequest)==64 && sizeof(BackupCheck)==72 && sizeof(SaveEvent)==104,
               "Orbis save backup layouts");
static SaveEvent events[64];

static void push_event(uint32_t type, int32_t status, int32_t user, const TitleId *title, const DirName *dir) {
    const size_t capacity=sizeof(events)/sizeof(events[0]);
    if (event_count==capacity) {
        event_first=(event_first+1)%capacity;
        --event_count;
    }
    events[(event_first+event_count)%capacity]=(SaveEvent){.type=type,.error=status,.user=user,.title=*title,.dir=*dir};
    ++event_count;
}
static ABI int32_t save_event(const void *unused, SaveEvent *event) {
    (void)unused;
    pthread_mutex_lock(&lock);
    int32_t status=ERR_NOT_INITIALIZED;
    if (initialized) {
        status=!event ? ERR_PARAMETER : ERR_NOT_FOUND;
        if (event && event_count) {
            *event=events[event_first];
            event_first=(event_first+1)%(sizeof(events)/sizeof(events[0]));
            --event_count;
            status=0;
        }
    }
    pthread_mutex_unlock(&lock);
    return status;
}

static int copy_file(const char *source, const char *dest) {
    FILE *in=fopen(source,"rb");
    if (!in) return -1;
    FILE *out=fopen(dest,"wb");
    int failed=!out;
    char buffer[32768];
    while (!failed) {
        size_t n=fread(buffer,1,sizeof(buffer),in);
        if (n && fwrite(buffer,1,n,out)!=n) failed=1;
        if (n<sizeof(buffer)) break;
    }
    if (ferror(in)) failed=1;
    if (fclose(in)) failed=1;
    if (out) {
        if (!failed && (fflush(out) || fsync(fileno(out)))) failed=1;
        if (fclose(out)) failed=1;
    }
    return failed ? -1 : 0;
}
static int copy_tree(const char *source, const char *dest) {
    struct stat st;
#ifdef _WIN32
    if (stat(source,&st)) return -1;
#else
    if (lstat(source,&st)) return -1;
#endif
    if (S_ISREG(st.st_mode)) return copy_file(source,dest);
    if (!S_ISDIR(st.st_mode) || mkdir(dest,0755)) return -1;
    DIR *dir=opendir(source);
    if (!dir) return -1;
    int failed=0;
    while (!failed) {
        errno=0;
        struct dirent *e=readdir(dir);
        if (!e) { failed=errno!=0; break; }
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        char from[1024], to[1024];
        if ((size_t)snprintf(from,sizeof(from),"%s/%s",source,e->d_name)>=sizeof(from) ||
            (size_t)snprintf(to,sizeof(to),"%s/%s",dest,e->d_name)>=sizeof(to)) { failed=1; break; }
        failed=copy_tree(from,to)!=0;
    }
    closedir(dir);
    return failed ? -1 : 0;
}
static int copy_metadata(const char *source, const char *dest, int memory) {
    if (mkdir(dest,0755)) return -1;
    const char *names[]={"param.bin","icon0.png","memory.dat"};
    for (size_t i=0;i<(memory ? 3u : 2u);++i) {
        char from[770], to[770];
        snprintf(from,sizeof(from),"%s/%s",source,names[i]);
        snprintf(to,sizeof(to),"%s/%s",dest,names[i]);
        struct stat st;
        if (stat(from,&st)) {
            if (errno==ENOENT && i!=2) continue;
            return -1;
        }
        if (!S_ISREG(st.st_mode) || copy_file(from,to)) return -1;
    }
    return 0;
}
static int save_is_mounted(const char *host) {
    for (int i=0;i<SLOTS;++i) if (slots[i].used && !strcmp(slots[i].host,host)) return 1;
    return 0;
}
static int32_t backup_paths(int32_t user, const TitleId *title, const DirName *dir,
                           char host[700], char meta[700], char parent[630]) {
    if (user<0) return ERR_INVALID_USER;
    if (!dir || !valid_name(dir->data,sizeof(dir->data)) ||
        (title && !valid_name(title->data,sizeof(title->data)))) return ERR_PARAMETER;
    char base[600];
    root(user,title ? title->data : NULL,base,sizeof(base));
    snprintf(host,700,"%s/%s",base,dir->data);
    snprintf(meta,700,"%s/%s.sce_sys",base,dir->data);
    snprintf(parent,630,"%s/.backups",base);
    return 0;
}
/* A previous generation also survives interruption between the two renames. */
static int backup_current(const char *parent, const char *name, char path[700]) {
    snprintf(path,700,"%s/%s",parent,name);
    struct stat st;
    if (!stat(path,&st)) return 1;
    char previous[710];
    snprintf(previous,sizeof(previous),"%s/.%s.old",parent,name);
    if (!stat(previous,&st) && !rename(previous,path)) return 1;
    return 0;
}
static int32_t make_backup(const char *parent, const char *name, const char *source,
                           const char *meta, int memory) {
    struct stat st;
    if (stat(source,&st)) return errno==ENOENT ? ERR_NOT_FOUND : ERR_INTERNAL;
    if (make_dirs(parent)) return ERR_INTERNAL;
    char path[700], stage[710], previous[710], files[740], metadata[740];
    int existed=backup_current(parent,name,path);
    snprintf(stage,sizeof(stage),"%s/.%s.new",parent,name);
    snprintf(previous,sizeof(previous),"%s/.%s.old",parent,name);
    snprintf(files,sizeof(files),"%s/files",stage);
    snprintf(metadata,sizeof(metadata),"%s/meta",stage);
    remove_tree(stage);
    int failed=mkdir(stage,0755) ||
               (memory ? copy_metadata(source,files,1)
                       : copy_tree(source,files) || copy_metadata(meta,metadata,0));
    if (!failed && existed) {
        remove_tree(previous);
        failed=rename(path,previous)!=0;
    }
    if (!failed && rename(stage,path)) {
        failed=1;
        if (existed) rename(previous,path);
    }
    if (failed) remove_tree(stage);
    else if (existed) remove_tree(previous);
    return failed ? ERR_INTERNAL : 0;
}
static ABI int32_t save_backup(const BackupRequest *request) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!request) return ERR_PARAMETER;
    char host[700], meta[700], parent[630];
    int32_t status=backup_paths(request->user,request->title,request->dir,host,meta,parent);
    if (status) return status;
    pthread_mutex_lock(&lock);
    if (!initialized) status=ERR_NOT_INITIALIZED;
    else if (save_is_mounted(host)) status=ERR_BUSY;
    else {
        int32_t result=make_backup(parent,request->dir->data,host,meta,0);
        TitleId title={0};
        snprintf(title.data,sizeof(title.data),"%.9s",request->title ? request->title->data : title_id);
        push_event(EVENT_BACKUP,result,request->user,&title,request->dir);
    }
    pthread_mutex_unlock(&lock);
    return status;
}
static ABI int32_t save_check_backup(const BackupCheck *request) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!request || (request->icon && request->icon->buffer_size && !request->icon->buffer)) return ERR_PARAMETER;
    char host[700], meta[700], parent[630], path[700], metadata[720];
    int32_t status=backup_paths(request->user,request->title,request->dir,host,meta,parent);
    if (status) return status;
    pthread_mutex_lock(&lock);
    if (!initialized) status=ERR_NOT_INITIALIZED;
    else if (save_is_mounted(host)) status=ERR_BUSY;
    else if (!backup_current(parent,request->dir->data,path)) status=ERR_NOT_FOUND;
    else {
        snprintf(metadata,sizeof(metadata),"%s/meta",path);
        if (request->param && read_param(metadata,request->param)) status=ERR_INTERNAL;
        if (!status && request->icon && read_icon(metadata,request->icon,1)) status=ERR_INTERNAL;
    }
    pthread_mutex_unlock(&lock);
    return status;
}
static int rename_if_present(const char *from, const char *to, int *moved) {
    *moved=rename(from,to)==0;
    return !*moved && errno!=ENOENT;
}
static ABI int32_t save_restore_backup(const BackupRequest *request) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!request) return ERR_PARAMETER;
    char host[700], meta[700], parent[630], path[700];
    int32_t status=backup_paths(request->user,request->title,request->dir,host,meta,parent);
    if (status) return status;
    pthread_mutex_lock(&lock);
    if (!initialized) status=ERR_NOT_INITIALIZED;
    else if (save_is_mounted(host)) status=ERR_BUSY;
    else if (!backup_current(parent,request->dir->data,path)) status=ERR_NOT_FOUND;
    else {
        char stage[710], files[740], metadata[740], old_files[740], old_meta[740], new_files[740], new_meta[740];
        snprintf(stage,sizeof(stage),"%s/.%s.restore",parent,request->dir->data);
        snprintf(files,sizeof(files),"%s/files",path);
        snprintf(metadata,sizeof(metadata),"%s/meta",path);
        snprintf(old_files,sizeof(old_files),"%s/old-files",stage);
        snprintf(old_meta,sizeof(old_meta),"%s/old-meta",stage);
        snprintf(new_files,sizeof(new_files),"%s/new-files",stage);
        snprintf(new_meta,sizeof(new_meta),"%s/new-meta",stage);

        /* Recover a previous attempt before reusing its stage. */
        struct stat st;
        if (stat(host,&st) && !stat(old_files,&st)) rename(old_files,host);
        if (stat(meta,&st) && !stat(old_meta,&st)) rename(old_meta,meta);
        remove_tree(stage);
        int moved_files=0, moved_meta=0, installed_files=0;
        int failed=mkdir(stage,0755) || copy_tree(files,new_files) || copy_tree(metadata,new_meta) ||
                   rename_if_present(host,old_files,&moved_files) || rename_if_present(meta,old_meta,&moved_meta);
        if (!failed) {
            installed_files=rename(new_files,host)==0;
            failed=!installed_files || rename(new_meta,meta);
        }
        if (failed) {
            status=ERR_INTERNAL;
            if (installed_files) remove_tree(host);
            int recovered_files=!moved_files || !rename(old_files,host);
            int recovered_meta=!moved_meta || !rename(old_meta,meta);
            if (recovered_files && recovered_meta) remove_tree(stage);
        } else remove_tree(stage);
    }
    pthread_mutex_unlock(&lock);
    return status;
}
static ABI int32_t save_transfer_mount(const BackupRequest *request, MountResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!request || !request->title || !valid_name(request->title->data,sizeof(request->title->data)))
        return ERR_PARAMETER;
    return mount(request->user,request->title->data,request->dir,MODE_RDONLY,result);
}
static ABI int32_t save_umount_backup(const MountPoint *point) {
    pthread_mutex_lock(&lock);
    int32_t status=ERR_NOT_INITIALIZED;
    if (initialized) {
        int slot=slot_of(point);
        status=slot<0 ? ERR_NOT_FOUND : 0;
        if (!status) {
            runtime_file_unmount(point->data);
            slots[slot].used=0;
            if (!slots[slot].readonly) {
                char host[700], meta[700], parent[630];
                int32_t result=backup_paths(slots[slot].user,&slots[slot].title,&slots[slot].dir,host,meta,parent);
                if (!result) result=make_backup(parent,slots[slot].dir.data,host,meta,0);
                push_event(EVENT_UMOUNT_BACKUP,result,slots[slot].user,&slots[slot].title,&slots[slot].dir);
            }
        }
    }
    pthread_mutex_unlock(&lock);
    return status;
}
static ABI int32_t memory_sync(const MemorySync *request) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!request || request->option>1) return ERR_PARAMETER;
    if (request->user<0) return ERR_INVALID_USER;
    pthread_mutex_lock(&lock);
    MemorySlot *m=find_memory(request->user,request->slot);
    int32_t status=!initialized ? ERR_NOT_INITIALIZED : !m ? ERR_MEMORY_NOT_READY : 0;
    if (!status) {
        char base[600], parent[630], memory[680];
        TitleId title={0};
        DirName dir={0};
        root(request->user,NULL,base,sizeof(base));
        snprintf(parent,sizeof(parent),"%s/.backups",base);
        snprintf(memory,sizeof(memory),"%s/memory.dat",m->dir);
        snprintf(title.data,sizeof(title.data),"%.9s",title_id);
        if (request->slot) snprintf(dir.data,sizeof(dir.data),"sce_sdmemory%u",request->slot);
        else snprintf(dir.data,sizeof(dir.data),"sce_sdmemory");
        FILE *f=fopen(memory,"r+b");
        int failed=!f || fsync(fileno(f));
        if (f && fclose(f)) failed=1;
        if (failed) status=ERR_INTERNAL;
        else {
            char name[33];
            snprintf(name,sizeof(name),".memory-%u",request->slot);
            int32_t result=make_backup(parent,name,m->dir,NULL,1);
            push_event(EVENT_MEMORY_SYNC,result,request->user,&title,&dir);
            if (request->option==1) status=result;
        }
    }
    pthread_mutex_unlock(&lock);
    return status;
}

static const RuntimeExport exports[]={
    {"sceSaveDataInitialize",save_initialize}, {"sceSaveDataInitialize2",save_initialize},
    {"sceSaveDataInitialize3",save_initialize}, {"sceSaveDataTerminate",save_terminate},
    {"sceSaveDataMount",save_mount}, {"sceSaveDataMount2",save_mount2}, {"sceSaveDataUmount",save_umount},
    {"sceSaveDataSetParam",save_set_param}, {"sceSaveDataSaveIcon",save_icon}, {"sceSaveDataDelete",save_delete},
    {"sceSaveDataDirNameSearch",save_search},
    {"sceSaveDataSetupSaveDataMemory",memory_setup}, {"sceSaveDataGetSaveDataMemory",memory_get},
    {"sceSaveDataSetSaveDataMemory",memory_set}, {"sceSaveDataSetupSaveDataMemory2",memory_setup2},
    {"sceSaveDataGetSaveDataMemory2",memory_get2}, {"sceSaveDataSetSaveDataMemory2",memory_set2},
    {"sceSaveDataSyncSaveDataMemory",memory_sync}, {"sceSaveDataBackup",save_backup},
    {"sceSaveDataCheckBackupData",save_check_backup}, {"sceSaveDataRestoreBackupData",save_restore_backup},
    {"sceSaveDataGetEventResult",save_event}, {"sceSaveDataTransferringMount",save_transfer_mount},
    {"sceSaveDataUmountWithBackup",save_umount_backup},
};
uintptr_t runtime_savedata_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_savedata_report(void) { printf("Runtime: save data mounts=%zu, memory writes=%zu\n",mounts_done,memory_writes); }

