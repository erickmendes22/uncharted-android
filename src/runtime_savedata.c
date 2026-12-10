/* libSceSaveData on host directories:
 *   <user>/savedata/<user id>/<title id>/<dir name>/        files the game writes
 *   <user>/savedata/<user id>/<title id>/<dir name>.sce_sys/ param.bin, icon0.png
 *   <user>/savedata/<user id>/<title id>.memory/memory.dat  SaveDataMemory
 *   <user>/savedata/<user id>/<title id>.backup/<dir name>/ data and metadata snapshots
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
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <ftw.h>
#endif

#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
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
typedef struct { void *buffer; uint64_t buffer_size, data_size; uint8_t reserved[32]; } Icon;
typedef struct {
    int32_t user, pad; const TitleId *title; const DirName *dir;
    Param *param; Icon *icon; uint8_t reserved[32];
} CheckBackup;
typedef struct {
    int32_t user, pad; const TitleId *title; const DirName *dir;
    const void *fingerprint; uint32_t unused; uint8_t reserved[32]; int32_t pad2;
} RestoreBackup;
_Static_assert(sizeof(Param)==1328,"OrbisSaveDataParam layout");
_Static_assert(sizeof(Mount1)==80 && sizeof(Mount2)==64,"OrbisSaveDataMount layouts");
_Static_assert(sizeof(MountResult)==64,"OrbisSaveDataMountResult layout");
_Static_assert(sizeof(SearchCond)==64 && sizeof(SearchResult)==56,"dir name search layouts");
_Static_assert(sizeof(CheckBackup)==72 && sizeof(RestoreBackup)==72,"backup request layouts");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized;
static char title_id[16]="UNKNOWN";
static struct { int used; char host[700], meta[700]; } slots[SLOTS];
static char memory_path[720];
static uint64_t memory_size;
static float backup_progress;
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
    snprintf(buffer,sizeof(buffer),"%s",path);
    for (char *p=buffer+1;*p;++p) if (*p=='/') { *p=0; mkdir(buffer,0755); *p='/'; }
    return mkdir(buffer,0755) && errno!=EEXIST ? -1 : 0;
}
static void root(int32_t user, const char *title, char *out, size_t size) {
    snprintf(out,size,"%s/savedata/%d/%s",runtime_file_user_dir(),user,title && *title ? title : title_id);
}
static int valid_name(const char *name, size_t max) {
    size_t n=strnlen(name,max);
    if (!n || n==max) return 0;
    for (size_t i=0;i<n;++i) if (name[i]=='/' || name[i]=='\\' || (name[i]=='.' && (i==0 || name[i-1]=='.'))) return 0;
    return 1;
}
static void write_param(const char *meta, const Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    FILE *f=fopen(path,"wb");
    if (f) { Param copy=*p; copy.mtime=time(NULL); fwrite(&copy,sizeof(copy),1,f); fclose(f); }
}
static int read_param(const char *meta, Param *p) {
    char path[760]; snprintf(path,sizeof(path),"%s/param.bin",meta);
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

static int copy_file(const char *source, const char *target) {
    FILE *in=fopen(source,"rb");
    if (!in) return -1;
    FILE *out=fopen(target,"wb");
    int result=out ? 0 : -1;
    if (out) {
        unsigned char buffer[16384];
        size_t size;
        while ((size=fread(buffer,1,sizeof(buffer),in))>0) {
            if (fwrite(buffer,1,size,out)!=size) { result=-1; break; }
        }
        if (ferror(in) || fflush(out) || fsync(fileno(out))) result=-1;
        if (fclose(out)) result=-1;
    }
    fclose(in);
    return result;
}

static int copy_tree(const char *source, const char *target, int optional) {
    struct stat st;
#ifdef _WIN32
    if (stat(source,&st))
#else
    if (lstat(source,&st))
#endif
        return optional && errno==ENOENT ? mkdir(target,0755) : -1;
    if (S_ISREG(st.st_mode)) return copy_file(source,target);
    if (!S_ISDIR(st.st_mode) || mkdir(target,0755)) return -1;
    DIR *dir=opendir(source);
    if (!dir) return -1;
    int result=0;
    for (;;) {
        errno=0;
        struct dirent *entry=readdir(dir);
        if (!entry) { result=errno ? -1 : 0; break; }
        if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,"..")) continue;
        char from[1024], to[1024];
        if (snprintf(from,sizeof(from),"%s/%s",source,entry->d_name)>=(int)sizeof(from) ||
            snprintf(to,sizeof(to),"%s/%s",target,entry->d_name)>=(int)sizeof(to) ||
            copy_tree(from,to,0)) { result=-1; break; }
    }
    closedir(dir);
    return result;
}

/* The caller holds the save lock through each rename and copy. */
static void backup_paths(const char *host, char path[700], char previous[720]) {
    const char *name=strrchr(host,'/');
    snprintf(path,700,"%.*s.backup%s",(int)(name-host),host,name);
    snprintf(previous,720,"%.*s.backup/.%s.previous",(int)(name-host),host,name+1);
}
static int move_existing(const char *source, const char *target) {
    if (!rename(source,target)) return 1;
    return errno==ENOENT ? 0 : -1;
}
static int publish_backup(const char *host, const char *meta) {
    char path[700], stage[720], previous[720], data[740], metadata[740];
    backup_paths(host,path,previous);
    const char *name=strrchr(path,'/');
    char parent[700];
    snprintf(parent,sizeof(parent),"%.*s",(int)(name-path),path);
    snprintf(stage,sizeof(stage),"%s/.%s.pending",parent,name+1);
    snprintf(data,sizeof(data),"%s/data",stage);
    snprintf(metadata,sizeof(metadata),"%s/meta",stage);
    if (make_dirs(parent)) return -1;
    remove_tree(stage);
    int result=-1;
    if (mkdir(stage,0755) || copy_tree(host,data,0) || copy_tree(meta,metadata,1)) goto done;

    // Preserve the last complete snapshot until the new one is in place.
    struct stat st;
    if (!stat(path,&st)) remove_tree(previous);
    int moved=move_existing(path,previous);
    if (moved<0) goto done;
    if (rename(stage,path)) {
        if (moved) rename(previous,path);
        goto done;
    }
    remove_tree(previous);
    result=0;
done:
    remove_tree(stage);
    return result;
}

static int32_t locate_backup(int32_t user, const TitleId *title, const DirName *dir,
                             char host[640], char meta[680], char path[720]) {
    if (user<0) return ERR_INVALID_USER;
    if (!dir || !valid_name(dir->data,sizeof(dir->data)) ||
        (title && !valid_name(title->data,sizeof(title->data)))) return ERR_PARAMETER;
    char base[600];
    root(user,title ? title->data : NULL,base,sizeof(base));
    snprintf(host,640,"%s/%s",base,dir->data);
    snprintf(meta,680,"%s/%s.sce_sys",base,dir->data);
    for (int i=0;i<SLOTS;++i)
        if (slots[i].used && !strcmp(slots[i].host,host)) return ERR_BUSY;
    char current[700], previous[720];
    backup_paths(host,current,previous);
    struct stat st;
    snprintf(path,720,"%s",current);
    if (stat(path,&st)) {
        if (errno!=ENOENT) return ERR_INTERNAL;
        snprintf(path,720,"%s",previous);
        if (stat(path,&st)) return errno==ENOENT ? ERR_NOT_FOUND : ERR_INTERNAL;
    }
    return S_ISDIR(st.st_mode) ? 0 : ERR_INTERNAL;
}

static int restore_backup(const char *path, const char *host, const char *meta) {
    char data[740], metadata[740], staged_data[660], staged_meta[700], old_data[660], old_meta[700];
    const char *name=strrchr(host,'/');
    int base_len=(int)(name-host);
    snprintf(data,sizeof(data),"%s/data",path);
    snprintf(metadata,sizeof(metadata),"%s/meta",path);
    snprintf(staged_data,sizeof(staged_data),"%.*s/.%s.restore-data",base_len,host,name+1);
    snprintf(staged_meta,sizeof(staged_meta),"%.*s/.%s.restore-meta",base_len,host,name+1);
    snprintf(old_data,sizeof(old_data),"%.*s/.%s.old-data",base_len,host,name+1);
    snprintf(old_meta,sizeof(old_meta),"%.*s/.%s.old-meta",base_len,host,name+1);
    // Stage both copies before moving any live data. The snapshot remains available for retries.
    remove_tree(staged_data);
    remove_tree(staged_meta);
    int result=-1;
    if (copy_tree(data,staged_data,0) || copy_tree(metadata,staged_meta,0)) goto done;
    struct stat st;
    if (!stat(host,&st)) remove_tree(old_data);
    if (!stat(meta,&st)) remove_tree(old_meta);
    int moved_data=move_existing(host,old_data);
    if (moved_data<0) goto done;
    int moved_meta=move_existing(meta,old_meta);
    if (moved_meta<0 || rename(staged_meta,meta)) goto rollback;
    if (rename(staged_data,host)) {
        remove_tree(meta);
        goto rollback;
    }
    remove_tree(old_data);
    remove_tree(old_meta);
    result=0;
    goto done;
rollback:
    if (moved_data) rename(old_data,host);
    if (moved_meta>0) rename(old_meta,meta);
done:
    remove_tree(staged_data);
    remove_tree(staged_meta);
    return result;
}

static ABI int32_t save_initialize(const void *param) { (void)param; initialized=1; return 0; }
static ABI int32_t save_terminate(void) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    initialized=0; return 0;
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
    if (!exists && (make_dirs(host) || make_dirs(meta))) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    if (!exists) { Param empty={0}; write_param(meta,&empty); }
    slots[slot].used=1;
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",host);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",meta);
    memset(result,0,sizeof(*result));
    char point[32];
    snprintf(point,sizeof(point),"/savedata%d",slot&15);
    memcpy(result->point.data,point,strlen(point)+1);
    result->status=exists ? 0 : 1; /* CREATED */
    runtime_file_mount(result->point.data,host);
    ++mounts_done;
    pthread_mutex_unlock(&lock);
    printf("Runtime: save data '%s' mounted at %s (%s%s)\n",dir->data,result->point.data,
           exists ? "existing" : "created",(mode & MODE_RDONLY) ? ", read-only" : "");
    return 0;
}
static ABI int32_t save_mount(const Mount1 *m, MountResult *result) {
    if (!m) return ERR_PARAMETER;
    return mount(m->user,m->title ? m->title->data : NULL,m->dir,m->mode,result);
}
static ABI int32_t save_mount2(const Mount2 *m, MountResult *result) {
    if (!m) return ERR_PARAMETER;
    return mount(m->user,NULL,m->dir,m->mode,result);
}
static int slot_of(const MountPoint *point) {
    if (!point) return -1;
    for (int i=0;i<SLOTS;++i) {
        if (!slots[i].used) continue;
        char path[16];
        snprintf(path,sizeof(path),"/savedata%d",i);
        if (!strncmp(point->data,path,sizeof(point->data))) return i;
    }
    return -1;
}
static int32_t unmount_save(const MountPoint *point, int backup) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!point) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    int32_t result=ERR_NOT_FOUND;
    if (slot>=0) {
        runtime_file_unmount(point->data);
        slots[slot].used=0;
        result=0;
        if (backup) {
            backup_progress=0;
            if (publish_backup(slots[slot].host,slots[slot].meta)) result=ERR_INTERNAL;
            else backup_progress=1;
        }
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t save_umount(const MountPoint *point) { return unmount_save(point,0); }
static ABI int32_t save_umount_with_backup(const MountPoint *point) { return unmount_save(point,1); }

static int read_backup_icon(const char *meta, Icon *icon) {
    char path[760];
    snprintf(path,sizeof(path),"%s/icon0.png",meta);
    struct stat st;
    if (stat(path,&st)) return errno==ENOENT ? 0 : -1;
    FILE *f=fopen(path,"rb");
    if (!f) return -1;
    icon->data_size=(uint64_t)st.st_size;
    size_t size=icon->buffer_size<icon->data_size ? icon->buffer_size : icon->data_size;
    int result=size && (!icon->buffer || fread(icon->buffer,1,size,f)!=size) ? -1 : 0;
    fclose(f);
    return result;
}
static ABI int32_t save_check_backup(const CheckBackup *check) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!check) return ERR_PARAMETER;
    char host[640], live_meta[680], path[720], meta[740];
    pthread_mutex_lock(&lock);
    int32_t result=locate_backup(check->user,check->title,check->dir,host,live_meta,path);
    if (!result) {
        snprintf(meta,sizeof(meta),"%s/meta",path);
        if ((check->param && read_param(meta,check->param)) ||
            (check->icon && read_backup_icon(meta,check->icon))) result=ERR_INTERNAL;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t save_restore_backup(const RestoreBackup *restore) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!restore) return ERR_PARAMETER;
    char host[640], meta[680], path[720];
    pthread_mutex_lock(&lock);
    int32_t result=locate_backup(restore->user,restore->title,restore->dir,host,meta,path);
    if (!result && restore_backup(path,host,meta)) result=ERR_INTERNAL;
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t save_clear_progress(void) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    pthread_mutex_lock(&lock);
    backup_progress=0;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t save_get_progress(float *progress) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!progress) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    *progress=backup_progress;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t save_set_param(const MountPoint *point, uint32_t type, const void *buffer, uint64_t size) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_NOT_MOUNTED; }
    Param p; read_param(slots[slot].meta,&p);
    switch (type) {
    case 0: if (size<sizeof(Param)) goto bad; memcpy(&p,buffer,sizeof(p)); break;     /* ALL */
    case 1: snprintf(p.title,sizeof(p.title),"%.*s",(int)size,(const char *)buffer); break;
    case 2: snprintf(p.subtitle,sizeof(p.subtitle),"%.*s",(int)size,(const char *)buffer); break;
    case 3: snprintf(p.detail,sizeof(p.detail),"%.*s",(int)size,(const char *)buffer); break;
    case 4: if (size<4) goto bad; memcpy(&p.user_param,buffer,4); break;
    default: goto bad;
    }
    write_param(slots[slot].meta,&p);
    pthread_mutex_unlock(&lock);
    return 0;
bad:
    pthread_mutex_unlock(&lock);
    return ERR_PARAMETER;
}
static ABI int32_t save_icon(const MountPoint *point, const Icon *icon) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!icon || !icon->buffer) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    int32_t r=ERR_NOT_MOUNTED;
    if (slot>=0) {
        char path[700]; snprintf(path,sizeof(path),"%s/icon0.png",slots[slot].meta);
        FILE *f=fopen(path,"wb");
        r=f && fwrite(icon->buffer,1,icon->data_size,f)==icon->data_size ? 0 : ERR_INTERNAL;
        if (f) fclose(f);
    }
    pthread_mutex_unlock(&lock);
    return r;
}
static ABI int32_t save_delete(const Delete *d) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!d || !d->dir || !valid_name(d->dir->data,sizeof(d->dir->data))) return ERR_PARAMETER;
    char base[600], host[640], meta[680];
    root(d->user,d->title ? d->title->data : NULL,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,d->dir->data);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,d->dir->data);
    struct stat st;
    pthread_mutex_lock(&lock);
    int exists=!stat(host,&st);
    if (exists) {
        remove_tree(host);
        remove_tree(meta);
    }
    pthread_mutex_unlock(&lock);
    if (!exists) return ERR_NOT_FOUND;
    printf("Runtime: save data '%s' deleted\n",d->dir->data);
    return 0;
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
    if (!cond || !result) return ERR_PARAMETER;
    char base[600];
    root(cond->user,cond->title ? cond->title->data : NULL,base,sizeof(base));
    Entry *entries=NULL; size_t count=0, capacity=0;
    DIR *d=opendir(base);
    for (struct dirent *e; d && (e=readdir(d));) {
        size_t n=strlen(e->d_name);
        if (e->d_name[0]=='.' || n>=32 || (n>8 && !strcmp(e->d_name+n-8,".sce_sys"))) continue;
        if (cond->dir && cond->dir->data[0] && !like(e->d_name,cond->dir->data)) continue;
        if (count==capacity) { capacity=capacity ? capacity*2 : 16; entries=realloc(entries,capacity*sizeof(*entries)); }
        snprintf(entries[count].name,32,"%s",e->d_name);
        char meta[680]; snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,e->d_name);
        read_param(meta,&entries[count].param);
        ++count;
    }
    if (d) closedir(d);
    sort_key=cond->key; sort_order=cond->order;
    if (count) qsort(entries,count,sizeof(*entries),compare);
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
/* SaveDataMemory: one fixed-size blob per user/title. */
static ABI int32_t memory_setup(int32_t user, uint64_t size, const Param *param) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!size) return ERR_PARAMETER;
    char base[600], dir[640];
    root(user,NULL,base,sizeof(base));
    snprintf(dir,sizeof(dir),"%s.memory",base);
    if (make_dirs(dir)) return ERR_INTERNAL;
    pthread_mutex_lock(&lock);
    snprintf(memory_path,sizeof(memory_path),"%s/memory.dat",dir);
    FILE *f=fopen(memory_path,"r+b");
    if (!f) f=fopen(memory_path,"w+b");
    int32_t r=ERR_INTERNAL;
    if (f) {
        fseek(f,0,SEEK_END);
        if ((uint64_t)ftell(f)<size && ftruncate(fileno(f),(off_t)size)) goto done;
        memory_size=size; r=0;
    done:
        fclose(f);
    }
    if (!r && param) write_param(dir,param);
    pthread_mutex_unlock(&lock);
    if (!r) printf("Runtime: save data memory ready (%llu bytes)\n",(unsigned long long)size);
    return r;
}
static int32_t memory_io(void *buffer, uint64_t size, int64_t offset, int write) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer || offset<0) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    if (!memory_size) { pthread_mutex_unlock(&lock); return ERR_MEMORY_NOT_READY; }
    if ((uint64_t)offset+size>memory_size) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
    FILE *f=fopen(memory_path,"r+b");
    int32_t r=ERR_INTERNAL;
    if (f && !fseek(f,offset,SEEK_SET) &&
        (write ? fwrite(buffer,1,size,f) : fread(buffer,1,size,f))==size) r=0;
    if (f) fclose(f);
    if (!r && write) ++memory_writes;
    pthread_mutex_unlock(&lock);
    return r;
}
static ABI int32_t memory_get(int32_t user, void *buffer, uint64_t size, int64_t offset) { (void)user; return memory_io(buffer,size,offset,0); }
static ABI int32_t memory_set(int32_t user, void *buffer, uint64_t size, int64_t offset) { (void)user; return memory_io(buffer,size,offset,1); }

static const RuntimeExport exports[]={
    {"sceSaveDataInitialize",save_initialize}, {"sceSaveDataInitialize2",save_initialize},
    {"sceSaveDataInitialize3",save_initialize}, {"sceSaveDataTerminate",save_terminate},
    {"sceSaveDataMount",save_mount}, {"sceSaveDataMount2",save_mount2}, {"sceSaveDataUmount",save_umount},
    {"sceSaveDataUmountWithBackup",save_umount_with_backup}, {"sceSaveDataCheckBackupData",save_check_backup},
    {"sceSaveDataRestoreBackupData",save_restore_backup}, {"sceSaveDataClearProgress",save_clear_progress},
    {"sceSaveDataGetProgress",save_get_progress},
    {"sceSaveDataSetParam",save_set_param}, {"sceSaveDataSaveIcon",save_icon}, {"sceSaveDataDelete",save_delete},
    {"sceSaveDataDirNameSearch",save_search},
    {"sceSaveDataSetupSaveDataMemory",memory_setup}, {"sceSaveDataGetSaveDataMemory",memory_get},
    {"sceSaveDataSetSaveDataMemory",memory_set},
};
uintptr_t runtime_savedata_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_savedata_report(void) { printf("Runtime: save data mounts=%zu, memory writes=%zu\n",mounts_done,memory_writes); }

