// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* libSceSaveData on host directories:
 *   <user>/savedata/<user id>/<title id>/<dir name>/        files the game writes
 *   <user>/savedata/<user id>/<title id>/<dir name>.sce_sys/ param.bin, icon0.png
 *   <user>/savedata/<user id>/<title id>.memory/memory.dat  SaveDataMemory
 * A mounted directory appears to the guest as /savedata0../savedata15.
 * Metadata lives beside the directory so the guest's own files are untouched. */
#define _GNU_SOURCE
#include "runtime.h"
#include "../gpu/shim/bb_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <errno.h>
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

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
static struct { int used, writable; char host[700], meta[700], dir[36]; } slots[SLOTS];
static char memory_path[720];
static uint64_t memory_size;
static size_t mounts_done, memory_writes;

/* Bloodborne "sound hack" (rainvmaker, from the Diegolix29 shadPS4 fork): the game data
 * save carries a flag at 0x204E of userdata0010; with it clear, parts of the game's audio
 * (menu navigation SFX and player weapon/roll sounds) never play. Bloodborne's own save
 * writer clears 0x204E back to 0 when persisting userdata0010, so we enforce 0x204E=1 at
 * boot across all Bloodborne title IDs, on every SPRJ0005 mount (before the game reads it),
 * and immediately after writable SPRJ0005 unmount (refs #42). BB_SOUND_HACK=0 disables. */
static int is_bloodborne_title(const char *id) {
    static const char *const ids[]={"CUSA00207","CUSA00208","CUSA00299","CUSA00900","CUSA01363","CUSA03014","CUSA03023","CUSA03173","CUSA03179"};
    if (!id || !*id) return 0;
    for (size_t i=0;i<sizeof(ids)/sizeof(*ids);++i) if (!strcmp(id,ids[i])) return 1;
    return 0;
}
static int savedata_sound_hack_off(void) {
    static int off = -1;
    if (off < 0) off = bb_env_off("BB_SOUND_HACK") ? 1 : 0;
    return off;
}
static int savedata_fast_load_on(void) {
    static int on = -1;
    if (on < 0) on = !bb_env_off("BB_FAST_LOAD") ? 1 : 0;
    return on;
}
static int savedata_auto_backup_off(void) {
    static int off = -1;
    if (off < 0) off = bb_env_off("BB_SAVE_AUTO_BACKUP") ? 1 : 0;
    return off;
}
static void ensure_bloodborne_sound_flag_file(const char *path, int log_change) {
    if (savedata_sound_hack_off() || !path || !*path) return;
    FILE *f=fopen(path,"r+b");
    if (!f) return;
    int old=fseek(f,0x204E,SEEK_SET) ? EOF : fgetc(f);
    if (old!=EOF && old!=1 && !fseek(f,0x204E,SEEK_SET)) {
        fputc(1,f);
        fflush(f);
        if (log_change) {
            printf("Runtime: Bloodborne sound flag set in %s (was %d)\n",path,old);
        }
    }
    fclose(f);
}
static void bloodborne_sound_hack(void) {
    static const char *const ids[]={"CUSA00207","CUSA00208","CUSA00299","CUSA00900","CUSA01363","CUSA03014","CUSA03023","CUSA03173","CUSA03179"};
    if (savedata_sound_hack_off()) return;
    if (strcmp(title_id,"UNKNOWN") && !is_bloodborne_title(title_id)) return;
    char users[700];
    snprintf(users,sizeof(users),"%s/savedata",runtime_file_user_dir());
    DIR *dir=opendir(users);
    if (!dir) return;
    for (struct dirent *e; (e=readdir(dir));) {
        if (e->d_name[0]=='.') continue;
        for (size_t i=0;i<sizeof(ids)/sizeof(*ids);++i) {
            char path[1100];
            snprintf(path,sizeof(path),"%s/%s/%s/SPRJ0005/userdata0010",users,e->d_name,ids[i]);
            ensure_bloodborne_sound_flag_file(path,1);
        }
    }
    closedir(dir);
}
void runtime_savedata_configure(const char *title) {
    if (title && *title) snprintf(title_id,sizeof(title_id),"%s",title);
    bloodborne_sound_hack();
}

int runtime_savedata_sync_options(const void *options_128) {
    if (!options_128) return 1;
    pthread_mutex_lock(&lock);
    for (int i=0;i<SLOTS;++i) {
        if (slots[i].used && strstr(slots[i].host,"SPRJ0005")) {
            pthread_mutex_unlock(&lock);
            return 0; /* SLSession currently holds SPRJ0005 mounted; caller retries once unmounted. */
        }
    }
    char cur_title[16];
    snprintf(cur_title,sizeof(cur_title),"%s",title_id);
    char users[700];
    snprintf(users,sizeof(users),"%s/savedata",runtime_file_user_dir());
    DIR *dir=opendir(users);
    if (!dir) {
        pthread_mutex_unlock(&lock);
        return 1;
    }
    static const char *const bb_ids[]={"CUSA00207","CUSA00208","CUSA00299","CUSA00900","CUSA01363","CUSA03014","CUSA03023","CUSA03173","CUSA03179"};
    for (struct dirent *e; (e=readdir(dir));) {
        if (e->d_name[0]=='.') continue;
        for (size_t t=0;t<sizeof(bb_ids)/sizeof(*bb_ids);++t) {
            if (strcmp(cur_title,"UNKNOWN") && strcmp(cur_title,bb_ids[t])) continue;
            char path[1100];
            snprintf(path,sizeof(path),"%s/%s/%s/SPRJ0005/userdata0010",users,e->d_name,bb_ids[t]);
            FILE *f=fopen(path,"r+b");
            if (!f) continue;
            uint32_t ver=0;
            uint8_t cur[0x80];
            if (fread(&ver,1,4,f)==4 && ver==0x1au && fread(cur,1,0x80,f)==0x80) {
                if (memcmp(cur,options_128,0x80)!=0 && !fseek(f,4,SEEK_SET)) {
                    (void)fwrite(options_128,1,0x80,f);
                    fflush(f);
                }
            }
            fclose(f);
        }
    }
    closedir(dir);
    pthread_mutex_unlock(&lock);
    return 1;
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
/* A whole file replaced in one rename (a crash mid-write keeps the old one). */
static int write_atomic(const char *path, const void *data, size_t size) {
    char temp[760]; snprintf(temp,sizeof(temp),"%s.bbtmp",path);
    FILE *f=fopen(temp,"wb");
    if (!f) return -1;
    const int fast=savedata_fast_load_on();
    if (fast) {
        int ok=fwrite(data,1,size,f)==size && !fflush(f);
#ifndef _WIN32
        int sfd=ok ? dup(fileno(f)) : -1;
#else
        int sfd=-1;
#endif
        ok=!fclose(f) && ok;
        if (!ok || rename(temp,path)) { if (sfd>=0) close(sfd); unlink(temp); return -1; }
        runtime_file_async_sync(sfd,path);
        return 0;
    }
    int ok=fwrite(data,1,size,f)==size && !fflush(f) && !fsync(fileno(f));
    ok=!fclose(f) && ok;
    if (!ok || rename(temp,path)) { unlink(temp); return -1; }
    return 0;
}
static void write_param(const char *meta, const Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    Param copy=*p; copy.mtime=time(NULL);
    write_atomic(path,&copy,sizeof(copy));
}
static int read_param(const char *meta, Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    memset(p,0,sizeof(*p));
    FILE *f=fopen(path,"rb");
    if (!f) return -1;
    size_t n=fread(p,sizeof(*p),1,f); fclose(f);
    struct stat st;
    if (!stat(path,&st)) p->mtime=st.st_mtim.tv_sec;
    return n==1 ? 0 : -1;
}
static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw; return remove(path);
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
    if (exists && !strcmp(dir->data,"SPRJ0005")) {
        char u10[760];
        snprintf(u10,sizeof(u10),"%s/userdata0010",host);
        ensure_bloodborne_sound_flag_file(u10,1);
    }
    slots[slot].used=1;
    slots[slot].writable=(mode & MODE_RDONLY) ? 0 : 1;
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",host);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",meta);
    snprintf(slots[slot].dir,sizeof(slots[slot].dir),"%s",dir->data);
    memset(result,0,sizeof(*result));
    char point[32];
    snprintf(point,sizeof(point),"/savedata%d",slot&15);
    memcpy(result->point.data,point,strlen(point)+1);
    result->status=exists ? 0 : 1; /* CREATED */
    if (runtime_file_mount(result->point.data,host)) {
        fprintf(stderr,"Runtime: save data '%s' could not be mounted: mount table full\n",dir->data);
    }
    ++mounts_done;
    const int log_mount = (!exists || mounts_done == 1 || bb_env_on("BB_VERBOSE_RUNTIME"));
    pthread_mutex_unlock(&lock);
    if (log_mount) {
        printf("Runtime: save data '%s' mounted at %s (%s%s)\n",dir->data,result->point.data,
               exists ? "existing" : "created",(mode & MODE_RDONLY) ? ", read-only" : "");
    }
    {
        char ev[128];
        snprintf(ev,sizeof(ev),"%s -> %s%s",dir->data,result->point.data,(mode & MODE_RDONLY) ? " (ro)" : " (rw)");
        runtime_flight_record("SAVE_MNT",ev);
    }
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
/* Background incremental auto-safepoint backup on writable save unmounts (BB_SAVE_AUTO_BACKUP=0
 * disables). Copies only changed files atomically via .bbtmp + rename into
 * <user>/savedata_backups/auto_safepoint/<dir_name>/ so the game thread never stalls and a crash
 * mid-backup never corrupts the previous safepoint. */
typedef struct {
    char host[700];
    char meta[700];
    char dir_name[36];
    int force_all;
    time_t stamp;
} SafepointJob;

static pthread_mutex_t safepoint_lock=PTHREAD_MUTEX_INITIALIZER;
static int safepoint_in_flight;
static int safepoint_session_done;
static uint32_t safepoint_last_playtime;
static time_t safepoint_last_time;

static void copy_file_atomic(const char *src, const char *dst, int force) {
    struct stat sst, dst_st;
    if (stat(src,&sst)!=0 || !S_ISREG(sst.st_mode)) return;
    if (!force && stat(dst,&dst_st)==0 && S_ISREG(dst_st.st_mode) &&
        dst_st.st_size==sst.st_size &&
        (dst_st.st_mtim.tv_sec>sst.st_mtim.tv_sec ||
         (dst_st.st_mtim.tv_sec==sst.st_mtim.tv_sec &&
          dst_st.st_mtim.tv_nsec>=sst.st_mtim.tv_nsec))) {
        return;
    }
    char tmp[1100];
    snprintf(tmp,sizeof(tmp),"%s.bbtmp",dst);
    FILE *in=fopen(src,"rb");
    if (!in) return;
    FILE *out=fopen(tmp,"wb");
    if (!out) { fclose(in); return; }
    unsigned char buf[65536];
    int ok=1;
    for (;;) {
        size_t n=fread(buf,1,sizeof(buf),in);
        if (n>0 && fwrite(buf,1,n,out)!=n) { ok=0; break; }
        if (n<sizeof(buf)) { if (ferror(in)) ok=0; break; }
    }
    if (fflush(out)!=0) ok=0;
    if (fclose(out)!=0) ok=0;
    fclose(in);
    if (!ok) { unlink(tmp); return; }
    if (rename(tmp,dst)!=0) unlink(tmp);
}

static void copy_dir_incremental(const char *src_dir, const char *dst_dir, int force) {
    if (!src_dir || !*src_dir) return;
    if (make_dirs(dst_dir)!=0) return;
    DIR *d=opendir(src_dir);
    if (!d) return;
    for (struct dirent *e; (e=readdir(d));) {
        if (e->d_name[0]=='.') continue;
        size_t len=strlen(e->d_name);
        if (len>6 && !strcmp(e->d_name+len-6,".bbtmp")) continue;
        char sfile[1024], dfile[1024];
        snprintf(sfile,sizeof(sfile),"%s/%s",src_dir,e->d_name);
        snprintf(dfile,sizeof(dfile),"%s/%s",dst_dir,e->d_name);
        copy_file_atomic(sfile,dfile,force);
    }
    closedir(d);
}

static void remove_tree_bounded(const char *path, int depth) {
    if (!path || !*path || depth > 4) return;
    DIR *d=opendir(path);
    if (!d) { unlink(path); return; }
    struct dirent *e;
    while ((e=readdir(d))!=NULL) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        char child[1024];
        snprintf(child,sizeof(child),"%s/%s",path,e->d_name);
        struct stat st;
        if (stat(child,&st)==0 && S_ISDIR(st.st_mode)) remove_tree_bounded(child,depth+1);
        else unlink(child);
    }
    closedir(d);
    rmdir(path);
}

static int cmp_str_asc(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void prune_rotating_history(const char *hist_root, int keep) {
    if (keep < 1) keep = 1;
    DIR *d=opendir(hist_root);
    if (!d) return;
    char *names[128];
    int count=0;
    struct dirent *e;
    while ((e=readdir(d))!=NULL && count<128) {
        if (e->d_name[0]=='.') continue;
        /* Match YYYYMMDD-HHMMSS snapshots only so unrelated user files are untouched. */
        if (strlen(e->d_name)!=15 || e->d_name[8]!='-') continue;
        names[count++]=strdup(e->d_name);
    }
    closedir(d);
    if (count > keep) {
        qsort(names,(size_t)count,sizeof(names[0]),cmp_str_asc);
        for (int i=0;i<count-keep;++i) {
            char victim[1024];
            snprintf(victim,sizeof(victim),"%s/%s",hist_root,names[i]);
            remove_tree_bounded(victim,0);
        }
    }
    for (int i=0;i<count;++i) free(names[i]);
}

static void write_safepoint_meta(const char *meta_json, const char *name, const char *type,
                                 const char *ts) {
    char json[256];
    int jlen=snprintf(json,sizeof(json),
                      "{\n  \"name\": \"%s\",\n  \"backup_type\": \"%s\",\n  \"timestamp\": \"%s\"\n}\n",
                      name,type,ts);
    if (jlen>0 && (size_t)jlen<sizeof(json)) {
        char jtmp[920];
        snprintf(jtmp,sizeof(jtmp),"%s.bbtmp",meta_json);
        FILE *fm=fopen(jtmp,"wb");
        if (fm) {
            int ok=fwrite(json,1,(size_t)jlen,fm)==(size_t)jlen && !fflush(fm);
            ok=!fclose(fm) && ok;
            if (ok) {
                if (rename(jtmp,meta_json)!=0) unlink(jtmp);
            } else {
                unlink(jtmp);
            }
        }
    }
}

static void *safepoint_worker(void *arg) {
    SafepointJob *job=(SafepointJob *)arg;
    char root_dir[800], bdir[860], bmeta[880], meta_json[860];
    snprintf(root_dir,sizeof(root_dir),"%s/savedata_backups/auto_safepoint",runtime_file_user_dir());
    snprintf(bdir,sizeof(bdir),"%s/%s",root_dir,job->dir_name);
    snprintf(bmeta,sizeof(bmeta),"%s/%s.sce_sys",root_dir,job->dir_name);
    snprintf(meta_json,sizeof(meta_json),"%s/meta.json",root_dir);
    copy_dir_incremental(job->host,bdir,job->force_all);
    copy_dir_incremental(job->meta,bmeta,job->force_all);
    struct tm tm_buf;
    localtime_r(&job->stamp,&tm_buf);
    char ts[64]="unknown";
    char stamp_dir[32]="00000000-000000";
    strftime(ts,sizeof(ts),"%Y-%m-%d %H:%M:%S",&tm_buf);
    strftime(stamp_dir,sizeof(stamp_dir),"%Y%m%d-%H%M%S",&tm_buf);
    write_safepoint_meta(meta_json,"Engine Auto-Safepoint","safepoint",ts);

    /* C6 (M3-3): Also maintain a rotating ring of timestamped snapshots under
     * savedata_backups/auto_history/YYYYMMDD-HHMMSS/ (default 6 slots, BB_SAVE_BACKUP_KEEP)
     * so corruption noticed after a subsequent autosave still has older clean snapshots. */
    int keep=6;
    const char *ek=getenv("BB_SAVE_BACKUP_KEEP");
    if (ek && *ek) {
        int v=atoi(ek);
        if (v>=0 && v<=32) keep=v;
    }
    if (keep>0) {
        char hist_root[800], hsnap[860], hdir[900], hmeta[920], hjson[900];
        snprintf(hist_root,sizeof(hist_root),"%s/savedata_backups/auto_history",runtime_file_user_dir());
        snprintf(hsnap,sizeof(hsnap),"%s/%s",hist_root,stamp_dir);
        snprintf(hdir,sizeof(hdir),"%s/%s",hsnap,job->dir_name);
        snprintf(hmeta,sizeof(hmeta),"%s/%s.sce_sys",hsnap,job->dir_name);
        snprintf(hjson,sizeof(hjson),"%s/meta.json",hsnap);
        copy_dir_incremental(job->host,hdir,1);
        copy_dir_incremental(job->meta,hmeta,1);
        write_safepoint_meta(hjson,"Engine Rotating Backup","auto_history",ts);
        prune_rotating_history(hist_root,keep);
    }

    if (job->force_all || bb_env_on("BB_VERBOSE_RUNTIME")) {
        printf("Runtime: auto safepoint backup updated in '%s'\n",bdir);
    }
    free(job);
    pthread_mutex_lock(&safepoint_lock);
    safepoint_in_flight=0;
    pthread_mutex_unlock(&safepoint_lock);
    return NULL;
}

static void maybe_schedule_safepoint(const char *host, const char *meta, const char *dir_name) {
    if (!host || !*host || !dir_name || !*dir_name) return;
    if (savedata_auto_backup_off()) return;
    const time_t now=time(NULL);
    pthread_mutex_lock(&safepoint_lock);
    if (safepoint_in_flight || (safepoint_session_done && (now-safepoint_last_time)<35)) {
        pthread_mutex_unlock(&safepoint_lock);
        return;
    }
    pthread_mutex_unlock(&safepoint_lock);
    /* Only snapshot Bloodborne's main save container (userdata0010 present). */
    char u10[760];
    snprintf(u10,sizeof(u10),"%s/userdata0010",host);
    struct stat st;
    if (stat(u10,&st)!=0 || st.st_size<0x2000) return;
    /* Sum character slot playtimes (stride 0x192 from 0x1080, playtime at +0x3C) to detect real
     * progress without thrashing disk on rapid consecutive saves. */
    uint32_t playtime=0;
    FILE *f=fopen(u10,"rb");
    if (f) {
        for (int s=0;s<10;++s) {
            uint32_t p=0;
            if (fseek(f,0x1080+s*0x192+0x3C,SEEK_SET)==0 &&
                fread(&p,sizeof(p),1,f)==1 && p>0 && p<10000000u) {
                playtime+=p;
            }
        }
        fclose(f);
    }
    pthread_mutex_lock(&safepoint_lock);
    if (safepoint_in_flight) { pthread_mutex_unlock(&safepoint_lock); return; }
    if (safepoint_session_done &&
        (now-safepoint_last_time)<180 &&
        (!playtime || playtime<=safepoint_last_playtime+30u)) {
        pthread_mutex_unlock(&safepoint_lock);
        return;
    }
    SafepointJob *job=(SafepointJob *)calloc(1,sizeof(*job));
    if (!job) { pthread_mutex_unlock(&safepoint_lock); return; }
    snprintf(job->host,sizeof(job->host),"%s",host);
    snprintf(job->meta,sizeof(job->meta),"%s",meta ? meta : "");
    snprintf(job->dir_name,sizeof(job->dir_name),"%s",dir_name);
    job->force_all=!safepoint_session_done;
    job->stamp=now;
    safepoint_in_flight=1;
    safepoint_session_done=1;
    safepoint_last_time=now;
    if (playtime) safepoint_last_playtime=playtime;
    pthread_mutex_unlock(&safepoint_lock);

    pthread_attr_t attr;
    pthread_t th;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th,&attr,safepoint_worker,job)!=0) {
        free(job);
        pthread_mutex_lock(&safepoint_lock);
        safepoint_in_flight=0;
        pthread_mutex_unlock(&safepoint_lock);
    }
    pthread_attr_destroy(&attr);
}

static ABI int32_t save_umount(const MountPoint *point) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    char host_copy[700]="", meta_copy[700]="", dir_copy[36]="";
    int was_writable=0;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot>=0) {
        was_writable=slots[slot].writable;
        if (was_writable) {
            snprintf(host_copy,sizeof(host_copy),"%s",slots[slot].host);
            snprintf(meta_copy,sizeof(meta_copy),"%s",slots[slot].meta);
            snprintf(dir_copy,sizeof(dir_copy),"%s",slots[slot].dir);
        }
        runtime_file_unmount(point->data);
        slots[slot].used=0;
        slots[slot].writable=0;
    }
    pthread_mutex_unlock(&lock);
    if (slot>=0) {
        runtime_flight_record("SAVE_UMNT", point->data);
        if (was_writable) {
            if (!strcmp(dir_copy,"SPRJ0005")) {
                char u10[760];
                snprintf(u10,sizeof(u10),"%s/userdata0010",host_copy);
                ensure_bloodborne_sound_flag_file(u10,1);
            }
            maybe_schedule_safepoint(host_copy,meta_copy,dir_copy);
        }
    }
    return slot>=0 ? 0 : ERR_NOT_FOUND;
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
        r=write_atomic(path,icon->buffer,icon->data_size) ? ERR_INTERNAL : 0;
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
    nftw(host,remove_entry,16,FTW_DEPTH|FTW_PHYS);
    nftw(meta,remove_entry,16,FTW_DEPTH|FTW_PHYS);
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
