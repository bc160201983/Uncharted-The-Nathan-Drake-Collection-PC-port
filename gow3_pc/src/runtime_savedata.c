/* libSceSaveData on host directories:
 *   <user>/savedata/<user id>/<title id>/<dir name>/        files the game writes
 *   <user>/savedata/<user id>/<title id>/<dir name>.sce_sys/ param.bin, icon0.png
 *   <user>/savedata/<user id>/<title id>.memory/memory.dat  SaveDataMemory
 * A mounted directory appears to the guest as /savedata0../savedata15.
 * Metadata lives beside the directory so the guest's own files are untouched. */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_achievements.h"
#include "gpu/gow3gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <ftw.h>
#endif

#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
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
static int initialized;
static char title_id[16]="UNKNOWN";
static struct { int used, writable, campaign; char host[700], meta[700], backup[700], name[32]; } slots[SLOTS];
static char memory_path[720];
static uint64_t memory_size;
static size_t mounts_done, memory_writes;

void runtime_savedata_configure(const char *title) {
    if (title && *title) snprintf(title_id,sizeof(title_id),"%s",title);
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

/* 1 Nov 2026 (GitHub #311, a power cut while playing Uncharted 2, the save was gone): on the
 * PS4 a save is committed when the game unmounts it. Here the game writes the files in place,
 * and whatever Windows still held in its cache is lost with the power: the file is left empty
 * or full of zeros. When the game unmounts a save it could write, its files are flushed to the
 * disk and copied to <title>/.backup/<dir>/ (the last good copy; names starting with a dot are
 * not listed as saves). Mounting an existing save puts that copy back first for a file that is
 * empty or all zeros. GOW3_SAVE_BACKUP=0: neither. */
static int backup_enabled(void) {
    static int on=-1;
    if (on<0) { const char *e=getenv("GOW3_SAVE_BACKUP"); on=!(e && e[0]=='0'); }
    return on;
}
/* A file's bytes (*size of them); NULL when it cannot be read. */
static unsigned char *read_all(const char *path, size_t *size) {
    FILE *f=fopen(path,"rb");
    if (!f) return NULL;
    unsigned char *data=NULL;
    size_t n=0, capacity=0;
    for (;;) {
        if (n==capacity) {
            capacity=capacity ? capacity*2 : 1<<16;
            unsigned char *grown=realloc(data,capacity);
            if (!grown) { free(data); fclose(f); return NULL; }
            data=grown;
        }
        size_t got=fread(data+n,1,capacity-n,f);
        if (!got) break;
        n+=got;
    }
    int failed=ferror(f);
    fclose(f);
    if (failed) { free(data); return NULL; }
    *size=n;
    return data;
}
/* What a power cut leaves of a file that had not reached the disk: nothing, or zeros. */
static int usable(const unsigned char *data, size_t size) {
    for (size_t i=0;i<size;++i) if (data[i]) return 1;
    return 0;
}
/* Writes through a temporary file, so the old copy stays whole until the new one is. */
static int write_all(const char *path, const unsigned char *data, size_t size) {
    char tmp[720];
    snprintf(tmp,sizeof(tmp),"%s.tmp",path);
    FILE *f=fopen(tmp,"wb");
    if (!f) return -1;
    int ok=fwrite(data,1,size,f)==size && !fflush(f) && !fsync(fileno(f));
    fclose(f);
#ifdef _WIN32
    ok=ok && MoveFileExA(tmp,path,MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
#else
    ok=ok && !rename(tmp,path);
#endif
    if (!ok) remove(tmp);
    return ok ? 0 : -1;
}
/* Unmount of a save the game could write: its files to the disk, then to the last good copy. */
static void commit(const char *host, const char *backup) {
    DIR *d=opendir(host);
    if (!d) return;
    make_dirs(backup);
    for (struct dirent *e; (e=readdir(d));) {
        if (e->d_name[0]=='.') continue;
        char src[720], dst[720];
        snprintf(src,sizeof(src),"%s/%s",host,e->d_name);
        struct stat st;
        if (stat(src,&st) || !S_ISREG(st.st_mode)) continue;
        FILE *f=fopen(src,"r+b");
        if (f) { fsync(fileno(f)); fclose(f); }
        size_t size=0;
        unsigned char *data=read_all(src,&size);
        if (data && usable(data,size)) {
            snprintf(dst,sizeof(dst),"%s/%s",backup,e->d_name);
            if (write_all(dst,data,size)) printf("Runtime: save data backup of %s failed\n",src);
        }
        free(data);
    }
    closedir(d);
}
/* Mount of an existing save: a file left empty or all zeros comes back from the last good copy. */
static void repair(const char *host, const char *backup, const char *name) {
    DIR *d=opendir(backup);
    if (!d) return;
    for (struct dirent *e; (e=readdir(d));) {
        size_t n=strlen(e->d_name);
        if (e->d_name[0]=='.' || (n>4 && !strcmp(e->d_name+n-4,".tmp"))) continue;
        char src[720], dst[720];
        snprintf(src,sizeof(src),"%s/%s",backup,e->d_name);
        snprintf(dst,sizeof(dst),"%s/%s",host,e->d_name);
        size_t size=0;
        unsigned char *data=read_all(dst,&size);
        const int damaged=data && !usable(data,size);
        free(data);
        if (!damaged) continue;   /* whole, or not there (the game decides about missing files) */
        unsigned char *copy=read_all(src,&size);
        if (copy && usable(copy,size) && !write_all(dst,copy,size))
            printf("Runtime: save data '%s': %s was empty or zeros (an interrupted write), "
                   "restored from the last good copy\n",name,e->d_name);
        free(copy);
    }
    closedir(d);
}

/* A save's param (title, subtitle, date) for the save dialog; 0 when it exists. */
int runtime_savedata_param(int32_t user, const char *dir, void *param) {
    if (!valid_name(dir,32)) return -1;
    char base[600], meta[680];
    root(user,NULL,base,sizeof(base));
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir);
    return read_param(meta,(Param *)param);
}
/* Host path of a save's picture in the save dialog: thumb.png (the game in play when it was
 * written) when there is one, else the game's icon0.png; 0 when named. */
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size) {
    if (!valid_name(dir,32)) return -1;
    char base[600];
    root(user,NULL,base,sizeof(base));
    struct stat st;
    snprintf(out,size,"%s/%s.sce_sys/thumb.png",base,dir);
    if (!stat(out,&st) && st.st_size>0) return 0;
    snprintf(out,size,"%s/%s.sce_sys/icon0.png",base,dir);
    return 0;
}
/* Defined with the Recomp Achievements campaign helpers below. */
static int campaign_invalidate_locked(const char *meta);
/* Deleting a save from the save list (Delete / Triangle): its folders move to
 * savedata-deleted/<user>/<title>/<dir>-<time> beside savedata, so a mistake can be undone by
 * moving them back. 0 when moved; a mounted save is refused. */
int runtime_savedata_trash(int32_t user, const char *dir) {
    if (!valid_name(dir,32)) return -1;
    char base[600], host[640], meta[680], backup[700], trash[700], to[760];
    root(user,NULL,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,dir);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir);
    snprintf(backup,sizeof(backup),"%s/.backup/%s",base,dir);
    pthread_mutex_lock(&lock);
    for (int i=0;i<SLOTS;++i)
        if (slots[i].used && !strcmp(slots[i].host,host)) { pthread_mutex_unlock(&lock); return -1; }
    char stamp[32]; time_t now=time(NULL); struct tm tm;
#ifdef _WIN32
    localtime_s(&tm,&now);
#else
    localtime_r(&now,&tm);
#endif
    strftime(stamp,sizeof(stamp),"%Y%m%d-%H%M%S",&tm);
    snprintf(trash,sizeof(trash),"%s/savedata-deleted/%d/%s/%s-%s",runtime_file_user_dir(),user,title_id,dir,stamp);
    struct stat st;
    int r=stat(host,&st) || make_dirs(trash) ? -1 : 0;
    if (!r) { snprintf(to,sizeof(to),"%s/%s",trash,dir); r=rename(host,to) ? -1 : 0; }
    if (!r && !stat(meta,&st)) { snprintf(to,sizeof(to),"%s/%s.sce_sys",trash,dir); rename(meta,to); }
    if (!r && !stat(backup,&st)) { snprintf(to,sizeof(to),"%s/backup",trash); rename(backup,to); }
    const int campaign_report=!r && campaign_invalidate_locked(meta) ? 0 : -1;
    pthread_mutex_unlock(&lock);
    if (campaign_report>=0) runtime_achievements_campaign(campaign_report);
    printf("Runtime: save data '%s' %s %s\n",dir,r ? "could not be moved to" : "moved to",trash);
    return r;
}
/* Recomp Achievements: a campaign played with cheats or modifications keeps a "modified" file beside its
 * param.bin. Starting the campaign over (0-1%) in that slot without them takes it away; saving a
 * tainted campaign into another slot propagates the mark. The active campaign is tracked by its
 * save's metadata path: a read-only campaign mount is a load and becomes active; a writable one is
 * a save target (adopting its marker only when no other campaign is active or it is the same one).
 * Nothing is persisted when the launcher is not present (runtime_achievements_active). */
static struct { int valid, tainted; char meta[700]; } campaign;
static int campaign_percent(Param *p) {
    p->subtitle[sizeof(p->subtitle)-1]=0;
    return runtime_achievements_percent(p->subtitle);
}
static int campaign_marked(const char *meta) {
    char path[720]; snprintf(path,sizeof(path),"%s/modified",meta);
    struct stat st;
    return !stat(path,&st);
}
static int campaign_marker_write(const char *meta, int marked) { /* save lock held; 0 on success */
    char path[720]; snprintf(path,sizeof(path),"%s/modified",meta);
    if (marked) {
        FILE *f=fopen(path,"w");
        if (!f) return -1;
        int ok=fputs("Played with cheats or modifications: no achievements in this campaign.\n",f)>=0;
        if (fclose(f)!=0) ok=0;
        if (!ok) remove(path);
        return ok ? 0 : -1;
    }
    if (!remove(path)) return 0;
    return errno==ENOENT ? 0 : -1;
}
static void campaign_set_locked(const char *meta, int modified) { /* save lock held */
    campaign.valid=1; campaign.tainted=modified!=0;
    snprintf(campaign.meta,sizeof(campaign.meta),"%s",meta);
}
static int campaign_invalidate_locked(const char *meta) { /* save lock held; 1 when it was active */
    if (!campaign.valid || strcmp(campaign.meta,meta)) return 0;
    campaign.valid=0; campaign.tainted=0; campaign.meta[0]=0;
    return 1;
}
static int campaign_written(const char *meta, Param *p) { /* save lock held; new taint or -1 unchanged */
    if (!runtime_achievements_active()) return -1;
    const int percent=campaign_percent(p);
    if (percent<0) return -1;
    const int start_modified=runtime_achievements_modified_start()!=0;
    const int desired=start_modified || (campaign.valid && campaign.tainted && percent>1);
    int applied=desired;
    if (campaign_marker_write(meta, desired)!=0) {
        printf("Recomp Achievements: could not %s the campaign mark for %s\n",
               desired ? "write" : "clear", meta);
        applied=campaign_marked(meta); /* in-memory follows the marker actually on disk */
    }
    campaign_set_locked(meta, applied);
    return applied;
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
    struct stat st;
    int exists=!stat(host,&st) && S_ISDIR(st.st_mode);
    if ((mode & MODE_CREATE) && exists) return ERR_EXISTS;
    if (!(mode & (MODE_CREATE|MODE_CREATE2)) && !exists) return ERR_NOT_FOUND;
    pthread_mutex_lock(&lock);
    int slot=-1;
    for (int i=0;i<SLOTS;++i) {
        if (slots[i].used && !strcmp(slots[i].host,host)) { pthread_mutex_unlock(&lock); return ERR_BAD_MOUNTED; }
        if (!slots[i].used && slot<0) slot=i;
    }
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_MOUNT_FULL; }
    if (!exists && (make_dirs(host) || make_dirs(meta))) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    if (!exists) { Param empty={0}; write_param(meta,&empty); }
    char backup[700];
    snprintf(backup,sizeof(backup),"%s/.backup/%s",base,dir->data);
    if (exists && backup_enabled()) repair(host,backup,dir->data);
    char point[32];
    snprintf(point,sizeof(point),"/savedata%d",slot&15);
    /* Report success only once the guest path really maps to the folder. */
    if (runtime_file_mount(point,host)) { pthread_mutex_unlock(&lock); return ERR_MOUNT_FULL; }
    slots[slot].used=1;
    slots[slot].writable=!(mode & MODE_RDONLY);
    slots[slot].campaign=0;
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",host);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",meta);
    snprintf(slots[slot].backup,sizeof(slots[slot].backup),"%s",backup);
    snprintf(slots[slot].name,sizeof(slots[slot].name),"%s",dir->data);
    memset(result,0,sizeof(*result));
    memcpy(result->point.data,point,strlen(point)+1);
    result->status=exists ? 0 : 1; /* CREATED */
    ++mounts_done;
    int campaign_load=0, campaign_report=-1;
    /* The games open a save read-only to load it and writable to save. */
    if (exists) {
        Param saved; read_param(meta,&saved);
        const int percent=campaign_percent(&saved);
        slots[slot].campaign=percent>=0;
        if (percent>=0 && runtime_achievements_active()) {
            const int marked=campaign_marked(meta);
            if (mode & MODE_RDONLY) {
                /* A read-only campaign mount is a load: the newest load becomes active. */
                campaign_set_locked(meta, marked);
                campaign_report=campaign.tainted;
                campaign_load=1; /* save_loaded only for the active campaign load */
            } else if (!campaign.valid || !strcmp(campaign.meta,meta)) {
                /* Writable existing campaign: adopt its marker when it is the active campaign,
                 * or when none is active; do not clobber another genuinely active campaign. */
                campaign_set_locked(meta, marked);
                campaign_report=campaign.tainted;
            }
        }
    }
    pthread_mutex_unlock(&lock);
    if (campaign_report>=0) runtime_achievements_campaign(campaign_report);
    if (campaign_load) runtime_achievements_save_loaded();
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
    if (!point || strncmp(point->data,"/savedata",9)) return -1;
    int slot=atoi(point->data+9);
    return slot>=0 && slot<SLOTS && slots[slot].used ? slot : -1;
}
static ABI int32_t save_umount(const MountPoint *point) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    char picture[720]=""; /* gow3 3 Nov 2026: a written save gets the last picture of the game in play */
    if (slot>=0) {
        runtime_file_unmount(point->data);
        if (slots[slot].writable && backup_enabled()) commit(slots[slot].host,slots[slot].backup);
        if (slots[slot].writable) snprintf(picture,sizeof(picture),"%s/thumb.png",slots[slot].meta);
        slots[slot].used=0;
        slots[slot].campaign=0;
        /* The active campaign identity/taint stays: the game unmounts a loaded save and plays on. */
    }
    pthread_mutex_unlock(&lock);
    const int written=picture[0] ? gow3gpu_thumbnail_save(picture) : 0;
    if (written==2) remove(picture); /* an older picture of this save would show another place meanwhile */
    if (written) printf("Runtime: save picture %s (%s)\n",written==1 ? "written" : "waits for play to go on",picture);
    return slot>=0 ? 0 : ERR_NOT_FOUND;
}
static ABI int32_t save_set_param(const MountPoint *point, uint32_t type, const void *buffer, uint64_t size) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer) return ERR_PARAMETER;
    if ((type==0 || type==2) && runtime_achievements_active()) runtime_achievements_look();
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_NOT_MOUNTED; }
    char meta[700]; snprintf(meta,sizeof(meta),"%s",slots[slot].meta);
    Param p; read_param(meta,&p);
    switch (type) {
    case 0: if (size<sizeof(Param)) goto bad; memcpy(&p,buffer,sizeof(p)); break;     /* ALL */
    case 1: snprintf(p.title,sizeof(p.title),"%.*s",(int)size,(const char *)buffer); break;
    case 2: snprintf(p.subtitle,sizeof(p.subtitle),"%.*s",(int)size,(const char *)buffer); break;
    case 3: snprintf(p.detail,sizeof(p.detail),"%.*s",(int)size,(const char *)buffer); break;
    case 4: if (size<4) goto bad; memcpy(&p.user_param,buffer,4); break;
    default: goto bad;
    }
    write_param(slots[slot].meta,&p);
    int campaign_report=-1;
    if (type==0 || type==2) {
        slots[slot].campaign=campaign_percent(&p)>=0;
        campaign_report=campaign_written(meta,&p);
    }
    pthread_mutex_unlock(&lock);
    if (campaign_report>=0) runtime_achievements_campaign(campaign_report);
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
    if (stat(host,&st)) return ERR_NOT_FOUND;
    pthread_mutex_lock(&lock);
    const int campaign_report=campaign_invalidate_locked(meta) ? 0 : -1;
    pthread_mutex_unlock(&lock);
    remove_tree(host);
    remove_tree(meta);
    char backup[700];
    snprintf(backup,sizeof(backup),"%s/.backup/%s",base,d->dir->data);
    remove_tree(backup);
    if (campaign_report>=0) runtime_achievements_campaign(campaign_report);
    printf("Runtime: save data '%s' deleted\n",d->dir->data);
    return 0;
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
    {"sceSaveDataSetParam",save_set_param}, {"sceSaveDataSaveIcon",save_icon}, {"sceSaveDataDelete",save_delete},
    {"sceSaveDataDirNameSearch",save_search},
    {"sceSaveDataSetupSaveDataMemory",memory_setup}, {"sceSaveDataGetSaveDataMemory",memory_get},
    {"sceSaveDataSetSaveDataMemory",memory_set},
};
uintptr_t runtime_savedata_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_savedata_report(void) { printf("Runtime: save data mounts=%zu, memory writes=%zu\n",mounts_done,memory_writes); }

